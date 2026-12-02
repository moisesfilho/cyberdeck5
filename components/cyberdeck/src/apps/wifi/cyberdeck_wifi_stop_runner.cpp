#include "apps/wifi/cyberdeck_wifi_stop_runner.h"

namespace cyberdeck_wifi_runner {
namespace {

using cyberdeck_wifi_lifecycle::join_step;
using cyberdeck_wifi_lifecycle::lifecycle;
using cyberdeck_wifi_lifecycle::pending;
using cyberdeck_wifi_lifecycle::quiesce_step;
using cyberdeck_wifi_lifecycle::scan_step;
using cyberdeck_wifi_lifecycle::stop_begin;

bool all_ports_present(const ports &p) {
    return p.try_enter != nullptr && p.leave != nullptr && p.now_us != nullptr && p.invalidate != nullptr &&
           p.scan_lock != nullptr && p.invalidate_scan_state != nullptr && p.scan_unlock != nullptr &&
           p.stop_timers != nullptr && p.scan_stop != nullptr && p.unregister_handlers != nullptr &&
           p.join_event != nullptr && p.join_net != nullptr && p.quiesce_listeners != nullptr &&
           p.wipe_sensitive != nullptr && p.stop_radio != nullptr && p.deinit_radio != nullptr &&
           p.destroy_netif != nullptr && p.delete_event_loop != nullptr && p.disable_radio_power != nullptr &&
           p.delete_timers != nullptr && p.release_queue_and_mutexes != nullptr && p.teardown_coordinators != nullptr;
}

bool teardown_ok(step value) {
    return value == step::confirmed || value == step::benign_absent;
}

} // namespace

outcome run(lifecycle &seam, const ports &p, std::uint32_t timeout_ms) {
    if (!all_ports_present(p))
        return outcome::invalid_state; /* binding incompleto: seam intocado */
    /* Dono unico (RUNNER-01): concorrencia nao toca seam nem recurso. */
    if (!p.try_enter(p.context))
        return outcome::invalid_state;
    struct release_guard {
        const ports &p;
        ~release_guard() {
            p.leave(p.context);
        }
    } guard{p};

    /* Mesmo mapeamento do manager: UINT32_MAX vira o teto; o seam ainda
     * clampa o orcamento ao proprio limite. */
    const std::uint32_t budget_ms = timeout_ms == UINT32_MAX ? k_max_budget_ms : timeout_ms;
    const auto now = [&]() -> std::uint64_t { return p.now_us(p.context); };
    const auto remaining = [&]() -> std::uint32_t { return seam.remaining_ms(now()); };

    const stop_begin entry = seam.begin_stop(now(), budget_ms);
    if (entry == stop_begin::already_stopped)
        return outcome::already_stopped; /* sem porta nenhuma */
    if (entry == stop_begin::invalid)
        return outcome::invalid_state;

    /* Toda saida SEM finish notifica o seam: o `stopping` fica ABORTADO e
     * retryable (falha pre-quiesce - ex.: unregister - nao deixa estado
     * nao-retomavel).  Concorrencia ativa continua `invalid` no seam, porque o
     * flag so e consumido por `begin_stop` e o dono unico ja foi tomado. */
    const auto aborted = [&seam](outcome value) -> outcome {
        seam.mark_stop_aborted();
        return value;
    };

    /* Orcamento zero: NENHUMA porta e nenhuma espera (RUNNER-03); o seam marca
     * retencao do scan e o stop falha fechado retendo recursos. */
    if (remaining() == 0) {
        (void)seam.on_scan_lock(false);
        return aborted(outcome::timeout);
    }

    /* 1) Invalidacao idempotente de token/geracao/flags (tambem no retry). */
    p.invalidate(p.context);

    /* 2) Lock do estado de scan com timeout derivado do saldo (A1): cap fixo e
     * proibido como espera; saldo 0 nao chama a porta e falha fechado. */
    const std::uint32_t remaining_for_lock = remaining();
    const lock_result lock =
        remaining_for_lock == 0
            ? lock_result::retained
            : p.scan_lock(p.context, remaining_for_lock < k_scan_lock_cap_ms ? remaining_for_lock : k_scan_lock_cap_ms);
    if (lock == lock_result::acquired) {
        p.invalidate_scan_state(p.context); /* generation/token/ctx do scan */
        /* B-W1: libera o lock de scan no MESMO caminho em que foi tomado, antes
         * de qualquer retorno (sucesso, retencao, timeout ou retry) e antes de
         * qualquer delete/teardown.  Um retry re-toma o mutex nao recursivo. */
        p.scan_unlock(p.context);
    }
    if (seam.on_scan_lock(lock == lock_result::acquired) == scan_step::retain_scan)
        return aborted(outcome::timeout); /* scan/mutex/fila/ctx retidos */

    /* 3) Timers parados (0-wait) e scan parado, na ordem de hoje. */
    p.stop_timers(p.context);
    p.scan_stop(p.context);

    /* 4) Unregister dos handlers antes dos joins (nenhum callback novo entra). */
    if (!teardown_ok(p.unregister_handlers(p.context)))
        return aborted(outcome::invalid_state); /* A3: retem tudo, sem finish_stop */

    /* 5) Joins: cada um com o saldo da MESMA operacao; evento antes de net. */
    if (seam.current_pending() == pending::worker_join_pending) {
        const join_result event = p.join_event(p.context, remaining());
        const join_result net = p.join_net(p.context, remaining());
        if (seam.on_join(event == join_result::joined && net == join_result::joined) == join_step::retain_worker_join)
            return aborted(outcome::timeout);
    }

    /* 6) Quiesce bounded dos listeners; saldo 0 => nao chama e nao inventa ACK.
     * `current_pending()` do seam decide se a fase ainda esta pendente: num
     * retry pos-ACK (pending none) o quiesce ja foi provado e nao se repete. */
    if (seam.current_pending() == pending::listener_quiesce_pending) {
        const std::uint32_t remaining_for_quiesce = remaining();
        const quiesce_result quiesce = remaining_for_quiesce == 0
                                           ? quiesce_result::timeout
                                           : p.quiesce_listeners(p.context, remaining_for_quiesce);
        if (seam.on_quiesce(quiesce == quiesce_result::acked) != quiesce_step::finalize) {
            return aborted(quiesce == quiesce_result::invalid ? outcome::invalid_state : outcome::timeout);
        }
    }

    /* 7) Wipe com o mutex bounded pelo saldo (A4).  `not_created` so e aceito
     * aqui porque os workers ja foram juntados (pending none) e nenhum evento
     * pode mais ser entregue. */
    const wipe_result wipe = p.wipe_sensitive(p.context);
    if (wipe == wipe_result::retained) {
        /* O take do mutex do wipe e uma espera CONTROLADA pelo saldo: esgotar o
         * saldo/nao obter o mutex e `timeout` (semantica de deadline assinada),
         * nao `invalid_state`.  Recursos retidos nos dois casos. */
        return aborted(outcome::timeout);
    }

    /* 8) Teardown observado (A3): qualquer erro nao benigno retem tudo. */
    if (!teardown_ok(p.stop_radio(p.context)) || !teardown_ok(p.deinit_radio(p.context)) ||
        !teardown_ok(p.destroy_netif(p.context)) || !teardown_ok(p.delete_event_loop(p.context)) ||
        !teardown_ok(p.disable_radio_power(p.context)))
        return aborted(outcome::invalid_state);

    /* 9) Delete dos timers bounded pelo saldo (A2); sem confirmacao => retem. */
    const std::uint32_t remaining_for_timers = remaining();
    const timers_result timers =
        remaining_for_timers == 0 ? timers_result::retained : p.delete_timers(p.context, remaining_for_timers);
    if (timers != timers_result::deleted)
        return aborted(outcome::timeout);

    /* 10) Fila/mutexes e coordenadores: so depois do teardown confirmado. */
    p.release_queue_and_mutexes(p.context);
    p.teardown_coordinators(p.context);

    /* 10b) Retry de um rollback de start abortado depois do join: o teardown
     * que faltava esta confirmado, entao a pendencia de cleanup pode ser
     * limpa.  Sem isso esse retry nunca publicaria `stopped`. */
    if (seam.current_pending() == pending::cleanup_pending && !seam.on_cleanup_complete())
        return aborted(outcome::invalid_state);

    /* 11) Publica `stopped` apenas pelo seam, com fase/scan provados. */
    if (!seam.finish_stop())
        return aborted(outcome::invalid_state);
    return outcome::stopped;
}

} // namespace cyberdeck_wifi_runner
