#include "apps/portal/cyberdeck_portal_handoff.h"
#include "apps/portal/cyberdeck_portal_launch_adapter.h"
#include "apps/portal/cyberdeck_portal_launch_rtos.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using cyberdeck_portal::handoff::join_result;
using cyberdeck_portal::handoff::launch_result;
using cyberdeck_portal::handoff::orchestrator;
using cyberdeck_portal::handoff::ports;
using cyberdeck_portal::handoff::request_result;
using cyberdeck_portal::handoff::rtos_ops;
using cyberdeck_portal::handoff::state;
using cyberdeck_portal::handoff::step_result;
using cyberdeck_portal::handoff::task_launcher;
using cyberdeck_portal::handoff::worker_entry;

int failures = 0;
#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

/* Biggest owner worker stack today (cat/music) plus the required margin: the
 * adapter must never fall back to the pthread default (3072 B). */
constexpr std::uint32_t k_owner_worker_stack_floor = 6144;
constexpr std::uint32_t k_required_stack_margin = 1024;
/* Smallest owner worker priority today (serial_brg = 3). */
constexpr unsigned k_owner_worker_priority_ceiling = 3;

/* Deterministic FreeRTOS fake behind the seam.  A binary semaphore is a single
 * token, `task_create` spawns a host thread (or defers it), and every call is
 * counted so the adapter's resource discipline is observable. */
struct fake_rtos {
    mutable std::mutex mutex;
    std::condition_variable cv;

    int sem_creates = 0;
    int sem_deletes = 0;
    int gives = 0;
    int self_deletes = 0;
    int exits_reported = 0;
    int takes = 0;
    int creates = 0;
    std::vector<std::string> events;
    std::uint32_t stack_bytes = 0;
    unsigned priority = 0;
    bool create_result = true;
    bool sem_available = false;
    std::uint64_t clock_us = 10'000;
    std::uint64_t last_take_timeout = 0;
    bool deferred = false;
    bool duplicate_thunk = false;
    worker_entry pending_entry = nullptr;
    void *pending_arg = nullptr;
    std::thread worker;

    ~fake_rtos() {
        join_thread();
    }

    void join_thread() {
        if (worker.joinable())
            worker.join();
    }

