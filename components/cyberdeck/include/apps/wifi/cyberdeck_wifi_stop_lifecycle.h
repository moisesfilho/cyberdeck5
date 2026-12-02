#pragma once

#include <cstdint>

namespace cyberdeck_wifi_lifecycle {

/* Seam PURO de decisao do ciclo de vida do Wi-Fi (C++17, sem ESP/FreeRTOS,
 * sem mutex proprio).  O adapter (`wifi_mgr.cpp`) mantem joins/queue/radio e
 * consulta este TU para cada transicao: nao existe segunda maquina. */
enum class phase : std::uint8_t { stopped, starting, running, stopping, quarantined };
/* `cleanup_pending`: rollback de start ABORTADO depois dos joins provados
 * (wipe/teardown/delete com erro ou sem saldo).  E a unica fase pendente
 * honesta nesse ponto: `worker_join_pending` mentiria (os workers ja ACKaram)
 * e `none` tornaria a quarentena irretomavel. */
enum class pending : std::uint8_t { none, worker_join_pending, listener_quiesce_pending, cleanup_pending };

enum class stop_begin : std::uint8_t {
    start,
    retry_join,
    retry_quiesce,
    /* Quarentena de rollback de start: o retry do stop executa apenas o
     * teardown que falta e `on_cleanup_complete()` libera `finish_stop()`. */
    retry_cleanup,
    already_stopped,
    invalid
};
enum class join_step : std::uint8_t { do_quiesce, retain_worker_join };
enum class quiesce_step : std::uint8_t { finalize, retain_listener_quiesce };
enum class start_begin : std::uint8_t { start, already_running, invalid };
enum class resume_step : std::uint8_t { running, rollback };
enum class rollback_join_step : std::uint8_t { cleanup, quarantine_join };
enum class scan_step : std::uint8_t { cancelled, retain_scan };

class lifecycle final {
  public:
    /* Entrada do stop/retry.  `start`: running -> stopping + pending
     * worker_join_pending + deadline NOVO.  `retry_join`/`retry_quiesce`:
     * quarentena com fase PROVADA -> stopping + deadline NOVO (nunca renova no
     * progresso).  `already_stopped` nao muda nada; `invalid` (starting/
     * stopping, ou quarentena sem fase) tambem nao. */
    stop_begin begin_stop(std::uint64_t now_us, std::uint32_t budget_ms);
    /* Resultado do join dos workers.  Falha publica `worker_join_pending`
     * ANTES de `quarantined` e retem tudo. */
    join_step on_join(bool joined);
    /* Resultado do quiesce de listeners.  Falha publica
     * `listener_quiesce_pending` e quarentena; ACK limpa a fase pendente e
     * aguarda `finish_stop()` depois do teardown. */
    quiesce_step on_quiesce(bool ack);
    /* Publica `stopped` SO quando o adapter declara o teardown completo
     * (pending none, sem scan retido).  Caso contrario retorna false. */
    bool finish_stop();
    /* Runner retornou SEM concluir (ex.: unregister/teardown falhou antes do
     * quiesce ACK): marca o `stopping` corrente como ABORTADO e retryable, sem
     * mudar fase/pending e sem publicar `stopped`.  `begin_stop` em `stopping`
     * so retoma quando este flag esta setado (stop ativo => `invalid`, nunca
     * dois stops concorrentes).  Retorna true quando registrou (fase
     * `stopping`); `false` em qualquer outra fase (no-op). */
    bool mark_stop_aborted();
    /* Entrada do start.  Arma o ORCAMENTO UNICO da operacao quando
     * `budget_ms > 0` (o mesmo deadline cobre o start e o rollback disparado
     * por ele); `budget_ms == 0` mantem o deadline inativo como antes (os
     * chamadores de teste usam a sobrecarga sem argumentos para so alcancar
     * `running`).  Na primeira entrada: `generation++`, `discard=true`,
     * `publish=false`. */
    start_begin begin_start(std::uint64_t now_us = 0, std::uint32_t budget_ms = 0);
    /* Resume da admissao de listeners.  Falha => `rollback` (o adapter ainda
     * roda o rollback, que chama `on_rollback_join`). */
    resume_step on_resume(bool resumed);
    rollback_join_step on_rollback_join(bool joined);
    /* Rollback de start abortado DEPOIS dos joins provados: publica
     * `pending::cleanup_pending` ANTES de quarentenar (nunca `stopped` com
     * teardown incerto, nunca `worker_join_pending` falso).  Retorna true
     * somente quando aplicado (`starting`); fora dela e no-op fail-closed. */
    bool on_rollback_cleanup();
    /* Retry do stop confirmou o teardown que faltava: limpa
     * `cleanup_pending` para `finish_stop()` poder publicar `stopped`.  Uso
     * invalido (fase != stopping ou pending != cleanup) retorna false. */
    bool on_cleanup_complete();
    /* Lock de scan: falha => `retain_scan` (mutex/fila/ctx/fase retidos, a
     * quarentena impede `stopped`); sucesso => cancelamento seguro. */
    scan_step on_scan_lock(bool acquired);
    /* Saldo do ORCAMENTO UNICO em ms; 0 quando inativo/expirado/relogio
     * regressivo (nunca concede saldo falso). */
    std::uint32_t remaining_ms(std::uint64_t now_us) const;
    /* Obrigacoes de fila consumidas UMA vez pelo adapter: descartar snapshot
     * antes de reabrir a admissao e publicar estado novo depois. */
    bool take_discard_before_resume();
    bool take_publish_after_resume();

    phase current_phase() const {
        return phase_;
    }
    pending current_pending() const {
        return pending_;
    }
    std::uint64_t generation() const {
        return generation_;
    }
    bool scan_retained() const {
        return scan_retain_;
    }
    bool deadline_active() const {
        return deadline_active_;
    }

  private:
    void arm_deadline(std::uint64_t now_us, std::uint32_t budget_ms);

    phase phase_ = phase::stopped;
    pending pending_ = pending::none;
    bool deadline_active_ = false;
    std::uint64_t start_us_ = 0;
    std::uint64_t deadline_us_ = 0;
    std::uint64_t generation_ = 0;
    bool discard_before_resume_ = false;
    bool publish_after_resume_ = false;
    bool scan_retain_ = false;
    /* Ver `mark_stop_aborted()`: limpo ao (re)iniciar/abortar-consumir/finish. */
    bool retryable_ = false;
};

} // namespace cyberdeck_wifi_lifecycle
