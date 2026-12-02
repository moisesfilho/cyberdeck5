#include "apps/portal/cyberdeck_portal_input_fence.h"

namespace cyberdeck_portal::input_fence {

void policy::arm() {
    std::lock_guard<std::mutex> lock(mutex_);
    /* Sticky: uma vez armado, nunca reabre; repeticao e no-op. */
    armed_ = true;
}

void policy::mark_timeout() {
    std::lock_guard<std::mutex> lock(mutex_);
    armed_ = true;
    timed_out_ = true;
}

bool policy::resume_after_restore(bool restored) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!armed_ || !restored)
        return false;
    armed_ = false;
    timed_out_ = false;
    return true;
}

decision policy::admit(source origin, bool physical_confirmation_active) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!armed_)
        return decision::allow;
    if (origin == source::physical) {
        return physical_confirmation_active ? decision::allow : decision::deny_physical_outside_confirmation;
    }
    ++denied_remote_;
    return decision::deny_remote;
}

bool policy::armed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return armed_;
}

bool policy::timed_out() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return timed_out_;
}

reserve_result policy::reserve_remote(remote_commit commit, void *context) {
    if (commit == nullptr)
        return reserve_result::backpressure;
    /* LINEARIZADO com `arm()`: o commit (enqueue com espera ZERO no lock da fila
     * HTTP) roda enquanto o mutex da politica esta em maos, entao um arm
     * concorrente espera e nunca ha enqueue depois de arm com resposta 202.  A
     * ordem de lock e politica->fila HTTP; nenhum caminho segura a fila HTTP e
     * adquire a politica (o worker faz receive fora do mutex e o dispatcher usa
     * o proprio mutex), e `commit` NAO pode chamar a politica (sem reentrancia). */
    std::lock_guard<std::mutex> lock(mutex_);
    if (armed_) {
        ++denied_remote_;
        return reserve_result::fenced;
    }
    ++reservations_;
    switch (commit(context)) {
    case 0:
        return reserve_result::reserved;
    case 1:
        return reserve_result::fenced;
    default:
        return reserve_result::backpressure;
    }
}

std::uint64_t policy::reservations() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return reservations_;
}

std::uint32_t policy::denied_remote() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return denied_remote_;
}

} // namespace cyberdeck_portal::input_fence
