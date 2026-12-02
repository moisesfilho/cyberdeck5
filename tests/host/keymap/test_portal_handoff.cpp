#include "apps/portal/cyberdeck_portal_close_policy.h"
#include "apps/portal/cyberdeck_portal_handoff.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using cyberdeck_portal::handoff::launch_result;
using cyberdeck_portal::handoff::orchestrator;
using cyberdeck_portal::handoff::ports;
using cyberdeck_portal::handoff::request_result;
using cyberdeck_portal::handoff::state;
using cyberdeck_portal::handoff::step_result;
using cyberdeck_portal::handoff::worker_entry;

int failures = 0;
#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

struct fake {
    std::vector<std::string> order;
    std::vector<std::uint64_t> remaining;
    std::string fail_step;
    std::string block_step;
    std::uint64_t clock_us = 1000;
    std::uint64_t step_cost_us = 0;
    /* Clock regression probe (NEG-HANDOFF-11): after `rewind_step` runs, the
     * clock jumps BACKWARDS to the absolute `rewind_us`. */
    std::string rewind_step;
    std::uint64_t rewind_us = 0;
    /* Absolute regression on the Nth `now_us` sample (1 = the sample taken by
     * `request`, 2 = the sample of the first step). */
    std::uint64_t regress_on_call = 0;
    std::uint64_t regress_value = 0;
    std::uint64_t now_calls = 0;
    std::uint64_t drain_owner = 42;
    /* Caller-thread probe (NEG-HANDOFF-01): records whether any port ran on a
     * thread other than the one that called request(). */
    std::thread::id caller_id;
    std::atomic<bool> ran_off_caller{false};
    /* Injected asynchronous launcher (production code never creates threads). */
    int launch_calls = 0;
    bool refuse_launch = false;
    bool duplicate_entry = false;
    /* Captured launch arguments: a faulty launcher may invoke the entry after
     * reporting `failed`; the module must already be terminal. */
    worker_entry captured_entry = nullptr;
    void *captured_arg = nullptr;
    std::thread worker;
    std::thread extra_worker;
    std::mutex mutex;
    std::condition_variable cv;
    bool blocked_entered = false;
    bool release_blocked = false;

    ~fake() {
        join_worker();
    }

    void record(const char *name, std::uint64_t left, step_result result = step_result::ok) {
        std::unique_lock<std::mutex> lock(mutex);
        order.emplace_back(name);
        remaining.push_back(left);
        if (caller_id != std::thread::id{} && std::this_thread::get_id() != caller_id)
            ran_off_caller.store(true, std::memory_order_release);
        if (block_step == name) {
            blocked_entered = true;
            cv.notify_all();
            cv.wait_for(lock, std::chrono::seconds(5), [this] { return release_blocked; });
        }
        if (rewind_step == name)
            clock_us = rewind_us;
        else
            clock_us += step_cost_us;
        (void)result;
    }

    void release() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            release_blocked = true;
        }
        cv.notify_all();
    }

    void invoke_late_entry() {
        if (captured_entry != nullptr)
            captured_entry(captured_arg);
    }

    void join_worker() {
        if (worker.joinable())
            worker.join();
        if (extra_worker.joinable())
            extra_worker.join();
    }

    step_result step(const char *name, std::uint64_t left) {
        record(name, left);
        return fail_step == name ? step_result::timeout : step_result::ok;
    }

    static fake *self(void *context) {
        return static_cast<fake *>(context);
    }
