#include "apps/wifi/cyberdeck_wifi_start_runner.h"

namespace cyberdeck_wifi_runner {
namespace {

using cyberdeck_wifi_lifecycle::lifecycle;
using cyberdeck_wifi_lifecycle::pending;
using cyberdeck_wifi_lifecycle::resume_step;
using cyberdeck_wifi_lifecycle::start_begin;

bool all_ports_present(const start_ports &p) {
    return p.try_enter != nullptr && p.leave != nullptr && p.now_us != nullptr && p.startable != nullptr &&
           p.reset_signals != nullptr && p.create_primitives != nullptr && p.create_queues != nullptr &&
           p.init_coordinator != nullptr && p.prepare_state != nullptr && p.hosted_prepare != nullptr &&
           p.load_config != nullptr && p.init_netif_stack != nullptr && p.create_event_loop != nullptr &&
           p.create_netif != nullptr && p.wifi_init != nullptr && p.set_mode != nullptr &&
           p.register_handlers != nullptr && p.create_timers != nullptr && p.create_event_worker != nullptr &&
           p.start_radio != nullptr && p.start_scan_timer != nullptr && p.create_net_worker != nullptr &&
           p.mark_started != nullptr && p.discard_snapshot != nullptr && p.resume_admission != nullptr &&
           p.publish_state != nullptr && p.invalidate != nullptr && p.join_event != nullptr && p.join_net != nullptr &&
           p.wipe_sensitive != nullptr && p.delete_timers != nullptr && p.unregister_handlers != nullptr &&
           p.stop_radio != nullptr && p.deinit_radio != nullptr && p.destroy_netif != nullptr &&
           p.delete_event_loop != nullptr && p.disable_radio_power != nullptr &&
           p.release_queue_and_mutexes != nullptr && p.clear_start_state != nullptr &&
           p.teardown_coordinators != nullptr;
}

bool teardown_ok(step value) {
    return value == step::confirmed || value == step::benign_absent;
}

} // namespace

start_outcome run_start(lifecycle &seam, const start_ports &p, std::uint32_t timeout_ms) {
    /* Zero is rejected before even acquiring the shared lifecycle owner:
     * NEG-WIFI-START-03 requires a port-free, phase-free timeout. */
    const std::uint32_t budget_ms = timeout_ms > k_max_budget_ms ? k_max_budget_ms : timeout_ms;
    if (budget_ms == 0)
        return start_outcome::timeout;
    if (!all_ports_present(p))
        return start_outcome::invalid_state; /* binding incompleto: seam intocado */
    /* Dono unico: concorrencia nao toca seam nem recurso. */
    if (!p.try_enter(p.context))
        return start_outcome::invalid_state;
    struct release_guard {
        const start_ports &p;
        ~release_guard() {
            p.leave(p.context);
        }
    } guard{p};

    const auto now = [&]() -> std::uint64_t { return p.now_us(p.context); };
    const auto remaining = [&]() -> std::uint32_t { return seam.remaining_ms(now()); };

    const start_begin entry = seam.begin_start(now(), budget_ms);
    if (entry == start_begin::already_running)
        return start_outcome::already_running; /* sem porta nenhuma */
    if (entry == start_begin::invalid)
        return start_outcome::invalid_state;

    /* Rollback da MESMA operacao: mesmo deadline (saldo restante), joins da
     * verdade antes de qualquer decisao, e publicacao da fase apenas pelo seam.
     * `retain` marca a falha de espera controlada (timeout): recursos retidos e
     * quarentena sem teardown destrutivo; erro de criacao/transicao roda o
     * teardown observado e so publica `stopped` com tudo confirmado. */
    const auto rollback = [&](start_outcome result, bool retain) -> start_outcome {
        p.invalidate(p.context); /* sinais de parada/token fora do ciclo */
        const join_result event = p.join_event(p.context, remaining());
        const join_result net =
            event == join_result::joined ? p.join_net(p.context, remaining()) : join_result::retained;
        if (event != join_result::joined || net != join_result::joined) {
            (void)seam.on_rollback_join(false); /* worker_join_pending ANTES da quarentena */
            return start_outcome::timeout;
        }
        if (retain) {
            (void)seam.on_rollback_cleanup(); /* joins provados: cleanup_pending */
            return result;
        }
        const auto quarantine_cleanup = [&](start_outcome failure) -> start_outcome {
            (void)seam.on_rollback_cleanup();
            return failure;
        };
        if (remaining() == 0)
            return quarantine_cleanup(start_outcome::timeout);
        const wipe_result wipe = p.wipe_sensitive(p.context);
        if (wipe == wipe_result::retained)
            return quarantine_cleanup(start_outcome::timeout);
        const std::uint32_t remaining_for_timers = remaining();
        if (remaining_for_timers == 0 || p.delete_timers(p.context, remaining_for_timers) != timers_result::deleted)
            return quarantine_cleanup(start_outcome::timeout);
        if (!teardown_ok(p.unregister_handlers(p.context)) || !teardown_ok(p.stop_radio(p.context)) ||
            !teardown_ok(p.deinit_radio(p.context)) || !teardown_ok(p.destroy_netif(p.context)) ||
            !teardown_ok(p.delete_event_loop(p.context)) || !teardown_ok(p.disable_radio_power(p.context)))
            return quarantine_cleanup(start_outcome::invalid_state);
        p.release_queue_and_mutexes(p.context);
        p.clear_start_state(p.context);
        p.teardown_coordinators(p.context);
        (void)seam.on_rollback_join(true); /* `stopped` somente com teardown confirmado */
        return result;
    };

    /* Saldo ja esgotado (relogio regressivo/limite): nenhuma criacao, falha
     * fechada com retencao e quarentena. */
    if (remaining() == 0)
        return rollback(start_outcome::timeout, true);

    /* Pre-condicoes fora do seam (handles/quarentena de worker): recusa sem
     * criar nada; o rollback drena o que restou do ciclo anterior. */
    if (!p.startable(p.context))
        return rollback(start_outcome::invalid_state, false);

    p.reset_signals(p.context);
    if (p.create_primitives(p.context) != create_result::created ||
        p.create_queues(p.context) != create_result::created || p.init_coordinator(p.context) != init_result::ok)
        return rollback(start_outcome::invalid_state, false);
    p.prepare_state(p.context);

    /* Settle do rail: espera CONTROLADA do codigo, cobrada do saldo pelo
     * adapter (`min(settle, saldo)`); saldo insuficiente falha fechado antes da
     * espera fisica.  As APIs `esp_hosted_*` caem na limitacao declarada B5. */
    switch (p.hosted_prepare(p.context, remaining())) {
    case hosted_result::ready:
        break;
    case hosted_result::timeout:
        return rollback(start_outcome::timeout, true);
    case hosted_result::error:
    default:
        return rollback(start_outcome::invalid_state, false);
    }

    (void)p.load_config(p.context); /* `none` limpa o segredo e segue (legado) */

    if (p.init_netif_stack(p.context) != init_result::ok || p.create_event_loop(p.context) != init_result::ok ||
        p.create_netif(p.context) != init_result::ok || p.wifi_init(p.context) != init_result::ok ||
        p.set_mode(p.context) != init_result::ok || p.register_handlers(p.context) != init_result::ok ||
        p.create_timers(p.context) != create_result::created)
        return rollback(start_outcome::invalid_state, false);

    switch (p.create_event_worker(p.context)) {
    case worker_result::created:
        break;
    case worker_result::exists:
    case worker_result::error:
    default:
        return rollback(start_outcome::invalid_state, false);
    }
    if (p.start_radio(p.context) != init_result::ok)
        return rollback(start_outcome::invalid_state, false);
    if (p.start_scan_timer(p.context) != init_result::ok)
        return rollback(start_outcome::invalid_state, false);
    switch (p.create_net_worker(p.context)) {
    case worker_result::created:
        break;
    case worker_result::exists:
    case worker_result::error:
    default:
        return rollback(start_outcome::invalid_state, false);
    }

    p.mark_started(p.context);

    /* RUNNER-17: descartar o snapshot coalescido de um ciclo anterior ANTES de
     * reabrir a admissao.  `xQueueReset` e OBSERVADO: falha aborta o start sem
     * resume/notify/OK. */
    if (seam.take_discard_before_resume()) {
        const discard_result discard = p.discard_snapshot(p.context);
        if (discard != discard_result::done && discard != discard_result::not_created)
            return rollback(start_outcome::invalid_state, false);
    }

    const auto admission = p.resume_admission(p.context);
    if (admission == resume_result::blocked)
        return rollback(start_outcome::invalid_state, false);
    if (seam.on_resume(admission == resume_result::resumed || admission == resume_result::already_open) !=
        resume_step::running)
        return rollback(start_outcome::invalid_state, false); /* invariante violada */
    if (seam.take_publish_after_resume())
        p.publish_state(p.context); /* um snapshot coalescido, nunca clientes diretos */
    return start_outcome::started;
}

} // namespace cyberdeck_wifi_runner
