#include "apps/portal/cyberdeck_portal_click_gate.h"

namespace cyberdeck_portal::click_gate {

gate::gate(const wait_ops &ops) noexcept : ops_(ops) {}

std::uint32_t gate::schedule() {
    /* A0: recheck do fence sticky ANTES do mutex (0-wait sob display lock).
     * paused/fenced tambem sao checados aqui, antes de qualquer claim, para nao
     * publicar reserva transitoria de uma entrada que sera recusada. */
    const bool sticky = sticky_fence_.load(std::memory_order_acquire);
    const bool paused = paused_.load(std::memory_order_acquire);
    const bool fenced = fenced_.load(std::memory_order_acquire);
    if (sticky || paused || fenced) {
        last_error_.store((sticky || fenced) ? schedule_error::fenced : schedule_error::paused,
                          std::memory_order_relaxed);
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (sticky_fence_.load(std::memory_order_acquire)) {
        last_error_.store(schedule_error::fenced, std::memory_order_relaxed);
        return 0;
    }
    if (paused_) {
        last_error_.store(schedule_error::paused, std::memory_order_relaxed);
        return 0;
    }
    if (fenced_) {
        last_error_.store(schedule_error::fenced, std::memory_order_relaxed);
        return 0;
    }
    const std::size_t slot = active_.load(std::memory_order_relaxed);
    if (slot >= k_max_tickets) {
        last_error_.store(schedule_error::backpressure, std::memory_order_relaxed);
        return 0;
    }
    std::uint32_t id = next_ticket_;
    if (next_ticket_ == UINT32_MAX)
        next_ticket_ = 1;
    else
        ++next_ticket_;
    tickets_[slot] = id;
    /* DRAIN/DEADLINE: publica a reserva ANTES da decisao final do fence.  Um
     * leitor que veja 0 depois de publicar o fence nunca pode ser um ticket
     * deste schedule; se a checagem final negar, o incremento e desfeito. */
    active_.store(slot + 1, std::memory_order_release);
    if (sticky_fence_.load(std::memory_order_acquire)) {
        tickets_[slot] = 0;
        active_.store(slot, std::memory_order_release);
        last_error_.store(schedule_error::fenced, std::memory_order_relaxed);
        return 0;
    }
    ++activity_generation_;
    last_error_.store(schedule_error::none, std::memory_order_relaxed);
    return id;
}

gate::schedule_error gate::last_schedule_error() const {
    /* BOUNDED: load atomico; nenhum mutex no caminho com display lock. */
    return last_error_.load(std::memory_order_relaxed);
}

bool gate::enter(std::uint32_t ticket) {
    /* A0: mesmo recheck antes do mutex.  paused/fenced entram aqui para que uma
     * entrada ja recusada (ex.: stop normal) nao publique claim transitorio. */
    if (ticket == 0 || sticky_fence_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire) ||
        fenced_.load(std::memory_order_acquire))
        return false;
    /* DRAIN/DEADLINE: reivindica in-flight ANTES da decisao final de admissao.
     * Um leitor que observe 0 depois de publicar o fence nunca pode ser um
     * envio deste enter; negado, o claim e devolvido sob o mutex. */
    ++in_flight_;
    bool allowed = false;
    bool drained = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        allowed = !fenced_ && !paused_ && !sticky_fence_.load(std::memory_order_acquire);
        if (allowed) {
            const std::size_t count = active_.load(std::memory_order_relaxed);
            std::size_t index = count;
            for (std::size_t i = 0; i < count; ++i) {
                if (tickets_[i] == ticket) {
                    index = i;
                    break;
                }
            }
            allowed = index != count; /* stale/invalidado */
        }
        if (allowed) {
            ++activity_generation_;
        } else {
            --in_flight_;
            drained = in_flight_.load(std::memory_order_relaxed) == 0;
        }
    }
    if (!allowed && drained && ops_.signal != nullptr)
        ops_.signal(ops_.context); /* transicao para 0: acorda o arm */
    return allowed;
}

void gate::exit() {
    bool drained = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (in_flight_.load(std::memory_order_relaxed) == 0)
            return;
        --in_flight_;
        drained = in_flight_.load(std::memory_order_relaxed) == 0;
    }
    if (drained && ops_.signal != nullptr)
        ops_.signal(ops_.context);
}

void gate::cancel(std::uint32_t ticket) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t count = active_.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < count; ++i) {
        if (tickets_[i] != ticket)
            continue;
        for (std::size_t j = i + 1; j < count; ++j)
            tickets_[j - 1] = tickets_[j];
        tickets_[count - 1] = 0;
        active_.store(count - 1, std::memory_order_release);
        return;
    }
}