#define FAKE_STEP(name)                                                                                                \
    static step_result name(void *context, std::uint64_t left) {                                                       \
        return self(context)->step(#name, left);                                                                       \
    }

    FAKE_STEP(input_fence)
    FAKE_STEP(serial_stop)
    FAKE_STEP(http_phase1_fence)
    FAKE_STEP(http_phase2_stop)
    FAKE_STEP(ota_quiesce)
    FAKE_STEP(image_quiesce)
    FAKE_STEP(music_quiesce)
    FAKE_STEP(cat_quiesce)
    FAKE_STEP(completion_quiesce)
    FAKE_STEP(survey_export_quiesce)
    FAKE_STEP(audit_save_drain)
    FAKE_STEP(audit_quiesce)
    FAKE_STEP(ssh_disconnect)
    FAKE_STEP(time_sync_stop)
    FAKE_STEP(wifi_predrain)
    FAKE_STEP(event_log_quiesce)
#undef FAKE_STEP

    static std::uint64_t begin_close(void *context) {
        auto *value = self(context);
        value->record("begin_close", 0);
        return value->fail_step == "begin_close" ? 0 : value->drain_owner;
    }

    static step_result drain(void *context, std::uint64_t owner, std::uint64_t left) {
        auto *value = self(context);
        CHECK(owner == value->drain_owner);
        value->record("drain", left);
        return value->fail_step == "drain" ? step_result::timeout : step_result::ok;
    }

    static step_result recheck(void *context, std::uint64_t left) {
        return self(context)->step("recheck", left);
    }

    static std::uint64_t now_us(void *context) {
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        ++value->now_calls;
        if (value->regress_on_call != 0 && value->now_calls == value->regress_on_call)
            return value->regress_value;
        return value->clock_us;
    }

    /* Host launcher for the port: the TEST owns the worker and joins it, the
     * module never sees a thread.  A refused launch starts nothing. */
    static launch_result launch(void *context, worker_entry entry, void *arg) {
        auto *value = self(context);
        ++value->launch_calls;
        value->captured_entry = entry;
        value->captured_arg = arg;
        if (value->refuse_launch)
            return launch_result::failed;
        value->worker = std::thread([entry, arg] { entry(arg); });
        if (value->duplicate_entry)
            value->extra_worker = std::thread([entry, arg] { entry(arg); });
        return launch_result::scheduled;
    }

    ports build() {
        ports value{};
        value.context = this;
        value.input_fence = input_fence;
        value.serial_stop = serial_stop;
        value.http_phase1_fence = http_phase1_fence;
        value.http_phase2_stop = http_phase2_stop;
        value.ota_quiesce = ota_quiesce;
        value.image_quiesce = image_quiesce;
        value.music_quiesce = music_quiesce;
        value.cat_quiesce = cat_quiesce;
        value.completion_quiesce = completion_quiesce;
        value.survey_export_quiesce = survey_export_quiesce;
        value.audit_save_drain = audit_save_drain;
        value.audit_quiesce = audit_quiesce;
        value.ssh_disconnect = ssh_disconnect;
        value.time_sync_stop = time_sync_stop;
        value.wifi_predrain = wifi_predrain;
        value.event_log_quiesce = event_log_quiesce;
        value.begin_close = begin_close;
        value.drain = drain;
        value.recheck = recheck;
        value.now_us = now_us;
        value.launch = launch;
        return value;
    }

    bool saw(const char *name) const {
        for (const auto &entry : order)
            if (entry == name)
                return true;
        return false;
    }
    std::size_t count(const char *name) const {
        std::size_t total = 0;
        for (const auto &entry : order)
            if (entry == name)
                ++total;
        return total;
    }
    std::size_t index_of(const char *name) const {
        for (std::size_t i = 0; i < order.size(); ++i)
            if (order[i] == name)
                return i;
        return static_cast<std::size_t>(-1);
    }
};

bool wait_terminal(orchestrator &handoff) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (handoff.current_state() == state::running && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return handoff.current_state() != state::running;
}

const char *k_ordered_steps[] = {
    "input_fence",
    "serial_stop",
    "http_phase1_fence",
    "http_phase2_stop",
    "ota_quiesce",
    "image_quiesce",
    "music_quiesce",
    "cat_quiesce",
    "completion_quiesce",
    "survey_export_quiesce",
    "audit_save_drain",
    "audit_quiesce",
    "ssh_disconnect",
    "time_sync_stop",
    "wifi_predrain",
    "event_log_quiesce",
    "begin_close",
    "drain",
    "recheck",
};
constexpr std::size_t k_ordered_count = sizeof(k_ordered_steps) / sizeof(k_ordered_steps[0]);