    std::uint64_t clock_now() const {
        std::lock_guard<std::mutex> lock(mutex);
        return clock_us;
    }
    void set_clock(std::uint64_t value) {
        std::lock_guard<std::mutex> lock(mutex);
        clock_us = value;
    }
    std::vector<std::string> event_log() const {
        std::lock_guard<std::mutex> lock(mutex);
        return events;
    }
    int count(int fake_rtos::*field) const {
        std::lock_guard<std::mutex> lock(mutex);
        return this->*field;
    }
    bool wait_gives(int total) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds(5), [this, total] { return gives >= total; });
    }
    void start_deferred() {
        worker_entry entry = nullptr;
        void *arg = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            entry = pending_entry;
            arg = pending_arg;
            deferred = false;
        }
        if (entry != nullptr)
            worker = std::thread([entry, arg] { entry(arg); });
    }

    static fake_rtos *self(void *context) {
        return static_cast<fake_rtos *>(context);
    }

    static void *sem_create_binary(void *context) {
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        ++value->sem_creates;
        return value; /* opaque non-null handle */
    }
    static bool sem_take(void *context, void * /*sem*/, std::uint64_t timeout_us) {
        auto *value = self(context);
        std::unique_lock<std::mutex> lock(value->mutex);
        ++value->takes;
        value->last_take_timeout = timeout_us;
        if (value->sem_available) {
            value->sem_available = false;
            return true;
        }
        if (value->cv.wait_for(lock, std::chrono::microseconds(timeout_us), [value] { return value->sem_available; })) {
            value->sem_available = false;
            return true;
        }
        return false;
    }
    static void sem_give(void *context, void * /*sem*/) {
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        ++value->gives;
        value->events.emplace_back("give");
        value->sem_available = true; /* binary: a second give does not count */
        value->cv.notify_all();
    }
    static void sem_delete(void *context, void * /*sem*/) {
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        ++value->sem_deletes;
        value->sem_available = false;
    }
    static bool task_create(void *context, worker_entry thunk, void *arg, std::uint32_t stack, unsigned prio,
                            void **handle) {
        auto *value = self(context);
        bool defer = false;
        {
            std::lock_guard<std::mutex> lock(value->mutex);
            ++value->creates;
            value->stack_bytes = stack;
            value->priority = prio;
            value->events.emplace_back("create");
            if (!value->create_result)
                return false;
            if (handle != nullptr)
                *handle = value;
            value->pending_entry = thunk;
            value->pending_arg = arg;
            defer = value->deferred;
        }
        if (defer)
            return true;
        value->worker = std::thread([value, thunk, arg] {
            thunk(arg);
            if (value->duplicate_thunk)
                thunk(arg);
        });
        return true;
    }
    static void self_delete(void *context) {
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        ++value->self_deletes;
        value->events.emplace_back("self_delete");
    }
    static void report_worker_exit(void *context) {
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        ++value->exits_reported;
        value->events.emplace_back("exit");
    }
    static std::uint64_t now_us(void *context) {
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        value->events.emplace_back("now");
        return value->clock_us;
    }

    rtos_ops ops() {
        rtos_ops value{};
        value.context = this;
        value.sem_create_binary = sem_create_binary;
        value.sem_take = sem_take;
        value.sem_give = sem_give;
        value.sem_delete = sem_delete;
        value.task_create = task_create;
        value.self_delete = self_delete;
        value.report_worker_exit = report_worker_exit;
        value.now_us = now_us;
        return value;
    }
};

struct entry_state {
    std::atomic<int> calls{0};
    std::atomic<bool> off_caller{false};
    std::thread::id caller{};
    std::mutex mutex;
    std::condition_variable cv;
    bool block = false;
    bool entered = false;
    bool release = false;
    void *seen_arg = nullptr;
};

void counting_entry(void *arg) {
    auto *state = static_cast<entry_state *>(arg);
    state->calls.fetch_add(1, std::memory_order_acq_rel);
    state->seen_arg = state;
    if (state->caller != std::thread::id{} && std::this_thread::get_id() != state->caller)
        state->off_caller.store(true);
    std::unique_lock<std::mutex> lock(state->mutex);
    if (state->block) {
        state->entered = true;
        state->cv.notify_all();
        state->cv.wait_for(lock, std::chrono::seconds(5), [state] { return state->release; });
    }
}

bool wait_entry_entered(entry_state &state) {
    std::unique_lock<std::mutex> lock(state.mutex);
    return state.cv.wait_for(lock, std::chrono::seconds(5), [&state] { return state.entered; });
}

void release_entry(entry_state &state) {
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.release = true;
    }
    state.cv.notify_all();
}

/* TEST-PORTAL-LAUNCH-ESP-CREATE-01 (NEG-LAUNCH-ESP-01/02): explicit stack and
 * priority, and an observable `xTaskCreate` failure with no orphan resource. */
