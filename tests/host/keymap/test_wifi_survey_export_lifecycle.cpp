#include "apps/wifi/cyberdeck_wifi_survey_export_lifecycle.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using cyberdeck_wifi_survey_export::admission;
using cyberdeck_wifi_survey_export::lifecycle;
using cyberdeck_wifi_survey_export::lifecycle_ops;
using cyberdeck_wifi_survey_export::quiesce_result;
using cyberdeck_wifi_survey_export::token_terminal;

int failures = 0;
#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

/* Deterministic lifecycle_ops with barriers and an ordered log. */
struct fake {
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::string> log;

    std::uint32_t next_token = 1;
    int enqueues = 0;
    int commits = 0;
    int cancels = 0;
    int wakes = 0;
    int waits = 0;
    bool enqueue_ok = true;
    bool commit_ok = true;
    bool wait_ok = true;
    std::uint64_t now = 1'000;
    /* When set, every `now_ms` call after the first returns this value. */
    bool regress_after_first = false;
    std::uint64_t now_second = 0;
    int now_calls = 0;
    std::uint64_t last_remaining = 0;

    bool block_enqueue = false;
    bool enqueue_entered = false;
    bool release_enqueue = false;

    bool block_wait = false;
    bool wait_entered = false;
    bool release_wait = false;

    void record(const char *name) {
        std::lock_guard<std::mutex> lock(mutex);
        log.emplace_back(name);
    }
    int count(const char *name) const {
        std::lock_guard<std::mutex> lock(mutex);
        int total = 0;
        for (const auto &item : log)
            if (item == name)
                ++total;
        return total;
    }
    std::size_t index_of(const char *name) const {
        std::lock_guard<std::mutex> lock(mutex);
        for (std::size_t i = 0; i < log.size(); ++i)
            if (log[i] == name)
                return i;
        return static_cast<std::size_t>(-1);
    }
    void release_all() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            release_enqueue = true;
            release_wait = true;
        }
        cv.notify_all();
    }

    static fake *self(void *context) {
        return static_cast<fake *>(context);
    }

    static bool enqueue(void *context, std::uint32_t token) {
        auto *value = self(context);
        std::unique_lock<std::mutex> lock(value->mutex);
        ++value->enqueues;
        value->log.emplace_back("enqueue");
        value->next_token = token;
        if (value->block_enqueue) {
            value->enqueue_entered = true;
            value->cv.notify_all();
            value->cv.wait_for(lock, std::chrono::seconds(5), [value] { return value->release_enqueue; });
        }
        return value->enqueue_ok;
    }
    static bool commit_gate(void *context, std::uint32_t token) {
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        ++value->commits;
        value->log.emplace_back(token == value->next_token ? "commit" : "commit_other");
        return value->commit_ok;
    }
    static bool cancel_gate(void *context, std::uint32_t token) {
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        ++value->cancels;
        value->log.emplace_back(token == value->next_token ? "cancel" : "cancel_other");
        return true;
    }
    static void wake_worker(void *context) {
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        ++value->wakes;
        value->log.emplace_back("wake");
    }
    static bool wait_worker_exit(void *context, std::uint64_t remaining_ms) {
        auto *value = self(context);
        std::unique_lock<std::mutex> lock(value->mutex);
        ++value->waits;
        value->last_remaining = remaining_ms;
        value->log.emplace_back("wait");
        if (value->block_wait) {
            value->wait_entered = true;
            value->cv.notify_all();
            value->cv.wait_for(lock, std::chrono::seconds(5), [value] { return value->release_wait; });
        }
        return value->wait_ok;
    }
    static std::uint64_t now_ms(void *context) {
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        ++value->now_calls;
        if (value->regress_after_first)
            return value->now_calls == 1 ? value->now : value->now_second;
        return value->now;
    }

    lifecycle_ops ops() {
        lifecycle_ops value{};
        value.context = this;
        value.enqueue = enqueue;
        value.commit_gate = commit_gate;
        value.cancel_gate = cancel_gate;
        value.wake_worker = wake_worker;
        value.wait_worker_exit = wait_worker_exit;
        value.now_ms = now_ms;
        return value;
    }
};

