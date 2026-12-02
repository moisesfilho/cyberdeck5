#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

#include "apps/portal/cyberdeck_portal_launch_rtos.h"

namespace cyberdeck_portal::handoff {

/* Outcome of a bounded join. */
enum class join_result : std::uint8_t {
    joined,        /* done consumed; handle invalidated and resources released */
    timeout,       /* absolute deadline reached: everything retained */
    not_started,   /* launch never succeeded */
    clock_invalid, /* `now_us` regressed/invalid: fail terminal, release nothing */
};

/* FreeRTOS worker owner for `ports.launch` (the "launch adapter").
 *
 * `launch` creates the binary `done` semaphore BEFORE the task, then creates the
 * worker with an explicit stack (`k_stack_bytes`) and priority (`k_priority`).
 * The worker runs `entry(arg)` at most once (single-use start gate), reports its
 * stack high-water mark, gives `done` and only then self-deletes.  `launch`
 * never waits for the worker and never runs `entry` on the caller thread.
 *
 * `launch` samples `now_us` BEFORE creating the worker and keeps it as the
 * launch baseline.  `join(deadline_us)` receives the handoff's ABSOLUTE
 * monotonic deadline (the owner computes it once) and waits at most
 * `deadline - now`: it never invents its own window.  A sample below the launch
 * baseline or below the previous join sample is a regressive/invalid clock and
 * returns `clock_invalid` with ZERO take and ZERO release, leaving the adapter
 * quarantined (sticky until a join with a valid clock consumes `done`).
 * Success releases exactly once and invalidates the handle without ever reading
 * or using it.  A timeout quarantines: the task is NEVER deleted and `done`, the
 * request context and the handle are retained so a later join may consume a
 * tardy `done`.  `cancel_start()` disarms a worker that has not entered yet, so
 * a task that starts after the timeout runs no owner code but still gives
 * `done` and self-deletes (otherwise the later join would leak); the race with
 * an entry already running is resolved by the same atomic.
 *
 * Single-entry guarantee and its boundary: the start gate guarantees at most one
 * `entry(arg)` for the life of this launcher (and a duplicated invocation while
 * the request is still owned runs no owner code and cannot double-count the
 * binary `done`).  Once a join consumes `done` and releases the request context,
 * the seam MUST NOT invoke the entry again: a real RTOS task function cannot
 * return and cannot be "invoked twice", so this is a seam contract
 * (`task_create` starts exactly one task), not a race the adapter can absorb.
 * After `done` is given the worker's only remaining action is
 * `self_delete`.  A seam that reports failure after starting the task, or that
 * invokes the thunk more than once, violates the contract.
 *
 * Diagnostics: `joined`, `quarantined`, `holds_request` and `task_handle` are
 * lock-free reads, so they stay responsive while another task is blocked in
 * `join`.  They are diagnostics only: synchronization must use the `join`
 * result, never these getters.  `task_handle` keeps the value published by
 * `launch` until a join consumes `done`, as NEG-LAUNCH-ESP-05 requires; once the
 * worker finished, that handle may already be stale (TCB recycled), so it is
 * reported as-is and MUST never be dereferenced, compared for liveness or freed
 * by anyone - the join invalidates it without reading it.
 *
 * Lifetime: the launcher, `rtos_ops::context` and the orchestrator passed as
 * `arg` must outlive the worker.  There is NO join in the destructor, no detach
 * and no free before `done`: the lifecycle owner joins from a non-LVGL context
 * after the handoff reaches a terminal state.  `launch`, `join` and
 * `cancel_start` are serialized internally, so concurrent requests cannot
 * create a second task or release twice.
 *
 * This class owns no owner port, no UI, no grant/listener and no reboot: it only
 * runs the single `worker_entry` it was given. */
class task_launcher final {
  public:
    /* Explicit, named parameters: never the pthread default (3072 B / prio 5). */
    static constexpr std::uint32_t k_stack_bytes = 8192;
    static constexpr unsigned k_priority = 3;

    task_launcher() = default;
    explicit task_launcher(const rtos_ops &ops) noexcept;
    task_launcher(const task_launcher &) = delete;
    task_launcher &operator=(const task_launcher &) = delete;
    /* No destructor wait (see the lifetime contract above). */
    ~task_launcher() = default;

    launch_result launch(worker_entry entry, void *arg) noexcept;
    join_result join(std::uint64_t deadline_us) noexcept;
    /* Returns true when the entry had not started yet and was prevented. */
    bool cancel_start() noexcept;

    bool quarantined() const noexcept;
    bool joined() const noexcept;
    /* Request context still owned by the launcher (freed only after `done`). */
    bool holds_request() const noexcept;
    /* Diagnostic only: nullptr before a successful launch and after a join;
     * never dereferenced or freed by this class. */
    void *task_handle() const noexcept;

  private:
    struct request {
        task_launcher *launcher;
        worker_entry entry;
        void *arg;
    };

    static void worker_thunk(void *arg) noexcept;
    void release_after_done() noexcept;

    rtos_ops ops_{};
    mutable std::mutex mutex_;
    std::atomic<bool> armed_{false};
    void *done_ = nullptr;
    request *pending_ = nullptr;
    bool failed_ = false;
    /* Monotonic guards: the launch baseline and the last accepted join sample. */
    bool has_launch_now_ = false;
    std::uint64_t launch_now_ = 0;
    bool has_now_ = false;
    std::uint64_t last_now_ = 0;
    /* Lock-free diagnostics (see the class contract). */
    std::atomic<bool> quarantined_{false};
    std::atomic<bool> joined_{false};
    std::atomic<bool> has_request_{false};
    std::atomic<void *> task_handle_{nullptr};
};

} // namespace cyberdeck_portal::handoff