void test_create_failure_is_observable_and_clean() {
    fake_rtos rtos;
    rtos.create_result = false;
    task_launcher launcher(rtos.ops());
    entry_state entry;

    CHECK(launcher.launch(counting_entry, &entry) == launch_result::failed);
    CHECK(rtos.creates == 1);
    CHECK(rtos.stack_bytes == task_launcher::k_stack_bytes);
    CHECK(rtos.priority == task_launcher::k_priority);
    CHECK(task_launcher::k_stack_bytes >= k_owner_worker_stack_floor + k_required_stack_margin);
    CHECK(task_launcher::k_priority >= 1U);
    CHECK(task_launcher::k_priority <= k_owner_worker_priority_ceiling);
    CHECK(rtos.sem_creates == 1);
    CHECK(rtos.sem_deletes == 1); /* no orphan semaphore */
    CHECK(rtos.gives == 0);
    CHECK(rtos.self_deletes == 0);
    CHECK(rtos.exits_reported == 0);
    CHECK(entry.calls.load() == 0);
    CHECK(launcher.task_handle() == nullptr);
    CHECK(!launcher.holds_request());
    CHECK(!launcher.joined());
    CHECK(launcher.join(rtos.clock_now() + 5'000) == join_result::not_started);

    /* Repeated launch never creates a second task. */
    CHECK(launcher.launch(counting_entry, &entry) == launch_result::failed);
    CHECK(rtos.creates == 1);

    /* An incomplete seam is refused before any RTOS object exists. */
    task_launcher incomplete;
    CHECK(incomplete.launch(counting_entry, &entry) == launch_result::failed);
    CHECK(rtos.sem_creates == 1);
}

/* TEST-PORTAL-LAUNCH-ESP-ASYNC-01 (NEG-LAUNCH-ESP-03/10): `launch` returns
 * while the worker is still inside `entry`, the entry runs off the caller
 * thread exactly once, and a repeated launch creates no second task. */
void test_launch_is_async_and_runs_the_entry_once() {
    fake_rtos rtos;
    task_launcher launcher(rtos.ops());
    entry_state entry;
    entry.caller = std::this_thread::get_id();
    entry.block = true;

    CHECK(launcher.launch(counting_entry, &entry) == launch_result::scheduled);
    CHECK(wait_entry_entered(entry));
    CHECK(entry.calls.load() == 1);
    CHECK(entry.off_caller.load());
    CHECK(entry.seen_arg == &entry);
    CHECK(rtos.creates == 1);
    CHECK(rtos.exits_reported == 0); /* still inside the entry */

    /* Duplicate request path: no second task, no second entry. */
    CHECK(launcher.launch(counting_entry, &entry) == launch_result::failed);
    CHECK(rtos.creates == 1);
    CHECK(entry.calls.load() == 1);

    release_entry(entry);
    CHECK(launcher.join(rtos.clock_now() + 60'000) == join_result::joined);
    CHECK(entry.calls.load() == 1);
    CHECK(rtos.gives == 1);
    CHECK(rtos.exits_reported == 1);
    CHECK(rtos.self_deletes == 1);
    CHECK(rtos.sem_deletes == 1);
}

/* TEST-PORTAL-LAUNCH-ESP-ENTRY-01 (NEG-LAUNCH-ESP-04): an early `done` is
 * consumable; a duplicated thunk keeps one entry and one binary token; a tardy
 * worker after quarantine still gives `done` and self-deletes. */
void test_early_duplicate_and_tardy_entry() {
    {
        fake_rtos rtos;
        task_launcher launcher(rtos.ops());
        entry_state entry;
        CHECK(launcher.launch(counting_entry, &entry) == launch_result::scheduled);
        CHECK(rtos.wait_gives(1)); /* done may be given before launch returns */
        CHECK(launcher.join(rtos.clock_now() + 50'000) == join_result::joined);
        CHECK(entry.calls.load() == 1);
        CHECK(rtos.gives == 1);
    }
    {
        fake_rtos rtos;
        rtos.duplicate_thunk = true;
        task_launcher launcher(rtos.ops());
        entry_state entry;
        CHECK(launcher.launch(counting_entry, &entry) == launch_result::scheduled);
        CHECK(rtos.wait_gives(2));
        CHECK(entry.calls.load() == 1); /* single-use gate */
        CHECK(rtos.count(&fake_rtos::self_deletes) == 2);
        CHECK(launcher.join(rtos.clock_now() + 50'000) == join_result::joined);
        CHECK(rtos.sem_deletes == 1);
    }
}

/* TEST-PORTAL-LAUNCH-ESP-LIFETIME-01 (NEG-LAUNCH-ESP-05/09): nothing is
 * released before `done`; a terminal entry is not a joined worker. */
void test_resources_are_retained_until_done() {
    fake_rtos rtos;
    task_launcher launcher(rtos.ops());
    entry_state entry;
    CHECK(launcher.launch(counting_entry, &entry) == launch_result::scheduled);
    CHECK(rtos.wait_gives(1));

    /* The worker already ran and gave `done`, but nothing was released. */
    CHECK(launcher.holds_request());
    CHECK(launcher.task_handle() != nullptr);
    CHECK(rtos.sem_deletes == 0);
    CHECK(!launcher.joined());
    CHECK(!launcher.quarantined());

    CHECK(launcher.join(rtos.clock_now() + 50'000) == join_result::joined);
    CHECK(!launcher.holds_request());
    CHECK(launcher.task_handle() == nullptr);
    CHECK(rtos.sem_deletes == 1);
    CHECK(launcher.joined());
}

/* TEST-PORTAL-LAUNCH-ESP-JOIN-01/-NOSTART-01/-DEADLINE-01 (NEG-LAUNCH-ESP-06/
 * 07/08): the join waits on the ABSOLUTE handoff deadline, times out by
 * quarantining (never deleting the task, never freeing), is idempotent and
 * serialized, and a later join consumes a tardy `done`. */
void test_join_is_bounded_idempotent_and_quarantines() {
    fake_rtos rtos;
    rtos.deferred = true;
    rtos.clock_us = 10'000;
    task_launcher launcher(rtos.ops());
    entry_state entry;

    CHECK(launcher.launch(counting_entry, &entry) == launch_result::scheduled);
    CHECK(rtos.creates == 1);

    const std::uint64_t deadline = rtos.clock_now() + 4'000;
    CHECK(launcher.join(deadline) == join_result::timeout);
    CHECK(rtos.takes == 1);
    CHECK(rtos.last_take_timeout == 4'000); /* exactly the remaining budget */
    CHECK(launcher.quarantined());
    CHECK(launcher.holds_request());
    CHECK(launcher.task_handle() != nullptr);
    CHECK(rtos.sem_deletes == 0);
    CHECK(rtos.self_deletes == 0); /* before the worker ever starts */
    CHECK(entry.calls.load() == 0);

    /* An already elapsed deadline returns immediately, without a new take. */
    CHECK(launcher.join(rtos.clock_now()) == join_result::timeout);
    CHECK(rtos.takes == 1);

    /* The task finally starts after the timeout: the owner cancelled it, so no
     * owner code runs, but the worker still gives `done` and self-deletes. */
    CHECK(launcher.cancel_start());
    rtos.start_deferred();
    CHECK(rtos.wait_gives(1));
    CHECK(entry.calls.load() == 0);
    CHECK(rtos.self_deletes == 1);

    /* The tardy `done` is consumable and releases exactly once. */
    CHECK(launcher.join(rtos.clock_now() + 50'000) == join_result::joined);
    CHECK(rtos.sem_deletes == 1);
    CHECK(launcher.task_handle() == nullptr);
    CHECK(!launcher.holds_request());
    CHECK(launcher.join(rtos.clock_now() + 60'000) == join_result::joined);
    CHECK(rtos.sem_deletes == 1);
    CHECK(rtos.takes == 2);
    rtos.join_thread();

    /* Concurrent joins are serialized: one consumes, the other is idempotent. */
    fake_rtos shared;
    shared.deferred = true;
    task_launcher shared_launcher(shared.ops());
    entry_state shared_entry;
    CHECK(shared_launcher.launch(counting_entry, &shared_entry) == launch_result::scheduled);
    shared.start_deferred();
    CHECK(shared.wait_gives(1));
    std::atomic<int> joined{0};
    std::thread first([&] {
        if (shared_launcher.join(shared.clock_now() + 50'000) == join_result::joined)
            ++joined;
    });
    std::thread second([&] {
        if (shared_launcher.join(shared.clock_now() + 50'000) == join_result::joined)
            ++joined;
    });
    first.join();
    second.join();
    CHECK(joined.load() == 2);
    CHECK(shared.sem_deletes == 1);
    CHECK(shared.takes == 1);
    CHECK(shared_entry.calls.load() == 1);
    shared.join_thread();
}

/* TEST-PORTAL-LAUNCH-ESP-DEADLINE-01 clock: a regressive `now_us` fails
 * terminally and releases nothing. */
void test_clock_regression_fails_terminal_on_join() {
    fake_rtos rtos;
    rtos.deferred = true;
    rtos.clock_us = 10'000;
    task_launcher launcher(rtos.ops());
    entry_state entry;

    CHECK(launcher.launch(counting_entry, &entry) == launch_result::scheduled);
    CHECK(launcher.join(rtos.clock_now()) == join_result::timeout); /* first sample */
    rtos.set_clock(9'000);
    CHECK(launcher.join(50'000) == join_result::clock_invalid);
    CHECK(rtos.sem_deletes == 0);
    CHECK(launcher.holds_request());
    CHECK(rtos.takes == 0); /* never waited with an invalid window */

    /* The owner latches FAILED_CLOSED outside; the quarantine is still owned by
     * the launcher and can be drained once the worker gives `done`. */
    CHECK(launcher.cancel_start());
    rtos.start_deferred();
    CHECK(rtos.wait_gives(1));
    rtos.set_clock(11'000);
    CHECK(launcher.join(60'000) == join_result::joined);
    CHECK(rtos.sem_deletes == 1);
    CHECK(!launcher.holds_request());
    rtos.join_thread();
}

/* TEST-PORTAL-LAUNCH-ESP-DEADLINE-01 clock: a regression between `launch` and
 * the FIRST join is still an invalid window (NEG-LAUNCH-ESP-08).  Without a
 * baseline taken at launch the join can wait longer than the handoff budget and
 * the regression goes unnoticed. */
void test_clock_regression_between_launch_and_first_join_is_terminal() {
    fake_rtos rtos;
    rtos.deferred = true;
    rtos.clock_us = 10'000;
    task_launcher launcher(rtos.ops());
    entry_state entry;

    CHECK(launcher.launch(counting_entry, &entry) == launch_result::scheduled);
    const std::uint64_t deadline = rtos.clock_now() + 4'000; /* absolute */
    rtos.set_clock(9'000);                                   /* regressed before any join */
    CHECK(launcher.join(deadline) == join_result::clock_invalid);
    CHECK(launcher.quarantined()); /* sticky quarantine, no resource released */
    CHECK(rtos.takes == 0);        /* never waited with a widened window */
    CHECK(rtos.sem_deletes == 0);  /* nothing released */
    CHECK(launcher.holds_request());
    rtos.start_deferred();
    CHECK(rtos.wait_gives(1));
    /* Drain the quarantine so the retained request context is not leaked. */
    rtos.set_clock(11'000);
    CHECK(launcher.join(rtos.clock_now() + 50'000) == join_result::joined);
    CHECK(rtos.sem_deletes == 1);
    rtos.join_thread();
}

/* TEST-PORTAL-LAUNCH-ESP-LIFETIME-01 (NEG-LAUNCH-ESP-09): the worker reports the
 * exit, gives `done`, and only then self-deletes - that order is what makes the
 * owner's free-on-done safe. */
void test_worker_exit_give_and_self_delete_order() {
    fake_rtos rtos;
    task_launcher launcher(rtos.ops());
    entry_state entry;
    CHECK(launcher.launch(counting_entry, &entry) == launch_result::scheduled);
    CHECK(rtos.wait_gives(1));
    CHECK(launcher.join(rtos.clock_now() + 50'000) == join_result::joined);
    rtos.join_thread();

    const std::vector<std::string> events = rtos.event_log();
    std::size_t exit_at = events.size();
    std::size_t give_at = events.size();
    std::size_t delete_at = events.size();
    for (std::size_t index = 0; index < events.size(); ++index) {
        if (events[index] == "exit")
            exit_at = index;
        else if (events[index] == "give")
            give_at = index;
        else if (events[index] == "self_delete")
            delete_at = index;
    }
    CHECK(exit_at < give_at);
    CHECK(give_at < delete_at);
}

/* TEST-PORTAL-LAUNCH-ESP-DEADLINE-01 (NEG-LAUNCH-ESP-08): the monotonic baseline
 * is sampled BEFORE the worker exists, so a regression during the window that
 * starts at `launch` cannot be hidden by sampling after task creation. */
void test_launch_baseline_is_sampled_before_task_creation() {
    fake_rtos rtos;
    rtos.clock_us = 10'000;
    task_launcher launcher(rtos.ops());
    entry_state entry;
    CHECK(launcher.launch(counting_entry, &entry) == launch_result::scheduled);
    CHECK(rtos.wait_gives(1));

    const std::vector<std::string> events = rtos.event_log();
    std::size_t first_now = events.size();
    std::size_t create_at = events.size();
    for (std::size_t index = 0; index < events.size(); ++index) {
        if (events[index] == "now" && first_now == events.size())
            first_now = index;
        else if (events[index] == "create" && create_at == events.size())
            create_at = index;
    }
    CHECK(first_now < create_at);
    CHECK(launcher.join(rtos.clock_now() + 50'000) == join_result::joined);
    rtos.join_thread();
}

/* TEST-PORTAL-LAUNCH-ESP-ENTRY-01 (NEG-LAUNCH-ESP-04): once the entry is already
 * running, `cancel_start` cannot disarm it and the join still succeeds. */
void test_cancel_start_after_entry_is_running_returns_false() {
    fake_rtos rtos;
    task_launcher launcher(rtos.ops());
    entry_state entry;
    entry.caller = std::this_thread::get_id();
    entry.block = true;
    CHECK(launcher.launch(counting_entry, &entry) == launch_result::scheduled);
    CHECK(wait_entry_entered(entry));
    CHECK(!launcher.cancel_start());
    release_entry(entry);
    CHECK(launcher.join(rtos.clock_now() + 50'000) == join_result::joined);
    CHECK(entry.calls.load() == 1);
    CHECK(rtos.sem_deletes == 1);
}

/* TEST-PORTAL-LAUNCH-ESP-ASYNC-01 (NEG-LAUNCH-ESP-03/10): after a timeout (or a
 * completed join) a repeated launch must never create a second task. */
void test_repeated_launch_after_timeout_creates_no_second_task() {
    fake_rtos rtos;
    rtos.deferred = true;
    rtos.clock_us = 10'000;
    task_launcher launcher(rtos.ops());
    entry_state entry;
    CHECK(launcher.launch(counting_entry, &entry) == launch_result::scheduled);
    CHECK(launcher.join(rtos.clock_now()) == join_result::timeout);
    CHECK(launcher.launch(counting_entry, &entry) == launch_result::failed);
    CHECK(rtos.creates == 1);
    CHECK(rtos.sem_creates == 1);
    rtos.start_deferred();
    CHECK(rtos.wait_gives(1));
    CHECK(launcher.join(rtos.clock_now() + 50'000) == join_result::joined);
    rtos.join_thread();
}

/* TEST-PORTAL-LAUNCH-ESP-NOGRANT-01 (NEG-LAUNCH-ESP-11): the adapter only runs
 * the entry it was given.  Wired as `ports.launch`, the handoff completes the
 * canonical sequence once and the adapter joins afterwards. */
struct module_context {
    fake_rtos *rtos = nullptr;
    task_launcher *launcher = nullptr;
    int calls = 0;

    static module_context *self(void *context) {
        return static_cast<module_context *>(context);
    }
    static step_result step(void *context, std::uint64_t /*remaining*/) {
        ++self(context)->calls;
        return step_result::ok;
    }
    static std::uint64_t begin_close(void *context) {
        ++self(context)->calls;
        return 7;
    }
    static step_result drain(void *context, std::uint64_t /*owner*/, std::uint64_t /*remaining*/) {
        ++self(context)->calls;
        return step_result::ok;
    }
    static std::uint64_t now_us(void *context) {
        return self(context)->rtos->clock_now();
    }
    static launch_result launch(void *context, worker_entry entry, void *arg) {
        return self(context)->launcher->launch(entry, arg);
    }
};

bool wait_module_terminal(orchestrator &handoff) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (handoff.current_state() == state::running && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return handoff.current_state() != state::running;
}

void test_adapter_serves_ports_launch_without_touching_owners() {
    fake_rtos rtos;
    rtos.clock_us = 10'000;
    task_launcher launcher(rtos.ops());
    module_context context{&rtos, &launcher, 0};
    orchestrator handoff;

    int wired_steps = 0;
    const auto wire = [&wired_steps](step_result (*step)(void *, std::uint64_t)) {
        ++wired_steps;
        return step;
    };

    ports value{};
    value.context = &context;
    value.input_fence = wire(module_context::step);
    value.serial_stop = wire(module_context::step);
    value.http_phase1_fence = wire(module_context::step);
    value.http_phase2_stop = wire(module_context::step);
    value.ota_quiesce = wire(module_context::step);
    value.image_quiesce = wire(module_context::step);
    value.music_quiesce = wire(module_context::step);
    value.cat_quiesce = wire(module_context::step);
    value.completion_quiesce = wire(module_context::step);
    value.survey_export_quiesce = wire(module_context::step);
    value.audit_save_drain = wire(module_context::step);
    value.audit_quiesce = wire(module_context::step);
    value.ssh_disconnect = wire(module_context::step);
    value.time_sync_stop = wire(module_context::step);
    value.wifi_predrain = wire(module_context::step);
    value.event_log_quiesce = wire(module_context::step);
    value.begin_close = module_context::begin_close;
    value.drain = module_context::drain;
    value.recheck = wire(module_context::step);
    value.now_us = module_context::now_us;
    value.launch = module_context::launch;

    CHECK(handoff.request(value, 1'000'000) == request_result::started);
    CHECK(wait_module_terminal(handoff));
    CHECK(handoff.current_state() == state::ready_to_grant);
    /* Each wired step (including recheck) once, plus begin_close and drain. */
    CHECK(context.calls == wired_steps + 2);
    CHECK(rtos.creates == 1);
    CHECK(rtos.stack_bytes == task_launcher::k_stack_bytes);
    CHECK(rtos.priority == task_launcher::k_priority);
    CHECK(launcher.join(rtos.clock_now() + 100'000) == join_result::joined);
    CHECK(rtos.sem_deletes == 1);
    CHECK(rtos.self_deletes == 1);
}

} // namespace

int main() {
    test_create_failure_is_observable_and_clean();
    test_launch_is_async_and_runs_the_entry_once();
    test_early_duplicate_and_tardy_entry();
    test_resources_are_retained_until_done();
    test_join_is_bounded_idempotent_and_quarantines();
    test_clock_regression_fails_terminal_on_join();
    test_clock_regression_between_launch_and_first_join_is_terminal();
    test_launch_baseline_is_sampled_before_task_creation();
    test_worker_exit_give_and_self_delete_order();
    test_cancel_start_after_entry_is_running_returns_false();
    test_repeated_launch_after_timeout_creates_no_second_task();
    test_adapter_serves_ports_launch_without_touching_owners();
    if (failures)
        return 1;
    std::puts("PASS: cyberdeck_portal_launch_adapter");
    return 0;
}
