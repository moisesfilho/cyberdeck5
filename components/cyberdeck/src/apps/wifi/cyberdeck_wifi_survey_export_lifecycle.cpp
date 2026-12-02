#include "apps/wifi/cyberdeck_wifi_survey_export_lifecycle.h"

namespace cyberdeck_wifi_survey_export {

lifecycle::lifecycle(const lifecycle_ops &ops) noexcept : ops_(ops) {}

bool lifecycle::busy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return busy_;
}

std::uint32_t lifecycle::gated_token() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return gated_;
}

bool lifecycle::stop_requested() const {
    return stop_requested_.load(std::memory_order_acquire);
}

bool lifecycle::admission_open() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !closed_;
}

bool lifecycle::quiesced() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return quiesced_;
}

bool lifecycle::timed_out() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return timed_out_;
}

token_terminal lifecycle::terminal(std::uint32_t token) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (token == 0 || token != token_)
        return token_terminal::none;
    return terminal_;
}

admission lifecycle::admit(std::uint32_t token) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_)
        return admission::denied;
    if (busy_ || gated_ != 0)
        return admission::full;
    if (token == 0 || ops_.enqueue == nullptr)
        return admission::unavailable;
    /* Fence, capacity and the queue/gate reservation share this mutex. */
    if (!ops_.enqueue(ops_.context, token))
        return admission::unavailable;
    busy_ = true;
    gated_ = token;
    in_flight_ = token;
    token_ = token;
    terminal_ = token_terminal::none;
    return admission::accepted;
}

bool lifecycle::commit(std::uint32_t token) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (token == 0 || token != gated_)
        return false;
    gated_ = 0;
    if (closed_) {
        /* The fence won the race: the gate is never given.  The job is woke with
         * a cancel marker and the token becomes terminal, so `busy` is never
         * left stuck. */
        cancelled_ = token;
        terminal_ = token_terminal::cancelled;
        busy_ = false;
        in_flight_ = 0;
        if (ops_.cancel_gate != nullptr)
            (void)ops_.cancel_gate(ops_.context, token);
        return false;
    }
    if (ops_.commit_gate == nullptr || !ops_.commit_gate(ops_.context, token)) {
        /* The gate could not be released: nothing will persist.  Resolve the
         * job and token deterministically instead of reporting false success. */
        cancelled_ = token;
        terminal_ = token_terminal::cancelled;
        busy_ = false;
        in_flight_ = 0;
        if (ops_.cancel_gate != nullptr)
            (void)ops_.cancel_gate(ops_.context, token);
        return false;
    }
    return true;
}

bool lifecycle::take_cancelled(std::uint32_t token) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (token == 0 || cancelled_ != token)
        return false;
    cancelled_ = 0;
    return true;
}

void lifecycle::persisted(std::uint32_t token, bool ok) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (token == 0 || token != token_)
        return;
    /* A durable success is final: a later failure signal (e.g. the UI result
     * queue full) must never downgrade it. */
    if (terminal_ == token_terminal::published)
        return;
    /* A cancelled (never confirmed) job must never be reported as persisted. */
    if (terminal_ == token_terminal::cancelled)
        return;
    if (in_flight_ == token)
        in_flight_ = 0;
    busy_ = false;
    terminal_ = ok ? token_terminal::published : token_terminal::failed;
}

void lifecycle::worker_exited() {
    stop_requested_.store(true, std::memory_order_release);
}

quiesce_result lifecycle::quiesce(std::uint32_t timeout_ms) {
    bool already_closed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (quiesced_)
            return quiesce_result::completed;
        if (quiescing_)
            return quiesce_result::busy;
        if (timeout_ms == 0)
            return quiesce_result::timeout;
        already_closed = closed_;
        closed_ = true;
        quiescing_ = true;
        stop_requested_.store(true, std::memory_order_release);
        if (gated_ != 0) {
            /* Job admitted but never confirmed: no persist, no SD lease.  Wake
             * it with the cancel marker and close the token explicitly. */
            cancelled_ = gated_;
            token_ = gated_;
            terminal_ = token_terminal::cancelled;
            busy_ = false;
            in_flight_ = 0;
            if (ops_.cancel_gate != nullptr)
                (void)ops_.cancel_gate(ops_.context, gated_);
            gated_ = 0;
        }
    }
    (void)already_closed;
    if (ops_.wake_worker != nullptr)
        ops_.wake_worker(ops_.context);

    std::uint64_t remaining_ms = timeout_ms;
    if (ops_.now_ms != nullptr) {
        const std::uint64_t start = ops_.now_ms(ops_.context);
        const std::uint64_t now = ops_.now_ms(ops_.context);
        /* One absolute deadline: a regressive/invalid clock denies instead of
         * widening the wait. */
        if (now < start)
            remaining_ms = 0;
        else {
            const std::uint64_t deadline = start + timeout_ms;
            remaining_ms = now >= deadline ? 0 : deadline - now;
        }
    }
    const bool exited =
        remaining_ms != 0 && ops_.wait_worker_exit != nullptr && ops_.wait_worker_exit(ops_.context, remaining_ms);

    std::lock_guard<std::mutex> lock(mutex_);
    quiescing_ = false;
    if (exited) {
        quiesced_ = true;
        timed_out_ = false;
        return quiesce_result::completed;
    }
    /* Quarantine: nothing is released, no task is deleted, no second worker
     * may be created; a later quiesce can still drain the tardy exit. */
    timed_out_ = true;
    return quiesce_result::timeout;
}

} // namespace cyberdeck_wifi_survey_export