void test_canonical_order_and_one_sequence() {
    fake port;
    orchestrator handoff;
    CHECK(handoff.request(port.build(), 1'000'000) == request_result::started);
    CHECK(wait_terminal(handoff));
    CHECK(handoff.current_state() == state::ready_to_grant);
    CHECK(port.launch_calls == 1);
    CHECK(port.order.size() == k_ordered_count);
    for (std::size_t index = 0; index < port.order.size(); ++index) {
        CHECK(port.order[index] == k_ordered_steps[index]);
        CHECK(port.count(k_ordered_steps[index]) == 1);
    }
    CHECK(port.index_of("audit_save_drain") < port.index_of("audit_quiesce"));
    CHECK(port.index_of("wifi_predrain") < port.index_of("event_log_quiesce"));
    CHECK(port.index_of("event_log_quiesce") < port.index_of("begin_close"));
    CHECK(port.index_of("begin_close") < port.index_of("drain"));
    CHECK(port.index_of("drain") < port.index_of("recheck"));
    /* The API has no grant/listener/ACTIVE path: the log cannot contain one. */
    for (const char *forbidden : {"grant", "listener", "active", "reopen", "reboot", "start"})
        CHECK(!port.saw(forbidden));
    port.join_worker();

    const auto before = port.order.size();
    CHECK(handoff.request(port.build(), 1'000'000) == request_result::already_active);
    CHECK(port.order.size() == before);
    CHECK(port.launch_calls == 1);
    CHECK(handoff.current_state() == state::ready_to_grant);
}

void test_each_step_failure_is_terminal_and_ordered() {
    for (const char *failing : k_ordered_steps) {
        fake port;
        port.fail_step = failing;
        orchestrator handoff;
        CHECK(handoff.request(port.build(), 1'000'000) == request_result::started);
        CHECK(wait_terminal(handoff));
        CHECK(handoff.current_state() == state::failed_closed);
        const char *failed = handoff.failed_step();
        CHECK(failed != nullptr);
        CHECK(failed != nullptr && std::string(failed) == failing);
        CHECK(port.count(failing) == 1);
        /* No step after the failure was called. */
        const std::size_t failure_index = port.index_of(failing);
        for (std::size_t index = 0; index < k_ordered_count; ++index) {
            if (index > failure_index)
                CHECK(port.count(k_ordered_steps[index]) == 0);
        }
        port.join_worker();
        const auto calls = port.order.size();
        CHECK(handoff.request(port.build(), 1'000'000) == request_result::terminal_failed);
        CHECK(port.order.size() == calls);
    }
}

void test_single_global_deadline_and_no_step_after_it() {
    fake port;
    port.step_cost_us = 10;
    orchestrator handoff;
    /* Budget expires after the first two steps: the third is never called. */
    CHECK(handoff.request(port.build(), 20) == request_result::started);
    CHECK(wait_terminal(handoff));
    CHECK(handoff.current_state() == state::failed_closed);
    CHECK(port.count("input_fence") == 1);
    CHECK(port.count("serial_stop") == 1);
    CHECK(port.count("http_phase1_fence") == 0);
    const char *deadline_failed = handoff.failed_step();
    CHECK(deadline_failed != nullptr && std::string(deadline_failed) == "http_phase1_fence");
    for (std::size_t index = 1; index < port.remaining.size(); ++index)
        CHECK(port.remaining[index] <= port.remaining[index - 1]);
    CHECK(port.remaining.front() <= 20);
    port.join_worker();

    fake zero_port;
    orchestrator zero_handoff;
    CHECK(zero_handoff.request(zero_port.build(), 0) == request_result::invalid_argument);
    CHECK(zero_handoff.current_state() == state::failed_closed);
    CHECK(zero_port.launch_calls == 0);
    CHECK(zero_port.order.empty());

    fake empty;
    ports missing = empty.build();
    missing.ssh_disconnect = nullptr;
    orchestrator missing_handoff;
    CHECK(missing_handoff.request(missing, 1'000'000) == request_result::invalid_argument);
    CHECK(missing_handoff.current_state() == state::failed_closed);
    CHECK(empty.launch_calls == 0);
    CHECK(empty.order.empty());

    /* The launcher itself is a mandatory port: without it nothing may start. */
    fake no_launcher;
    ports without_launch = no_launcher.build();
    without_launch.launch = nullptr;
    orchestrator no_launcher_handoff;
    CHECK(no_launcher_handoff.request(without_launch, 1'000'000) == request_result::invalid_argument);
    CHECK(no_launcher_handoff.current_state() == state::failed_closed);
    CHECK(no_launcher.order.empty());
}

void test_concurrent_request_does_not_duplicate_steps() {
    fake port;
    port.block_step = "serial_stop";
    orchestrator handoff;
    request_result first = request_result::invalid_argument;
    std::thread runner([&] { first = handoff.request(port.build(), 1'000'000); });
    {
        std::unique_lock<std::mutex> lock(port.mutex);
        CHECK(port.cv.wait_for(lock, std::chrono::seconds(5), [&] { return port.blocked_entered; }));
    }
    CHECK(handoff.current_state() == state::running);
    CHECK(handoff.request(port.build(), 1'000'000) == request_result::already_active);
    port.release();
    runner.join();
    CHECK(wait_terminal(handoff));
    CHECK(first == request_result::started);
    CHECK(handoff.current_state() == state::ready_to_grant);
    CHECK(port.count("input_fence") == 1);
    CHECK(port.count("serial_stop") == 1);
    CHECK(port.order.size() == k_ordered_count);
    CHECK(port.launch_calls == 1);
    port.join_worker();
}

