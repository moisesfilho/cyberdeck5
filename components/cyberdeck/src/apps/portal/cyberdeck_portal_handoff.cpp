#include "apps/portal/cyberdeck_portal_handoff.h"

#include <limits>

namespace cyberdeck_portal::handoff {
namespace {

using step_fn = step_result (*)(void *, std::uint64_t);

bool complete(const ports &value) {
    return value.input_fence != nullptr && value.serial_stop != nullptr && value.http_phase1_fence != nullptr &&
           value.http_phase2_stop != nullptr && value.ota_quiesce != nullptr && value.image_quiesce != nullptr &&
           value.music_quiesce != nullptr && value.cat_quiesce != nullptr && value.completion_quiesce != nullptr &&
           value.survey_export_quiesce != nullptr && value.audit_save_drain != nullptr &&
           value.audit_quiesce != nullptr && value.ssh_disconnect != nullptr && value.time_sync_stop != nullptr &&
           value.wifi_predrain != nullptr && value.event_log_quiesce != nullptr && value.begin_close != nullptr &&
           value.drain != nullptr && value.recheck != nullptr && value.now_us != nullptr && value.launch != nullptr;
}

} // namespace

const char *orchestrator::failed_step() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return failed_step_;
}

void orchestrator::fail(const char *step) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        failed_step_ = step;
    }
    state_.store(state::failed_closed, std::memory_order_release);
}

void orchestrator::dispatch(void *arg) {
    auto *self = static_cast<orchestrator *>(arg);
    bool expected = false;
    if (!self->entered_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return; /* exactly one sequence, even with a duplicated entry */
    self->worker_active_.store(true, std::memory_order_release);
    self->run_sequence();
    self->worker_active_.store(false, std::memory_order_release);
}

std::uint64_t orchestrator::sample_remaining() {
    const std::uint64_t now = ports_.now_us(ports_.context);
    if (now < last_clock_) {
        /* Regressive/invalid clock: fail terminal instead of widening the
         * window (remember `last_clock_` starts at `begin`). */
        clock_fault_ = true;
        return 0;
    }
    last_clock_ = now;
    return now >= deadline_ ? 0 : deadline_ - now;
}

bool orchestrator::budget_for(const char *step, std::uint64_t &left) {
    left = sample_remaining();
    if (clock_fault_) {
        fail("clock");
        return false;
    }
    if (left == 0) {
        fail(step);
        return false;
    }
    return true;
}

bool orchestrator::reset() {
    if (state_.load(std::memory_order_acquire) == state::running ||
        worker_active_.load(std::memory_order_acquire))
        return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_.load(std::memory_order_acquire) == state::running ||
        worker_active_.load(std::memory_order_acquire))
        return false;
    /* Close the entry gate before reopening `request`: a launcher that invokes
     * the entry late must not re-run the old sequence. */
    entered_.store(false, std::memory_order_release);
    failed_step_ = nullptr;
    ports_ = {};
    deadline_ = 0;
    budget_ = 0;
    last_clock_ = 0;
    clock_fault_ = false;
    state_.store(state::idle, std::memory_order_release);
    return true;
}

request_result orchestrator::request(const ports &ports, std::uint64_t budget_us) {
    state expected = state::idle;
    if (!state_.compare_exchange_strong(expected, state::running, std::memory_order_acq_rel)) {
        if (expected == state::failed_closed)
            return request_result::terminal_failed;
        return request_result::already_active; /* running or ready_to_grant */
    }

    if (budget_us == 0 || !complete(ports)) {
        fail(budget_us == 0 ? "deadline" : "ports");
        return request_result::invalid_argument;
    }
    const std::uint64_t begin = ports.now_us(ports.context);
    if (budget_us > std::numeric_limits<std::uint64_t>::max() - begin) {
        /* Saturating would widen the deadline; reject without touching owners. */
        fail("deadline");
        return request_result::invalid_argument;
    }
    ports_ = ports;
    budget_ = budget_us;
    deadline_ = begin + budget_us;
    last_clock_ = begin;
    clock_fault_ = false;

    /* Only scheduling happens on the caller thread: no owner I/O, no join. */
    if (ports_.launch(ports_.context, &orchestrator::dispatch, this) != launch_result::scheduled) {
        fail("launch");
        return request_result::launch_failed;
    }
    return request_result::started;
}

void orchestrator::run_sequence() {
    /* A launcher that reports failure (or the module already terminal) must not
     * run a single port, even if the entry is invoked late. */
    if (state_.load(std::memory_order_acquire) != state::running)
        return;

    const auto run = [this](const char *name, step_fn step) -> bool {
        std::uint64_t left = 0;
        if (!budget_for(name, left))
            return false;
        if (step(ports_.context, left) != step_result::ok) {
            fail(name);
            return false;
        }
        return true;
    };

    /* Canonical order (NEG-HANDOFF-12); each step runs exactly once and a
     * failure aborts immediately in FAILED_CLOSED. */
    if (!run("input_fence", ports_.input_fence))
        return;
    if (!run("serial_stop", ports_.serial_stop))
        return;
    if (!run("http_phase1_fence", ports_.http_phase1_fence))
        return;
    if (!run("http_phase2_stop", ports_.http_phase2_stop))
        return;
    if (!run("ota_quiesce", ports_.ota_quiesce))
        return;
    if (!run("image_quiesce", ports_.image_quiesce))
        return;
    if (!run("music_quiesce", ports_.music_quiesce))
        return;
    if (!run("cat_quiesce", ports_.cat_quiesce))
        return;
    if (!run("completion_quiesce", ports_.completion_quiesce))
        return;
    if (!run("survey_export_quiesce", ports_.survey_export_quiesce))
        return;
    if (!run("audit_save_drain", ports_.audit_save_drain))
        return;
    if (!run("audit_quiesce", ports_.audit_quiesce))
        return;
    if (!run("ssh_disconnect", ports_.ssh_disconnect))
        return;
    if (!run("time_sync_stop", ports_.time_sync_stop))
        return;
    if (!run("wifi_predrain", ports_.wifi_predrain))
        return;
    if (!run("event_log_quiesce", ports_.event_log_quiesce))
        return;

    std::uint64_t left = 0;
    if (!budget_for("begin_close", left))
        return;
    const std::uint64_t owner = ports_.begin_close(ports_.context);
    if (owner == 0) {
        fail("begin_close");
        return;
    }
    if (!budget_for("drain", left))
        return;
    if (ports_.drain(ports_.context, owner, left) != step_result::ok) {
        fail("drain");
        return;
    }
    /* Recheck runs only after the drain and immediately before READY_TO_GRANT. */
    if (!run("recheck", ports_.recheck))
        return;

    state_.store(state::ready_to_grant, std::memory_order_release);
}

} // namespace cyberdeck_portal::handoff
