#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

namespace cyberdeck_portal::handoff {

enum class state : std::uint8_t { idle, running, ready_to_grant, failed_closed };
enum class step_result : std::uint8_t { ok, failed, timeout, busy };
enum class request_result : std::uint8_t {
    started,
    already_active,
    terminal_failed,
    invalid_argument,
    launch_failed,
};

/* Outcome of the injected asynchronous launcher: `scheduled` means the worker
 * was accepted and WILL run `entry(arg)` on another execution context; `failed`
 * means nothing was started and `entry` will never run. */
enum class launch_result : std::uint8_t { scheduled, failed };

/* Worker entry point handed to `ports::launch`; `arg` is the orchestrator that
 * owns the sequence.  The module never creates, detaches or joins a thread. */
using worker_entry = void (*)(void *);

/* Narrow injected ports for the portal handoff (NEG-HANDOFF-01..12).
 *
 * Every step receives the SAME global monotonic deadline's remaining time; a
 * port must never block under the LVGL lock and must leave the physical
 * confirmation modal's keys (Enter/Esc/Confirm/Cancel) dispatched.  The
 * orchestrator never grants, opens a listener, reopens normal HTTP/SD, reboots
 * or stops the radio: it only fences/quiesces owners and ends in
 * READY_TO_GRANT or FAILED_CLOSED for a future consumer.
 *
 * `begin_close` returns the fence owner token (0 = failure) and `drain` must
 * wait for that owner with the remaining budget, outside its own critical
 * section.  `recheck` runs only after drain: mount present,
 * persistence_failed()==false, Wi-Fi fence active, same epoch and
 * network_changed()==false.
 *
 * `now_us` is the single clock source: it must be monotonic and non-blocking
 * (production: esp_timer/steady clock).  A sample that goes backwards, even to
 * before the first one, is an invalid window and ends the sequence in
 * FAILED_CLOSED before the next step; the budget is never widened. */
struct ports {
    void *context = nullptr;
    step_result (*input_fence)(void *context, std::uint64_t remaining_us) = nullptr;
    step_result (*serial_stop)(void *context, std::uint64_t remaining_us) = nullptr;
    step_result (*http_phase1_fence)(void *context, std::uint64_t remaining_us) = nullptr;
    step_result (*http_phase2_stop)(void *context, std::uint64_t remaining_us) = nullptr;
    step_result (*ota_quiesce)(void *context, std::uint64_t remaining_us) = nullptr;
    step_result (*image_quiesce)(void *context, std::uint64_t remaining_us) = nullptr;
    step_result (*music_quiesce)(void *context, std::uint64_t remaining_us) = nullptr;
    step_result (*cat_quiesce)(void *context, std::uint64_t remaining_us) = nullptr;
    step_result (*completion_quiesce)(void *context, std::uint64_t remaining_us) = nullptr;
    /* WiFi survey export worker (`wifi_survey_io` -> persist_document ->
     * acquire_global(WRITE)): a real SD writer that must be fenced/joined here,
     * after completion_quiesce and before audit_save_drain/begin_close. */
    step_result (*survey_export_quiesce)(void *context, std::uint64_t remaining_us) = nullptr;
    /* WiFi audit save/export drain must precede audit quiesce (an in-flight
     * export makes audit_controller::quiesce arm persistence_failed). */
    step_result (*audit_save_drain)(void *context, std::uint64_t remaining_us) = nullptr;
    step_result (*audit_quiesce)(void *context, std::uint64_t remaining_us) = nullptr;
    step_result (*ssh_disconnect)(void *context, std::uint64_t remaining_us) = nullptr;
    step_result (*time_sync_stop)(void *context, std::uint64_t remaining_us) = nullptr;
    /* WiFi B1: predrain runs while the SD gate is still OPEN. */
    step_result (*wifi_predrain)(void *context, std::uint64_t remaining_us) = nullptr;
    /* Logger quiesce runs AFTER every owner that can produce lines. */
    step_result (*event_log_quiesce)(void *context, std::uint64_t remaining_us) = nullptr;
    std::uint64_t (*begin_close)(void *context) = nullptr;
    step_result (*drain)(void *context, std::uint64_t owner, std::uint64_t remaining_us) = nullptr;
    step_result (*recheck)(void *context, std::uint64_t remaining_us) = nullptr;
    std::uint64_t (*now_us)(void *context) = nullptr;
    /* Asynchronous launcher (see `launch_result`).  It MUST start `entry(arg)`
     * on a different execution context and must never run it inline on the
     * caller thread.  On `failed` it must guarantee that no worker exists and
     * that `entry` will never be called.  Stack size, priority and task
     * creation belong to the ESP adapter (explicit stack), not to this module:
     * no production code here creates or joins a thread. */
    launch_result (*launch)(void *context, worker_entry entry, void *arg) = nullptr;
};

/* One sequence per *activation*.
 *
 * `request` only claims the state, validates budget/ports/deadline, samples the
 * clock once and calls `launch`; it performs NO owner I/O and never waits for
 * the worker, so it is safe on the physical/UI path (no LVGL lock is held by
 * this module).  A `launch` failure ends in FAILED_CLOSED with
 * `failed_step()=="launch"`, returns `launch_failed` and never touches a port;
 * a faulty launcher that still invokes the entry afterwards is ignored because
 * the state is already terminal.
 *
 * Reuse: after a terminal state AND after the owner joined the worker, the
 * lifecycle may call `reset()` to arm one more sequence (a second portal open
 * after a clean close).  `reset()` refuses while RUNNING, so a sequence can
 * never be re-entered or duplicated.
 *
 * Lifetime contract: `orchestrator`, `ports` and `ports::context` are
 * caller-owned and MUST stay alive while `current_state()` is `running` and,
 * for a reset, until the worker is provably joined.
 *
 * Concurrent/duplicate calls return `already_active` (running/ready) or
 * `terminal_failed` (failed) without invoking any port again.  `budget_us == 0`,
 * a `begin+budget` overflow or a missing port return `invalid_argument` with
 * terminal FAILED_CLOSED and no port call.  The final state is
 * READY_TO_GRANT or FAILED_CLOSED; nothing in this module grants, opens a
 * listener, goes ACTIVE, reopens SD/HTTP or reboots. */
class orchestrator final {
  public:
    orchestrator() = default;
    orchestrator(const orchestrator &) = delete;
    orchestrator &operator=(const orchestrator &) = delete;