void test_begin_close_drain_and_recheck_fail_closed() {
    {
        fake port;
        port.fail_step = "begin_close";
        orchestrator handoff;
        CHECK(handoff.request(port.build(), 1'000'000) == request_result::started);
        CHECK(wait_terminal(handoff));
        CHECK(handoff.current_state() == state::failed_closed);
        const char *begin_failed = handoff.failed_step();
        CHECK(begin_failed != nullptr && std::string(begin_failed) == "begin_close");
        CHECK(!port.saw("drain"));
        CHECK(!port.saw("recheck"));
        port.join_worker();
    }
    {
        fake port;
        port.fail_step = "drain";
        orchestrator handoff;
        CHECK(handoff.request(port.build(), 1'000'000) == request_result::started);
        CHECK(wait_terminal(handoff));
        CHECK(handoff.current_state() == state::failed_closed);
        const char *drain_failed = handoff.failed_step();
        CHECK(drain_failed != nullptr && std::string(drain_failed) == "drain");
        CHECK(!port.saw("recheck"));
        port.join_worker();
    }
    {
        fake port;
        port.fail_step = "recheck";
        orchestrator handoff;
        CHECK(handoff.request(port.build(), 1'000'000) == request_result::started);
        CHECK(wait_terminal(handoff));
        CHECK(handoff.current_state() == state::failed_closed);
        const char *recheck_failed = handoff.failed_step();
        CHECK(recheck_failed != nullptr);
        CHECK(recheck_failed != nullptr && std::string(recheck_failed) == "recheck");
        CHECK(port.saw("drain"));
        port.join_worker();
    }
}

/* TEST-PORTAL-HANDOFF-REQ-01 (NEG-HANDOFF-01): the physical request must return
 * WITHOUT executing owner I/O on the caller's thread ("estado + resultado
 * apenas").  A port that blocks has to run on the injected launcher's worker:
 * a launcher that ran the entry inline would keep `request` blocked here, so
 * `first` would still be unset and the callback would be on the caller thread. */
void test_request_does_not_run_ports_on_the_caller_thread() {
    fake port;
    port.block_step = "serial_stop";
    orchestrator handoff;
    std::atomic<request_result> first{request_result::invalid_argument};
    std::thread runner([&] {
        port.caller_id = std::this_thread::get_id();
        first.store(handoff.request(port.build(), 1'000'000), std::memory_order_release);
    });
    {
        std::unique_lock<std::mutex> lock(port.mutex);
        (void)port.cv.wait_for(lock, std::chrono::seconds(5), [&] { return port.blocked_entered; });
    }
    CHECK(handoff.current_state() == state::running);
    CHECK(port.ran_off_caller.load(std::memory_order_acquire));
    /* The request already returned `started` while the worker is still blocked
     * in serial_stop: the caller never waits for owner I/O and never joins. */
    CHECK(first.load(std::memory_order_acquire) == request_result::started);
    CHECK(port.worker.joinable());
    port.release();
    runner.join();
    CHECK(wait_terminal(handoff));
    port.join_worker();
    CHECK(first.load(std::memory_order_acquire) == request_result::started);
    CHECK(handoff.current_state() == state::ready_to_grant);
    CHECK(port.order.size() == k_ordered_count);
}

/* TEST-PORTAL-HANDOFF-REQ-01 launch: a refused launcher is terminal and no
 * owner is called.  A faulty launcher that refuses and STILL invokes the entry
 * must also produce zero owner calls (the module is already terminal). */
