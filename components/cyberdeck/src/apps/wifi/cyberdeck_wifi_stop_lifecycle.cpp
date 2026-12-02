#include "apps/wifi/cyberdeck_wifi_stop_lifecycle.h"

namespace cyberdeck_wifi_lifecycle {

namespace {
constexpr std::uint64_t k_us_per_ms = 1000;
constexpr std::uint64_t k_max_budget_ms = 600000; /* teto defensivo (10 min) */
} // namespace

void lifecycle::arm_deadline(std::uint64_t now_us, std::uint32_t budget_ms) {
    const std::uint64_t budget = budget_ms > k_max_budget_ms ? k_max_budget_ms : budget_ms;
    const std::uint64_t delta = budget * k_us_per_ms;
    start_us_ = now_us;
    deadline_us_ = now_us > UINT64_MAX - delta ? UINT64_MAX : now_us + delta;
    deadline_active_ = true;
}

stop_begin lifecycle::begin_stop(std::uint64_t now_us, std::uint32_t budget_ms) {
    switch (phase_) {
    case phase::stopped:
        return stop_begin::already_stopped;
    case phase::running:
        phase_ = phase::stopping;
        pending_ = pending::worker_join_pending;
        retryable_ = false; /* stop NOVO: nenhum abort anterior vale */
        arm_deadline(now_us, budget_ms);
        return stop_begin::start;
    case phase::quarantined:
        /* Rollback de start abortado depois do join: retry reexecuta somente o
         * teardown pendente (o runner pula join/quiesce por `current_pending`). */
        if (pending_ == pending::cleanup_pending) {
            phase_ = phase::stopping;
            arm_deadline(now_us, budget_ms);
            return stop_begin::retry_cleanup;
        }
        if (pending_ == pending::none)
            return stop_begin::invalid; /* sem fase provada: nao retoma */
        phase_ = phase::stopping;
        arm_deadline(now_us, budget_ms); /* deadline NOVO do retry */
        return pending_ == pending::worker_join_pending ? stop_begin::retry_join : stop_begin::retry_quiesce;
    case phase::stopping:
        /* Pos-ACK (pending none = quiesce ja provado): o teardown/delete pode
         * ter falhado DEPOIS do ACK; sem esta entrada o retry seria impossivel
         * e os recursos ficariam retidos para sempre.  Re-arma o deadline e
         * reexecuta a partir da fase corrente (o runner pula passos ja provados
         * por `current_pending()`), sem renovar progresso nesta mesma chamada. */
        if (pending_ == pending::none) {
            retryable_ = false;
            arm_deadline(now_us, budget_ms);
            return stop_begin::start;
        }
        /* Stop ABORTADO antes do quiesce ACK (runner retornou sem finish):
         * retoma pela fase PROVADA com deadline NOVO.  Sem o flag o stop esta
         * ATIVO (outra invocacao rodando) e a entrada continua `invalid`. */
        if (retryable_) {
            retryable_ = false; /* consumido: esta invocacao passa a ser o dono */
            arm_deadline(now_us, budget_ms);
            if (pending_ == pending::cleanup_pending)
                return stop_begin::retry_cleanup;
            return pending_ == pending::worker_join_pending ? stop_begin::retry_join : stop_begin::retry_quiesce;
        }
        return stop_begin::invalid;
    case phase::starting:
    default:
        return stop_begin::invalid;
    }
}

join_step lifecycle::on_join(bool joined) {
    if (phase_ != phase::stopping || pending_ != pending::worker_join_pending)
        return join_step::retain_worker_join; /* uso invalido: falha fechada */
    if (joined) {
        pending_ = pending::listener_quiesce_pending;
        return join_step::do_quiesce;
    }
    /* Publica a fase PROVADA antes de quarentenar. */
    pending_ = pending::worker_join_pending;
    phase_ = phase::quarantined;
    deadline_active_ = false;
    return join_step::retain_worker_join;
}

quiesce_step lifecycle::on_quiesce(bool ack) {
    if (phase_ != phase::stopping || pending_ != pending::listener_quiesce_pending)
        return quiesce_step::retain_listener_quiesce;
    if (!ack) {
        pending_ = pending::listener_quiesce_pending;
        phase_ = phase::quarantined;
        deadline_active_ = false;
        return quiesce_step::retain_listener_quiesce;
    }
    pending_ = pending::none;
    return quiesce_step::finalize;
}

bool lifecycle::mark_stop_aborted() {
    if (phase_ != phase::stopping)
        return false;
    retryable_ = true;
    return true;
}

bool lifecycle::finish_stop() {
    if (phase_ != phase::stopping || pending_ != pending::none || scan_retain_)
        return false; /* nunca `stopped` com fase pendente ou scan retido */
    retryable_ = false;
    phase_ = phase::stopped;
    deadline_active_ = false;
    discard_before_resume_ = false;
    publish_after_resume_ = false;
    return true;
}

start_begin lifecycle::begin_start(std::uint64_t now_us, std::uint32_t budget_ms) {
    if (phase_ == phase::running)
        return start_begin::already_running;
    if (phase_ != phase::stopped || scan_retain_)
        return start_begin::invalid;
    retryable_ = false;
    phase_ = phase::starting;
    ++generation_;
    /* Orcamento unico: quando o chamador informa um budget ele passa a valer
     * para o start E para o rollback disparado pela mesma operacao. */
    if (budget_ms == 0)
        deadline_active_ = false;
    else
        arm_deadline(now_us, budget_ms);
    discard_before_resume_ = true; /* snapshot antigo nao pode ser entregue */
    publish_after_resume_ = false;
    return start_begin::start;
}

resume_step lifecycle::on_resume(bool resumed) {
    if (phase_ != phase::starting)
        return resume_step::rollback; /* fail-closed */
    if (!resumed)
        return resume_step::rollback; /* fase segue starting; rollback decide */
    phase_ = phase::running;
    publish_after_resume_ = true;
    /* A operacao de start terminou: o orcamento nao fica ativo em `running`
     * (o proximo stop arma o deadline dele). */
    deadline_active_ = false;
    return resume_step::running;
}

rollback_join_step lifecycle::on_rollback_join(bool joined) {
    if (joined) {
        phase_ = phase::stopped;
        pending_ = pending::none;
        deadline_active_ = false;
        discard_before_resume_ = false;
        publish_after_resume_ = false;
        return rollback_join_step::cleanup;
    }
    pending_ = pending::worker_join_pending; /* ANTES de quarentenar */
    phase_ = phase::quarantined;
    deadline_active_ = false;
    return rollback_join_step::quarantine_join;
}

bool lifecycle::on_rollback_cleanup() {
    if (phase_ != phase::starting)
        return false;
    pending_ = pending::cleanup_pending; /* ANTES de quarentenar */
    phase_ = phase::quarantined;
    deadline_active_ = false;
    discard_before_resume_ = false;
    publish_after_resume_ = false;
    return true;
}

bool lifecycle::on_cleanup_complete() {
    if (phase_ != phase::stopping || pending_ != pending::cleanup_pending)
        return false;
    pending_ = pending::none;
    return true;
}

scan_step lifecycle::on_scan_lock(bool acquired) {
    if (acquired) {
        scan_retain_ = false;
        return scan_step::cancelled;
    }
    /* Sem o lock nao ha prova de cancelamento: retem scan/ctx e impede
     * `stopped` (a quarentena mantem a fase pendente para retry). */
    scan_retain_ = true;
    if (phase_ == phase::stopping) {
        /* Falha ANTES do join: worker_join_pending fica (join nao foi provado).
         * Falha DEPOIS do quiesce ACK (pending none): preserva
         * `listener_quiesce_pending` para o retry recheckar o scan e reexecutar
         * o quiesce idempotente antes do teardown — nunca uma quarentena sem
         * fase retomavel. */
        if (pending_ == pending::none)
            pending_ = pending::listener_quiesce_pending;
        phase_ = phase::quarantined;
        deadline_active_ = false;
    }
    return scan_step::retain_scan;
}

std::uint32_t lifecycle::remaining_ms(std::uint64_t now_us) const {
    if (!deadline_active_)
        return 0;
    if (now_us < start_us_ || now_us >= deadline_us_)
        return 0; /* relogio regressivo ou deadline expirado: sem saldo */
    const std::uint64_t remaining_us = deadline_us_ - now_us;
    const std::uint64_t ms = (remaining_us + (k_us_per_ms - 1)) / k_us_per_ms;
    return ms > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(ms);
}

bool lifecycle::take_discard_before_resume() {
    const bool value = discard_before_resume_;
    discard_before_resume_ = false;
    return value;
}

bool lifecycle::take_publish_after_resume() {
    const bool value = publish_after_resume_;
    publish_after_resume_ = false;
    return value;
}

} // namespace cyberdeck_wifi_lifecycle