    request_result request(const ports &ports, std::uint64_t budget_us);

    /* Arms one more sequence after a terminal state.  Refuses while RUNNING
     * (or if a worker could still be inside a port), so a reset can never
     * duplicate or overlap a sequence.  Call it only after the owner joined
     * the previous worker and the portal is closed. */
    bool reset();

    state current_state() const {
        return state_.load(std::memory_order_acquire);
    }
    /* Name of the step that failed, or nullptr.  Read-only diagnostic.  A
     * regressive/invalid clock is reported as "clock"; a rejected launcher as
     * "launch". */
    const char *failed_step() const;

  private:
    static void dispatch(void *arg);
    void run_sequence();
    std::uint64_t sample_remaining();
    bool budget_for(const char *step, std::uint64_t &left);
    void fail(const char *step);

    std::atomic<state> state_{state::idle};
    /* Exactly one sequence even if a faulty launcher invokes the entry twice. */
    std::atomic<bool> entered_{false};
    /* True from the worker entry until it returns: `reset()` refuses while the
     * previous worker could still be inside a port. */
    std::atomic<bool> worker_active_{false};
    mutable std::mutex mutex_;
    const char *failed_step_ = nullptr;
    ports ports_{};
    std::uint64_t deadline_ = 0;
    std::uint64_t budget_ = 0;
    /* Last clock sample; worker-side after `request` returns. */
    std::uint64_t last_clock_ = 0;
    bool clock_fault_ = false;
};

} // namespace cyberdeck_portal::handoff