void gate::invalidate(std::uint32_t ticket) {
    cancel(ticket);
}

void gate::invalidate_all() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &ticket : tickets_)
        ticket = 0;
    active_.store(0, std::memory_order_release);
}

void gate::pause() {
    std::lock_guard<std::mutex> lock(mutex_);
    paused_ = true;
    ++pause_epoch_; /* nova epoca: prova anterior fica stale (ABA) */
}

std::uint64_t gate::pause_epoch() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pause_epoch_;
}

bool gate::paused() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return paused_;
}

bool gate::prove_clean(resume_proof *out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!paused_ || active_.load(std::memory_order_relaxed) != 0 || in_flight_.load(std::memory_order_relaxed) != 0)
        return false;
    if (out != nullptr)
        *out = resume_proof(activity_generation_, pause_epoch_);
    return true;
}

gate::resume_result gate::resume(const resume_proof &proof) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sticky_fence_.load(std::memory_order_acquire))
        return resume_result::fenced; /* A0 sticky: restart nao rearma */
    if (quarantined_)
        return resume_result::quarantined;
    if (fenced_)
        return resume_result::fenced;
    if (!paused_)
        return resume_result::not_paused;
    if (active_.load(std::memory_order_relaxed) != 0 || in_flight_.load(std::memory_order_relaxed) != 0)
        return resume_result::dirty;
    if (!proof.valid_ || proof.generation_ != activity_generation_ || proof.epoch_ != pause_epoch_)
        return resume_result::stale_proof;
    paused_ = false;
    return resume_result::resumed;
}

void gate::quarantine() {
    std::lock_guard<std::mutex> lock(mutex_);
    quarantined_ = true;
}

bool gate::quarantined() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return quarantined_;
}

gate::arm_result gate::arm(std::uint32_t timeout_ms) {
    {
        sticky_fence_.store(true, std::memory_order_release);
        /* A0: aquisicao NON-BLOCKING (0-wait sob display lock).  Sem o lock o
         * fence sticky ja esta publicado; falha fechado sem escrever estado. */
        std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock())
            return arm_result::timeout;
        fenced_ = true;
        if (quarantined_) {
            timed_out_ = true; /* fail-closed: nunca sucesso falso */
            return arm_result::timeout;
        }
        /* Publica o fence primeiro; o wait abaixo nao segura o mutex. */
        const std::size_t in_flight = in_flight_.load(std::memory_order_acquire);
        if (timeout_ms == 0 && in_flight != 0) {
            timed_out_ = true;
            return arm_result::timeout;
        }
        if (in_flight == 0) {
            timed_out_ = false;
            return arm_result::drained;
        }
    }
    const bool signaled = ops_.wait != nullptr && ops_.wait(ops_.context, timeout_ms);
    std::lock_guard<std::mutex> lock(mutex_);
    if (quarantined_ || !signaled || in_flight_.load(std::memory_order_acquire) != 0) {
        timed_out_ = true; /* sticky */
        return arm_result::timeout;
    }
    timed_out_ = false;
    return arm_result::drained;
}

bool gate::fenced() const {
    if (sticky_fence_.load(std::memory_order_acquire))
        return true;
    std::lock_guard<std::mutex> lock(mutex_);
    return fenced_;
}

void gate::fence_nowait() {
    /* A0: publica o fence sticky SEM std::mutex e sem esperar callback. */
    sticky_fence_.store(true, std::memory_order_release);
}

std::size_t gate::pending_jobs() const {
    return pending_jobs_.load(std::memory_order_acquire);
}

void gate::job_reserved() {
    pending_jobs_.fetch_add(1, std::memory_order_acq_rel);
}

void gate::job_freed() {
    /* -1 exato: só quando o job sai do registro (nunca por cancel/invalidate). */
    pending_jobs_.fetch_sub(1, std::memory_order_acq_rel);
}

bool gate::sticky_fenced() const {
    return sticky_fence_.load(std::memory_order_acquire);
}

bool gate::timed_out() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return timed_out_;
}

std::size_t gate::in_flight() const {
    /* BOUNDED: sem mutex; ver a invariante dos contadores no header. */
    return in_flight_.load(std::memory_order_acquire);
}

std::size_t gate::active_tickets() const {
    /* BOUNDED: sem mutex; ver a invariante dos contadores no header. */
    return active_.load(std::memory_order_acquire);
}

} // namespace cyberdeck_portal::click_gate
