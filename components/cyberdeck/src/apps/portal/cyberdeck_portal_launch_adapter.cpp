#include "apps/portal/cyberdeck_portal_launch_adapter.h"

#include <new>

namespace cyberdeck_portal::handoff {

bool rtos_ops_complete(const rtos_ops &ops) {
    return ops.sem_create_binary != nullptr && ops.sem_take != nullptr && ops.sem_give != nullptr &&
           ops.sem_delete != nullptr && ops.task_create != nullptr && ops.self_delete != nullptr &&
           ops.report_worker_exit != nullptr && ops.now_us != nullptr;
}

task_launcher::task_launcher(const rtos_ops &ops) noexcept : ops_(ops) {}

/* Diagnostics are lock-free on purpose: a join may hold `mutex_` for up to the
 * handoff deadline, and these getters must never block the caller's task. */
bool task_launcher::quarantined() const noexcept {
    return quarantined_.load(std::memory_order_acquire);
}

bool task_launcher::joined() const noexcept {
    return joined_.load(std::memory_order_acquire);
}

bool task_launcher::holds_request() const noexcept {
    return has_request_.load(std::memory_order_acquire);
}

void *task_launcher::task_handle() const noexcept {
    return task_handle_.load(std::memory_order_acquire);
}

launch_result task_launcher::launch(worker_entry entry, void *arg) noexcept {
    if (entry == nullptr || !rtos_ops_complete(ops_))
        return launch_result::failed;

    std::lock_guard<std::mutex> lock(mutex_);
    if (pending_ != nullptr || joined_.load(std::memory_order_acquire) || failed_)
        return launch_result::failed;

    /* Monotonic baseline sampled BEFORE any worker exists: the join must never
     * measure a window that starts after the launch. */
    launch_now_ = ops_.now_us(ops_.context);
    has_launch_now_ = true;

    /* `done` is binary and exists BEFORE the task: the worker's give can never
     * be lost, and a second give cannot count as a second token. */
    void *done = ops_.sem_create_binary(ops_.context);
    if (done == nullptr) {
        failed_ = true;
        return launch_result::failed;
    }
    auto *pending = new (std::nothrow) request{this, entry, arg};
    if (pending == nullptr) {
        ops_.sem_delete(ops_.context, done);
        failed_ = true;
        return launch_result::failed;
    }
    done_ = done;
    pending_ = pending;
    has_request_.store(true, std::memory_order_release);
    armed_.store(true, std::memory_order_release);

    void *handle = nullptr;
    if (!ops_.task_create(ops_.context, &task_launcher::worker_thunk, pending, k_stack_bytes, k_priority, &handle)) {
        /* Observable creation failure: no worker exists, so every resource
         * created here is released synchronously (no orphan semaphore, request
         * context or handle). */
        armed_.store(false, std::memory_order_release);
        ops_.sem_delete(ops_.context, done_);
        done_ = nullptr;
        delete pending_;
        pending_ = nullptr;
        has_request_.store(false, std::memory_order_release);
        failed_ = true;
        return launch_result::failed;
    }
    task_handle_.store(handle, std::memory_order_release);
    return launch_result::scheduled;
}

join_result task_launcher::join(std::uint64_t deadline_us) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (joined_.load(std::memory_order_acquire))
        return join_result::joined;
    if (pending_ == nullptr || done_ == nullptr || failed_)
        return join_result::not_started;

    const std::uint64_t now = ops_.now_us(ops_.context);
    /* Regressive/invalid clock, including a regression between `launch` and the
     * FIRST join: nothing is taken or released and the quarantine is sticky. */
    if ((has_launch_now_ && now < launch_now_) || (has_now_ && now < last_now_)) {
        quarantined_.store(true, std::memory_order_release);
        return join_result::clock_invalid;
    }
    has_now_ = true;
    last_now_ = now;

    /* Same ABSOLUTE deadline as the handoff: never a per-task window. */
    if (now >= deadline_us) {
        quarantined_.store(true, std::memory_order_release);
        return join_result::timeout;
    }
    if (!ops_.sem_take(ops_.context, done_, deadline_us - now)) {
        /* Quarantine: the task is NOT deleted and done/context/handle are
         * retained for a later join. */
        quarantined_.store(true, std::memory_order_release);
        return join_result::timeout;
    }

    task_handle_.store(nullptr, std::memory_order_release); /* never read or used */
    release_after_done();
    joined_.store(true, std::memory_order_release);
    quarantined_.store(false, std::memory_order_release);
    return join_result::joined;
}

bool task_launcher::cancel_start() noexcept {
    return armed_.exchange(false, std::memory_order_acq_rel);
}

void task_launcher::worker_thunk(void *arg) noexcept {
    auto *pending = static_cast<request *>(arg);
    task_launcher *self = pending->launcher;
    /* Copy everything needed BEFORE the give: the joining owner may free the
     * request context and delete the semaphore as soon as it observes `done`. */
    const rtos_ops ops = self->ops_;
    void *done = self->done_;

    /* Single-use start gate: a cancelled/quarantined worker, or a duplicated
     * entry, runs no owner code.  It still gives `done` and self-deletes. */
    if (self->armed_.exchange(false, std::memory_order_acq_rel))
        pending->entry(pending->arg);

    ops.report_worker_exit(ops.context);
    ops.sem_give(ops.context, done);
    ops.self_delete(ops.context); /* vTaskDelete(nullptr): the last action */
}

void task_launcher::release_after_done() noexcept {
    armed_.store(false, std::memory_order_release);
    if (done_ != nullptr) {
        ops_.sem_delete(ops_.context, done_);
        done_ = nullptr;
    }
    delete pending_;
    pending_ = nullptr;
    has_request_.store(false, std::memory_order_release);
}

} // namespace cyberdeck_portal::handoff
