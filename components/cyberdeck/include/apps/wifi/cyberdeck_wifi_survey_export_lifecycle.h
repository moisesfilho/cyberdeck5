#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

namespace cyberdeck_wifi_survey_export {

enum class admission { accepted, denied, full, unavailable };
enum class token_terminal { none, published, failed, cancelled };
enum class quiesce_result { completed, timeout, busy };

/* Injected side effects of the survey export lifecycle (NEG-SURVEY-QUIESCE-01..11).
 *
 * `enqueue`, `commit_gate`, `cancel_gate` and `wake_worker` MUST be
 * non-blocking: the lifecycle calls them while holding its single admission
 * mutex, so the fence and the queue/gate transition never interleave with an
 * admit/commit.  `wait_worker_exit` is the only blocking callback; it runs
 * WITHOUT the mutex and is bounded by the remaining budget. */
struct lifecycle_ops {
    void *context = nullptr;
    /* Reserve the job and enqueue it (job + start gate created here). */
    bool (*enqueue)(void *context, std::uint32_t token) = nullptr;
    /* Give the start gate of the gated job (confirmed export). */
    bool (*commit_gate)(void *context, std::uint32_t token) = nullptr;
    /* Wake the gated job with a cancel marker so the worker discards it. */
    bool (*cancel_gate)(void *context, std::uint32_t token) = nullptr;
    /* Wake the worker's receive (sentinel). */
    void (*wake_worker)(void *context) = nullptr;
    /* Bounded wait for the worker's own exit confirmation (done semaphore). */
    bool (*wait_worker_exit)(void *context, std::uint64_t remaining_ms) = nullptr;
    std::uint64_t (*now_ms)(void *context) = nullptr;
};

/* Lifecycle/admission domain of the `wifi_survey_io` owner.
 *
 * One mutex guards the fence, the gated token, admission and the terminal
 * state, so an admit/commit racing the fence always resolves on one side:
 * - after the fence, `admit` returns `denied` without enqueueing, and `commit`
 *   never releases the gate: it moves the token to terminal `cancelled` and
 *   wakes the gated job with a cancel marker.
 * - a gated job cancelled by `quiesce` never reaches `persist_document`.
 * - `persisted` records the I/O ACK independently of the UI pump: a durable
 *   success is terminal `published` and is NEVER downgraded to `failed`.
 * - `quiesce` closes the fence once, resolves the gated job, wakes both worker
 *   wait points and waits for the worker's exit with the remaining budget of a
 *   single absolute deadline.  `timeout_ms == 0` denies without touching any
 *   resource.  A timeout is sticky (quarantine) and releases nothing; a later
 *   `quiesce` may still consume the tardy exit.
 * The lifecycle never calls an owner port, never touches LVGL, SD, the radio,
 * grant/listener/ACTIVE and never deletes the worker task. */
class lifecycle {
  public:
    explicit lifecycle(const lifecycle_ops &ops) noexcept;
    lifecycle(const lifecycle &) = delete;
    lifecycle &operator=(const lifecycle &) = delete;

    /* --- admission domain --- */
    admission admit(std::uint32_t token);
    /* false = the fence won: no gate is given, the token is terminal cancelled. */
    bool commit(std::uint32_t token);
    bool busy() const;
    std::uint32_t gated_token() const;

    /* --- worker side --- */
    bool stop_requested() const;
    bool take_cancelled(std::uint32_t token);
    void persisted(std::uint32_t token, bool ok);
    void worker_exited();
    token_terminal terminal(std::uint32_t token) const;

    /* --- quiesce --- */
    quiesce_result quiesce(std::uint32_t timeout_ms);
    bool admission_open() const;
    bool quiesced() const;
    bool timed_out() const;

  private:
    mutable std::mutex mutex_;
    lifecycle_ops ops_{};
    bool closed_ = false;
    bool quiesced_ = false;
    bool timed_out_ = false;
    bool quiescing_ = false;
    bool busy_ = false;
    std::uint32_t gated_ = 0;
    std::uint32_t in_flight_ = 0;
    std::uint32_t cancelled_ = 0;
    std::uint32_t token_ = 0;
    token_terminal terminal_ = token_terminal::none;
    std::atomic<bool> stop_requested_{false};
};

} // namespace cyberdeck_wifi_survey_export