void test_launch_failure_is_terminal_without_owner_io() {
    {
        fake port;
        port.refuse_launch = true;
        orchestrator handoff;
        CHECK(handoff.request(port.build(), 1'000'000) == request_result::launch_failed);
        CHECK(handoff.current_state() == state::failed_closed);
        const char *failed = handoff.failed_step();
        CHECK(failed != nullptr && std::string(failed) == "launch");
        CHECK(port.launch_calls == 1);
        CHECK(port.order.empty());
        CHECK(handoff.request(port.build(), 1'000'000) == request_result::terminal_failed);
        CHECK(port.launch_calls == 1);
        CHECK(port.order.empty());
    }
    {
        fake port;
        port.refuse_launch = true;
        orchestrator handoff;
        CHECK(handoff.request(port.build(), 1'000'000) == request_result::launch_failed);
        CHECK(handoff.current_state() == state::failed_closed);
        /* A faulty launcher may still invoke the captured entry after reporting
         * `failed`; the module is already terminal, so no owner runs. */
        port.invoke_late_entry();
        CHECK(port.order.empty());
        CHECK(handoff.current_state() == state::failed_closed);
    }
    /* A launcher that starts the entry twice still runs one sequence. */
    {
        fake port;
        port.duplicate_entry = true;
        orchestrator handoff;
        CHECK(handoff.request(port.build(), 1'000'000) == request_result::started);
        CHECK(wait_terminal(handoff));
        CHECK(handoff.current_state() == state::ready_to_grant);
        port.join_worker();
        CHECK(port.order.size() == k_ordered_count);
        for (const char *name : k_ordered_steps)
            CHECK(port.count(name) == 1);
    }
}

/* TEST-PORTAL-HANDOFF-REQ-01 lifetime: the module never joins; the lifecycle
 * owner does, outside LVGL, after the terminal state.  The worker handle stays
 * joinable until then, so the sequence cannot be silently detached. */
void test_worker_is_joined_by_the_lifecycle_owner() {
    fake port;
    {
        orchestrator handoff;
        CHECK(handoff.request(port.build(), 1'000'000) == request_result::started);
        CHECK(wait_terminal(handoff));
        CHECK(handoff.current_state() == state::ready_to_grant);
        CHECK(port.worker.joinable());
        port.join_worker();
        CHECK(!port.worker.joinable());
    }
    CHECK(port.order.size() == k_ordered_count);
    CHECK(port.count("recheck") == 1);
}

/* TEST-PORTAL-HANDOFF-DEADLINE-01 (NEG-HANDOFF-11): the global window must be
 * monotonic.  An invalid/regressing clock fails TERMINAL ("clock") before the
 * next step - never clamps and continues to READY_TO_GRANT.  Three regressions
 * are exercised: (a) backwards after serial_stop but before `begin`; (b)
 * backwards relative to the previous sample while still after `begin`; (c) the
 * very first step sample goes back before `begin`. */