/* TEST-PORTAL-OWNER-SURVEY-01 (NEG-SURVEY-QUIESCE-01/11): a single
 * synchronization domain covers fence + admission + enqueue and fence +
 * commit + gate.  After the fence nothing is admitted and the commit never
 * releases the gate. */
void test_fence_and_admission_share_one_domain() {
    {
        fake port;
        port.block_enqueue = true;
        lifecycle life(port.ops());
        std::atomic<admission> admitted{admission::unavailable};
        std::thread admitter([&] { admitted.store(life.admit(7)); });
        {
            std::unique_lock<std::mutex> lock(port.mutex);
            CHECK(port.cv.wait_for(lock, std::chrono::seconds(5), [&] { return port.enqueue_entered; }));
        }
        /* A concurrent quiesce must wait for the admission domain instead of
         * closing the fence in the middle of the enqueue. */
        std::atomic<bool> quiesced{false};
        std::thread closer([&] {
            life.quiesce(500);
            quiesced.store(true);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(!quiesced.load());
        CHECK(port.count("wake") == 0);
        {
            std::lock_guard<std::mutex> lock(port.mutex);
            port.release_enqueue = true;
        }
        port.cv.notify_all();
        admitter.join();
        closer.join();
        CHECK(admitted.load() == admission::accepted);
        CHECK(port.enqueues == 1);
        /* The fence is closed now: the same admit is denied with no enqueue. */
        CHECK(life.admit(8) == admission::denied);
        CHECK(port.enqueues == 1);
        CHECK(!life.admission_open());
    }
    {
        fake port;
        lifecycle life(port.ops());
        CHECK(life.admit(3) == admission::accepted);
        /* The fence closes with the job still gated: it is cancelled, not
         * persisted, and the token is terminal instead of stuck in active_. */
        CHECK(life.quiesce(100) == quiesce_result::completed);
        CHECK(port.count("cancel") == 1);
        CHECK(port.count("commit") == 0);
        /* A commit racing after the fence never gives the gate. */
        CHECK(!life.commit(3));
        CHECK(port.count("commit") == 0);
        CHECK(port.count("commit_other") == 0);
        CHECK(life.terminal(3) == token_terminal::cancelled);
        CHECK(!life.busy());
    }
}

/* TEST-PORTAL-OWNER-SURVEY-02 (NEG-SURVEY-QUIESCE-02/06): a gated job is
 * resolved without persisting, both wait points are woken and the exit wait is
 * bounded by the remaining budget. */
void test_gated_job_is_cancelled_and_both_wait_points_woken() {
    fake port;
    port.now = 10'000;
    lifecycle life(port.ops());
    CHECK(life.admit(11) == admission::accepted);
    CHECK(life.gated_token() == 11);
    CHECK(life.busy());

    CHECK(life.quiesce(250) == quiesce_result::completed);
    CHECK(port.count("cancel") == 1);
    CHECK(port.count("wake") == 1);
    CHECK(port.count("wait") == 1);
    CHECK(port.last_remaining <= 250); /* bounded by the remaining budget */
    CHECK(life.gated_token() == 0);
    CHECK(!life.busy());
    CHECK(life.terminal(11) == token_terminal::cancelled);
    /* The cancelled gate is never committed. */
    CHECK(port.count("commit") == 0);
}

/* TEST-PORTAL-OWNER-SURVEY-03 (NEG-SURVEY-QUIESCE-03/04/07): the I/O ACK is
 * recorded by the lifecycle itself (no UI pump), a durable success is never
 * downgraded and a cancelled token is never overwritten. */
void test_io_ack_is_independent_of_the_ui_and_never_downgraded() {
    fake port;
    lifecycle life(port.ops());
    CHECK(life.admit(21) == admission::accepted);
    CHECK(life.commit(21));
    CHECK(port.count("commit") == 1);
    CHECK(life.terminal(21) == token_terminal::none);

    life.persisted(21, true);
    CHECK(life.terminal(21) == token_terminal::published);
    CHECK(!life.busy());
    /* A later failure signal (e.g. full UI result queue) cannot downgrade it. */
    life.persisted(21, false);
    CHECK(life.terminal(21) == token_terminal::published);

    {
        /* The gate cannot be released: nothing persists and the token becomes
         * terminal instead of a false success. */
        fake refused;
        refused.commit_ok = false;
        lifecycle blocked(refused.ops());
        CHECK(blocked.admit(23) == admission::accepted);
        CHECK(!blocked.commit(23));
        CHECK(blocked.terminal(23) == token_terminal::cancelled);
        CHECK(refused.count("cancel") == 1);
        CHECK(!blocked.busy());
    }

    fake gated;
    lifecycle cancelled(gated.ops());
    CHECK(cancelled.admit(22) == admission::accepted);
    CHECK(cancelled.quiesce(100) == quiesce_result::completed);
    CHECK(cancelled.terminal(22) == token_terminal::cancelled);
    cancelled.persisted(22, true); /* late persist signal: ignored */
    CHECK(cancelled.terminal(22) == token_terminal::cancelled);
}

/* TEST-PORTAL-OWNER-SURVEY-04 (NEG-SURVEY-QUIESCE-05/08/09/10): zero budget
 * denies without touching resources, timeout is sticky and releases nothing,
 * double quiesce is serialized/idempotent, a later quiesce drains the tardy
 * exit and the fence stays closed (reinit cannot reopen admission). */
void test_deadline_sticky_idempotent_and_reinit_fence() {
    {
        fake port;
        lifecycle life(port.ops());
        CHECK(life.quiesce(0) == quiesce_result::timeout);
        CHECK(port.count("wake") == 0);
        CHECK(port.count("wait") == 0);
        CHECK(life.admission_open());
    }
    {
        fake port;
        port.wait_ok = false;
        lifecycle life(port.ops());
        CHECK(life.admit(31) == admission::accepted);
        life.commit(31);
        CHECK(life.quiesce(50) == quiesce_result::timeout);
        CHECK(life.timed_out());
        CHECK(!life.quiesced());
        CHECK(!life.admission_open());
        /* Nothing released: the in-flight token is not terminal yet. */
        CHECK(life.terminal(31) == token_terminal::none);
        CHECK(port.count("wait") == 1);
        /* Sticky: a later call drains the tardy exit. */
        port.wait_ok = true;
        CHECK(life.quiesce(80) == quiesce_result::completed);
        CHECK(life.quiesced());
        CHECK(!life.timed_out());
        CHECK(port.count("wait") == 2);
        /* Idempotent: no new wait and no double release. */
        CHECK(life.quiesce(90) == quiesce_result::completed);
        CHECK(port.count("wait") == 2);
        /* Reinit cannot reopen admission. */
        CHECK(life.admit(32) == admission::denied);
        CHECK(port.enqueues == 1);
    }
    {
        fake port;
        port.block_wait = true;
        lifecycle life(port.ops());
        CHECK(life.admit(41) == admission::accepted);
        std::atomic<quiesce_result> first{quiesce_result::busy};
        std::thread runner([&] { first.store(life.quiesce(400)); });
        {
            std::unique_lock<std::mutex> lock(port.mutex);
            CHECK(port.cv.wait_for(lock, std::chrono::seconds(5), [&] { return port.wait_entered; }));
        }
        /* Concurrent call returns busy; it never starts a second stop/join. */
        CHECK(life.quiesce(400) == quiesce_result::busy);
        {
            std::lock_guard<std::mutex> lock(port.mutex);
            port.release_wait = true;
        }
        port.cv.notify_all();
        runner.join();
        CHECK(first.load() == quiesce_result::completed);
        CHECK(port.count("wait") == 1);
        CHECK(life.quiesced());
    }
    {
        /* Regressive clock: the wait budget is denied instead of widened. */
        fake port;
        port.now = 5'000;
        port.regress_after_first = true;
        port.now_second = 4'000;
        lifecycle life(port.ops());
        CHECK(life.admit(51) == admission::accepted);
        CHECK(life.quiesce(100) == quiesce_result::timeout);
        CHECK(port.count("wait") == 0);
        CHECK(life.timed_out());
    }
}

} // namespace

int main() {
    test_fence_and_admission_share_one_domain();
    test_gated_job_is_cancelled_and_both_wait_points_woken();
    test_io_ack_is_independent_of_the_ui_and_never_downgraded();
    test_deadline_sticky_idempotent_and_reinit_fence();
    if (failures)
        return 1;
    std::puts("PASS: cyberdeck_wifi_survey_export_lifecycle");
    return 0;
}