void test_clock_regression_fails_closed() {
    {
        fake port;
        port.clock_us = 10'000'000;
        port.rewind_step = "serial_stop";
        port.rewind_us = 9'000'000; /* backwards, before `begin` */
        orchestrator handoff;
        const std::uint64_t budget = 200'000;
        CHECK(handoff.request(port.build(), budget) == request_result::started);
        CHECK(wait_terminal(handoff));
        CHECK(handoff.current_state() == state::failed_closed);
        const char *failed = handoff.failed_step();
        CHECK(failed != nullptr && std::string(failed) == "clock");
        CHECK(port.count("input_fence") == 1);
        CHECK(port.count("serial_stop") == 1);
        CHECK(port.count("http_phase1_fence") == 0);
        CHECK(port.index_of("serial_stop") == 1);
        for (std::uint64_t left : port.remaining)
            CHECK(left <= budget);
        port.join_worker();
    }
    {
        fake port;
        port.clock_us = 10'000'000;
        port.step_cost_us = 150'000;
        port.rewind_step = "serial_stop";
        port.rewind_us = 10'050'000; /* backwards vs previous sample, still after `begin` */
        orchestrator handoff;
        CHECK(handoff.request(port.build(), 200'000) == request_result::started);
        CHECK(wait_terminal(handoff));
        CHECK(handoff.current_state() == state::failed_closed);
        const char *failed = handoff.failed_step();
        CHECK(failed != nullptr && std::string(failed) == "clock");
        CHECK(port.count("http_phase1_fence") == 0);
        for (std::size_t index = 1; index < port.remaining.size(); ++index)
            CHECK(port.remaining[index] <= port.remaining[index - 1]);
        port.join_worker();
    }
    {
        fake port; /* clock 1000; the first step sample regresses to 1 */
        port.regress_on_call = 2;
        port.regress_value = 1;
        orchestrator handoff;
        CHECK(handoff.request(port.build(), 1'000'000) == request_result::started);
        CHECK(wait_terminal(handoff));
        CHECK(handoff.current_state() == state::failed_closed);
        const char *failed = handoff.failed_step();
        CHECK(failed != nullptr && std::string(failed) == "clock");
        CHECK(port.order.empty());
    }
}

/* TEST-PORTAL-HANDOFF-DEADLINE-01 overflow: `begin + budget` must not wrap into
 * a window that grants extra time.  Rejection is terminal, without touching any
 * port and without saturating into later success (header documents
 * `invalid_argument`). */
void test_deadline_overflow_fails_closed_without_owner_io() {
    fake port; /* clock starts at 1000 */
    orchestrator handoff;
    CHECK(handoff.request(port.build(), std::numeric_limits<std::uint64_t>::max()) == request_result::invalid_argument);
    CHECK(handoff.current_state() == state::failed_closed);
    CHECK(port.launch_calls == 0);
    CHECK(port.order.empty());
}

/* TEST-PORTAL-HANDOFF-DEADLINE-01 (NEG-HANDOFF-11): the clock must be sampled
 * before EVERY port, including the three steps after the owners.  A regression
 * detected right before begin_close/drain/recheck must fail terminal without
 * calling that port - in particular after begin_close the gate may already be
 * closing, so the sequence must never continue to drain/recheck/READY. */
void test_clock_regression_is_checked_before_begin_close_drain_and_recheck() {
    {
        fake port;
        port.clock_us = 10'000'000;
        port.rewind_step = "event_log_quiesce"; /* last owner before begin_close */
        port.rewind_us = 9'000'000;
        orchestrator handoff;
        CHECK(handoff.request(port.build(), 200'000) == request_result::started);
        CHECK(wait_terminal(handoff));
        CHECK(handoff.current_state() == state::failed_closed);
        const char *failed = handoff.failed_step();
        CHECK(failed != nullptr && std::string(failed) == "clock");
        CHECK(port.count("begin_close") == 0);
        CHECK(port.count("drain") == 0);
        CHECK(port.count("recheck") == 0);
        port.join_worker();
    }
    {
        fake port;
        port.clock_us = 10'000'000;
        port.rewind_step = "begin_close"; /* gate may already be CLOSING/CLOSED */
        port.rewind_us = 9'500'000;
        orchestrator handoff;
        CHECK(handoff.request(port.build(), 200'000) == request_result::started);
        CHECK(wait_terminal(handoff));
        CHECK(handoff.current_state() == state::failed_closed);
        const char *failed = handoff.failed_step();
        CHECK(failed != nullptr && std::string(failed) == "clock");
        CHECK(port.count("begin_close") == 1);
        CHECK(port.count("drain") == 0);
        CHECK(port.count("recheck") == 0);
        port.join_worker();
    }
    {
        fake port;
        port.clock_us = 10'000'000;
        port.rewind_step = "drain";
        port.rewind_us = 9'500'000;
        orchestrator handoff;
        CHECK(handoff.request(port.build(), 200'000) == request_result::started);
        CHECK(wait_terminal(handoff));
        CHECK(handoff.current_state() == state::failed_closed);
        const char *failed = handoff.failed_step();
        CHECK(failed != nullptr && std::string(failed) == "clock");
        CHECK(port.count("drain") == 1);
        CHECK(port.count("recheck") == 0);
        port.join_worker();
    }
}

/* TEST-PORTAL-HANDOFF-OWNERS-01 (NEG-HANDOFF-05, inventario #19): the survey
 * export worker (`wifi_survey_io` -> persist_document -> acquire_global(WRITE))
 * is a real SD writer with no quiesce today.  It needs its own fence/join step
 * after completion_quiesce and before audit_save_drain/begin_close, otherwise a
 * queued export can acquire after CLOSED and arm persistence_failed. */
void test_survey_export_step_present_and_ordered() {
    fake port;
    orchestrator handoff;
    CHECK(handoff.request(port.build(), 1'000'000) == request_result::started);
    CHECK(wait_terminal(handoff));
    const bool present = port.saw("survey_export_quiesce");
    CHECK(present);
    if (present) {
        CHECK(port.count("survey_export_quiesce") == 1);
        CHECK(port.index_of("completion_quiesce") < port.index_of("survey_export_quiesce"));
        CHECK(port.index_of("survey_export_quiesce") < port.index_of("audit_save_drain"));
        CHECK(port.index_of("survey_export_quiesce") < port.index_of("begin_close"));
    }
    port.join_worker();
}

/* TEST-PORTAL-HANDOFF-REQ-01/-12: eight concurrent callers, exactly one
 * sequence, one call per step (single-call CAS, no duplicate owner I/O). */
void test_eight_concurrent_requests_start_exactly_one_sequence() {
    fake port;
    port.block_step = "serial_stop";
    orchestrator handoff;
    std::vector<request_result> results(8, request_result::invalid_argument);
    std::vector<std::thread> threads;
    for (std::size_t index = 0; index < results.size(); ++index)
        threads.emplace_back([&, index] { results[index] = handoff.request(port.build(), 1'000'000); });
    {
        std::unique_lock<std::mutex> lock(port.mutex);
        (void)port.cv.wait_for(lock, std::chrono::seconds(5), [&] { return port.blocked_entered; });
    }
    port.release();
    for (auto &thread : threads)
        thread.join();
    CHECK(wait_terminal(handoff));
    std::size_t started = 0;
    for (auto value : results)
        if (value == request_result::started)
            ++started;
    CHECK(started == 1);
    CHECK(handoff.current_state() == state::ready_to_grant);
    CHECK(port.launch_calls == 1);
    for (const char *name : k_ordered_steps)
        CHECK(port.count(name) == 1);
    port.join_worker();
}

} // namespace

/* TEST-PORTAL-HANDOFF-REUSE-01: a second portal after a clean close only needs
 * an explicit reset() once the previous worker is joined; reset() during a
 * running sequence is refused, and a reset sequence repeats the full order. */
void test_reset_rearms_exactly_one_more_sequence() {
    fake port;
    orchestrator handoff;
    CHECK(handoff.request(port.build(), 1'000'000) == request_result::started);
    CHECK(!handoff.reset()); /* never while the sequence is running */
    CHECK(wait_terminal(handoff));
    CHECK(handoff.current_state() == state::ready_to_grant);
    CHECK(port.worker.joinable());
    port.join_worker();
    /* The owner joined the worker: this is the only point a reset may succeed. */
    CHECK(handoff.reset());
    CHECK(handoff.current_state() == state::idle);
    CHECK(handoff.failed_step() == nullptr);
    CHECK(handoff.request(port.build(), 1'000'000) == request_result::started);
    CHECK(wait_terminal(handoff));
    CHECK(handoff.current_state() == state::ready_to_grant);
    port.join_worker();
    CHECK(port.count("input_fence") == 2);
    CHECK(port.count("recheck") == 2);
}

/* A terminal failure is also re-armable, but a duplicate request without a
 * reset stays refused (already_active/terminal_failed). */
void test_reset_after_failure_allows_one_retry() {
    fake port;
    port.fail_step = "music_quiesce";
    orchestrator handoff;
    CHECK(handoff.request(port.build(), 1'000'000) == request_result::started);
    CHECK(wait_terminal(handoff));
    CHECK(handoff.current_state() == state::failed_closed);
    CHECK(std::string(handoff.failed_step()) == "music_quiesce");
    port.join_worker();
    CHECK(handoff.request(port.build(), 1'000'000) == request_result::terminal_failed);
    CHECK(handoff.reset());
    port.fail_step.clear();
    CHECK(handoff.request(port.build(), 1'000'000) == request_result::started);
    CHECK(wait_terminal(handoff));
    CHECK(handoff.current_state() == state::ready_to_grant);
    port.join_worker();
}

/* TEST-PORTAL-CLOSE-01..08: only a fully confirmed close may complete. Every
 * failure mode keeps the portal pending, so the app service and the SD stay
 * with the portal and the next Fechar retries the same steps. */
void test_close_policy_requires_every_confirmation() {
    using cyberdeck_portal::close_policy::evaluate;
    using cyberdeck_portal::close_policy::outcome;
    CHECK(evaluate(true, true, true, true) == outcome::complete);
    CHECK(evaluate(false, true, true, true) == outcome::retry_listener);
    CHECK(evaluate(false, true, false, true) == outcome::retry_listener);
    CHECK(evaluate(false, false, true, true) == outcome::retry_listener);
    CHECK(evaluate(false, false, false, false) == outcome::retry_listener);
    CHECK(evaluate(true, false, true, true) == outcome::retry_gate);
    CHECK(evaluate(true, false, false, true) == outcome::retry_gate);
    CHECK(evaluate(true, true, false, true) == outcome::retry_restore);
    CHECK(evaluate(true, true, false, false) == outcome::retry_restore);
    CHECK(evaluate(true, true, true, false) == outcome::retry_surface);
    CHECK(!cyberdeck_portal::close_policy::complete(outcome::retry_surface));
    /* Each pending outcome explains itself and none shares a message. */
    const char *messages[] = {
        cyberdeck_portal::close_policy::retry_message(outcome::retry_listener),
        cyberdeck_portal::close_policy::retry_message(outcome::retry_gate),
        cyberdeck_portal::close_policy::retry_message(outcome::retry_restore),
        cyberdeck_portal::close_policy::retry_message(outcome::retry_surface),
    };
    for (const char *message : messages) {
        CHECK(std::string(message).find("Fechar") != std::string::npos);
        CHECK(std::string(message).size() > 20);
    }
    for (std::size_t left = 0; left < 4; ++left)
        for (std::size_t right = left + 1; right < 4; ++right)
            CHECK(messages[left] != messages[right]);
    CHECK(std::string(cyberdeck_portal::close_policy::retry_message(outcome::complete)).empty());
}

/* TEST-PORTAL-CLOSE-RETRY-01: a pending close is retried by the owner until it
 * completes. Failure repetition must never consume the retry path: the same
 * decision keeps arming until a fully confirmed close arrives. */
void test_pending_close_retries_until_confirmed() {
    using cyberdeck_portal::close_policy::evaluate;
    using cyberdeck_portal::close_policy::outcome;
    using cyberdeck_portal::close_policy::should_retry_now;
    // Surface keeps refusing the display lock: five pending attempts in a row.
    for (int attempt = 0; attempt < 5; ++attempt) {
        const auto pending = evaluate(true, true, true, false);
        CHECK(pending == outcome::retry_surface);
        CHECK(should_retry_now(pending, 1000, 1000));
        CHECK(!should_retry_now(pending, 999, 1000));
    }
    // The lock finally answers: the same decision now completes and stops.
    const auto done = evaluate(true, true, true, true);
    CHECK(done == outcome::complete);
    CHECK(!should_retry_now(done, 1000, 1000));
    CHECK(!should_retry_now(done, 100000, 1000));
    // A zero period can never spin.
    CHECK(!should_retry_now(outcome::retry_gate, 10, 0));
}

/* TEST-PORTAL-CLOSE-STATE-01: the published state is what arms or stops the
 * worker retry. A close that finally confirms must publish complete, so the
 * same boot can open (and later close) another portal without a stale retry. */
void test_published_close_state_clears_after_success() {
    using cyberdeck_portal::close_policy::evaluate;
    using cyberdeck_portal::close_policy::outcome;
    using cyberdeck_portal::close_policy::should_retry_now;

    outcome published = outcome::complete;
    // 1. First attempt: the surface refuses; the published state keeps it armed.
    published = evaluate(true, true, true, false);
    CHECK(published == outcome::retry_surface);
    CHECK(should_retry_now(published, 1000, 1000));
    // 2. Retry confirms: the published state must now be complete and stop.
    published = evaluate(true, true, true, true);
    CHECK(published == outcome::complete);
    CHECK(!should_retry_now(published, 1000, 1000));
    CHECK(!should_retry_now(published, 60000, 1000));
    // 3. A new portal opens clean; nothing pending survives the new session.
    published = outcome::complete;
    CHECK(!should_retry_now(published, 5000, 1000));
}

int main() {
    test_canonical_order_and_one_sequence();
    test_each_step_failure_is_terminal_and_ordered();
    test_single_global_deadline_and_no_step_after_it();
    test_concurrent_request_does_not_duplicate_steps();
    test_begin_close_drain_and_recheck_fail_closed();
    test_request_does_not_run_ports_on_the_caller_thread();
    test_launch_failure_is_terminal_without_owner_io();
    test_worker_is_joined_by_the_lifecycle_owner();
    test_clock_regression_fails_closed();
    test_clock_regression_is_checked_before_begin_close_drain_and_recheck();
    test_deadline_overflow_fails_closed_without_owner_io();
    test_survey_export_step_present_and_ordered();
    test_eight_concurrent_requests_start_exactly_one_sequence();
    test_reset_rearms_exactly_one_more_sequence();
    test_reset_after_failure_allows_one_retry();
    test_close_policy_requires_every_confirmation();
    test_pending_close_retries_until_confirmed();
    test_published_close_state_clears_after_success();
    if (failures)
        return 1;
    std::puts("PASS: cyberdeck_portal_handoff");
    return 0;
}
