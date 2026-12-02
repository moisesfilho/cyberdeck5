/* RED contract tests for the public Wi-Fi persistence worker seam.
 *
 * These tests deliberately do not inspect wifi_mgr.cpp's local
 * producer_pending/persist_pending variables.  A real storage sink and a
 * deterministic retry scheduler are explicit test doubles for the public
 * interfaces required by the coordinator.
 */
#include "apps/wifi/cyberdeck_wifi_persistence_coordinator.h"
#include "platform/storage/cyberdeck_sd_io_coordinator.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

using namespace cyberdeck_wifi_test;
using namespace std::chrono_literals;

namespace {
int failures = 0;
int checks = 0;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (0)

class scripted_storage final : public storage_sink {
  public:
    bool next_result = true;
    int calls = 0;
    ip_snapshot last{};

    bool persist(const ip_snapshot &item) override {
        ++calls;
        last = item;
        return next_result;
    }
};

class recording_scheduler final : public retry_scheduler {
  public:
    bool armed = false;
    int arm_calls = 0;
    int cancel_calls = 0;

    void arm() override {
        armed = true;
        ++arm_calls;
    }
    void cancel() override {
        armed = false;
        ++cancel_calls;
    }
};

class barrier_storage final : public storage_sink {
  public:
    bool persist(const ip_snapshot &) override {
        std::unique_lock<std::mutex> lock(mutex);
        entered = true;
        condition.notify_all();
        condition.wait(lock, [&] { return released; });
        ++calls;
        return true;
    }

    void wait_until_entered() {
        std::unique_lock<std::mutex> lock(mutex);
        condition.wait(lock, [&] { return entered; });
    }

    void release() {
        std::lock_guard<std::mutex> lock(mutex);
        released = true;
        condition.notify_all();
    }

    std::mutex mutex;
    std::condition_variable condition;
    bool entered = false;
    bool released = false;
    int calls = 0;
};

void test_producer_and_persist_slots_are_publicly_coordinated() {
    event_dispatch producer;
    persistence_queue persistence;
    scripted_storage storage;
    recording_scheduler scheduler;
    persistence_coordinator coordinator(producer, persistence, storage, scheduler);

    CHECK(producer.initialize());
    CHECK(persistence.initialize());
    CHECK(producer.on_got_ip({0x0a000001}, {7, "home", "secret"}));
    CHECK(coordinator.producer_pending());
    CHECK(!coordinator.persist_pending());

    CHECK(coordinator.pump_producer());
    CHECK(!coordinator.producer_pending());
    CHECK(coordinator.persist_pending());
    CHECK(persistence.pending() == 1);

    CHECK(coordinator.pump_persistence());
    CHECK(!coordinator.producer_pending());
    CHECK(!coordinator.persist_pending());
    CHECK(storage.calls == 1);
    CHECK(storage.last.token == 7);
    CHECK(persistence.pending() == 0);
}

void test_coordinator_exposes_producer_admission() {
    event_dispatch producer;
    persistence_queue persistence;
    scripted_storage storage;
    recording_scheduler scheduler;
    persistence_coordinator coordinator(producer, persistence, storage, scheduler);

    CHECK(coordinator.admit_got_ip({1}, {7, "home", "secret"}) == admission_result::unavailable);
    CHECK(coordinator.initialize());
    CHECK(coordinator.admit_got_ip({1}, {7, "home", "secret"}) == admission_result::accepted);
    CHECK(coordinator.admit_got_ip({1}, {7, "home", "secret"}) == admission_result::duplicate);
    CHECK(coordinator.producer_pending());
    CHECK(coordinator.pump_producer());
    CHECK(!coordinator.producer_pending());
    CHECK(coordinator.persist_pending());
    CHECK(storage.calls == 0);
    CHECK(coordinator.pump_persistence());
    CHECK(storage.calls == 1);
}

void test_rollback_clears_producer_and_persist_pending_without_storage_call() {
    event_dispatch producer;
    persistence_queue persistence;
    scripted_storage storage;
    recording_scheduler scheduler;
    persistence_coordinator coordinator(producer, persistence, storage, scheduler);
    CHECK(producer.initialize());
    CHECK(persistence.initialize());

    CHECK(producer.on_got_ip({1}, {10, "rollback", "secret"}));
    CHECK(coordinator.producer_pending());
    coordinator.rollback();

    CHECK(!coordinator.producer_pending());
    CHECK(!coordinator.persist_pending());
    CHECK(!coordinator.retry_pending());
    CHECK(!scheduler.armed);
    CHECK(persistence.pending() == 0);
    CHECK(storage.calls == 0);
    CHECK(!coordinator.pump_producer());
    CHECK(!coordinator.pump_persistence());
}

void test_disconnect_clears_in_flight_and_invalidates_old_token() {
    event_dispatch producer;
    persistence_queue persistence;
    scripted_storage storage;
    recording_scheduler scheduler;
    persistence_coordinator coordinator(producer, persistence, storage, scheduler);
    CHECK(producer.initialize());
    CHECK(persistence.initialize());

    CHECK(producer.on_got_ip({2}, {20, "disconnect", "secret"}));
    CHECK(coordinator.pump_producer());
    CHECK(coordinator.pump_persistence());
    CHECK(!coordinator.persist_pending());

    coordinator.disconnect(20);
    CHECK(!coordinator.producer_pending());
    CHECK(!coordinator.persist_pending());
    CHECK(!coordinator.retry_pending());
    CHECK(persistence.pending() == 0);
    producer.on_connected(21, "reconnected");
    CHECK(!producer.on_got_ip({3}, {20, "disconnect", "late-old"}));
    CHECK(producer.on_got_ip({4}, {21, "reconnected", "new-secret"}));
    CHECK(!coordinator.pump_persistence());
    CHECK(storage.calls == 1);
}

void test_storage_failure_retries_once_after_backoff_and_acknowledges_on_success() {
    event_dispatch producer;
    persistence_queue persistence;
    scripted_storage storage;
    recording_scheduler scheduler;
    persistence_coordinator coordinator(producer, persistence, storage, scheduler);
    CHECK(producer.initialize());
    CHECK(persistence.initialize());

    CHECK(producer.on_got_ip({4}, {30, "retry", "secret"}));
    CHECK(coordinator.pump_producer());
    storage.next_result = false;
    CHECK(!coordinator.pump_persistence());
    CHECK(coordinator.persist_pending());
    CHECK(coordinator.retry_pending());
    CHECK(scheduler.armed);
    CHECK(scheduler.arm_calls == 1);
    CHECK(persistence.pending() == 1);

    storage.next_result = true;
    coordinator.on_retry_timer();
    CHECK(!coordinator.retry_pending());
    CHECK(coordinator.persist_pending());
    CHECK(coordinator.pump_persistence());
    CHECK(storage.calls == 2);
    CHECK(persistence.pending() == 0);
    CHECK(!coordinator.persist_pending());
}

void test_teardown_during_backoff_cancels_retry_and_never_reappears() {
    event_dispatch producer;
    persistence_queue persistence;
    scripted_storage storage;
    recording_scheduler scheduler;
    persistence_coordinator coordinator(producer, persistence, storage, scheduler);
    CHECK(producer.initialize());
    CHECK(persistence.initialize());
    CHECK(producer.on_got_ip({5}, {40, "teardown", "secret"}));
    CHECK(coordinator.pump_producer());

    storage.next_result = false;
    CHECK(!coordinator.pump_persistence());
    CHECK(coordinator.retry_pending());
    const int calls_before_teardown = storage.calls;

    coordinator.teardown();
    CHECK(!coordinator.producer_pending());
    CHECK(!coordinator.persist_pending());
    CHECK(!coordinator.retry_pending());
    CHECK(!scheduler.armed);
    CHECK(scheduler.cancel_calls == 1);
    CHECK(persistence.pending() == 0);

    /* Simulate a stale timer callback after teardown. */
    coordinator.on_retry_timer();
    CHECK(!coordinator.retry_pending());
    CHECK(!coordinator.persist_pending());
    CHECK(!coordinator.pump_persistence());
    CHECK(storage.calls == calls_before_teardown);
}

void test_portal_handoff_decision_matrix() {
    /* Clean is only possible with association+IP stable and every queue/retry
     * acknowledged (NEG-OWNER-WIFI-01/03). */
    CHECK(evaluate_portal_handoff(true, true, false, false, false, false, false, false) == portal_handoff::clean);
    /* Association/IP absence or any epoch bump is a network change. */
    CHECK(evaluate_portal_handoff(false, true, false, false, false, false, false, false) ==
          portal_handoff::network_changed);
    CHECK(evaluate_portal_handoff(true, false, false, false, false, false, false, false) ==
          portal_handoff::network_changed);
    CHECK(evaluate_portal_handoff(true, true, true, false, false, false, false, false) ==
          portal_handoff::network_changed);
    /* Each outstanding slot/queue/armed retry keeps the handoff draining. */
    CHECK(evaluate_portal_handoff(false, false, false, true, false, false, false, false) ==
          portal_handoff::network_changed);
    CHECK(evaluate_portal_handoff(true, true, false, true, false, false, false, false) == portal_handoff::draining);
    CHECK(evaluate_portal_handoff(true, true, false, false, true, false, false, false) == portal_handoff::draining);
    CHECK(evaluate_portal_handoff(true, true, false, false, false, true, false, false) == portal_handoff::draining);
    CHECK(evaluate_portal_handoff(true, true, false, false, false, false, true, false) == portal_handoff::draining);
    CHECK(evaluate_portal_handoff(true, true, false, false, false, false, false, true) == portal_handoff::draining);
}

/* The decision must not depend on any hidden state: repeating a sample is
 * deterministic, and the network-change signal dominates pending work. */
void test_portal_handoff_decision_is_deterministic_and_network_first() {
    for (int repeat = 0; repeat < 3; ++repeat) {
        CHECK(evaluate_portal_handoff(true, true, false, false, false, false, false, false) == portal_handoff::clean);
        CHECK(evaluate_portal_handoff(true, true, true, true, true, true, true, true) ==
              portal_handoff::network_changed);
    }
}

/* B1/FENCE intent preserved after removing the temporary admission class: the
 * global SD gate denies every wifi_storage caller alike once CLOSING/CLOSED,
 * while a writer admitted before the fence is counted and must close before the
 * drain completes.  There is no sink exception. */
void test_global_gate_denies_sink_and_external_writers() {
    cyberdeck_sd_io::coordinator gate;
    auto writer = gate.acquire(cyberdeck_sd_io::access::write);
    CHECK(writer);
    const auto owner = gate.begin_close();
    CHECK(owner != 0);
    std::atomic<bool> drain_done{false};
    std::atomic<int> drain_state{99};
    std::thread drainer([&] {
        const auto result = gate.drain(owner, std::chrono::steady_clock::now() + 1s);
        drain_state.store(static_cast<int>(result));
        drain_done.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    /* During CLOSING no new wifi_storage lease is admitted (sink or external). */
    CHECK(!gate.acquire(cyberdeck_sd_io::access::read));
    CHECK(!gate.acquire(cyberdeck_sd_io::access::write));
    CHECK(!drain_done.load());
    writer.release();
    drainer.join();
    CHECK(drain_done.load());
    CHECK(drain_state.load() == static_cast<int>(cyberdeck_sd_io::drain_result::drained));
    CHECK(gate.state() == cyberdeck_sd_io::gate_state::closed);
    /* CLOSED denies both callers: the later close is the orchestrator's, not an
     * exception for the persistence sink. */
    CHECK(!gate.acquire(cyberdeck_sd_io::access::read));
    CHECK(!gate.acquire(cyberdeck_sd_io::access::write));
}

void test_shared_predrain_waits_for_real_worker_ack_before_freezing_pumps() {
    event_dispatch producer;
    persistence_queue persistence;
    barrier_storage storage;
    recording_scheduler scheduler;
    persistence_coordinator coordinator(producer, persistence, storage, scheduler);
    portal_predrain predrain;
    CHECK(coordinator.initialize());
    CHECK(coordinator.on_got_ip({0x0a000001}, {91, "stable", "secret"}));
    CHECK(predrain.begin(7));
    CHECK(predrain.fenced());
    CHECK(!predrain.begin(8));
    CHECK(predrain.fenced_epoch() == 7);

    std::mutex event_mutex;
    std::mutex attempt_mutex;
    std::condition_variable attempt_condition;
    bool predrain_attempted = false;
    bool worker_done = false;
    std::thread worker([&] {
        std::lock_guard<std::mutex> lock(event_mutex);
        CHECK(coordinator.pump_producer());
        CHECK(coordinator.persist_pending());
        CHECK(coordinator.pump_persistence());
        worker_done = true;
    });

    storage.wait_until_entered();
    portal_handoff result = portal_handoff::draining;
    std::thread predrain_caller([&] {
        {
            std::lock_guard<std::mutex> lock(attempt_mutex);
            predrain_attempted = true;
            attempt_condition.notify_all();
        }
        std::lock_guard<std::mutex> lock(event_mutex);
        result = predrain.observe({true, true, 7, coordinator.producer_pending(), coordinator.persist_pending(),
                                   coordinator.retry_pending(), persistence.pending() != 0 || producer.pending() != 0,
                                   scheduler.armed});
    });
    {
        std::unique_lock<std::mutex> lock(attempt_mutex);
        attempt_condition.wait(lock, [&] { return predrain_attempted; });
    }
    CHECK(!event_mutex.try_lock());
    storage.release();
    worker.join();
    predrain_caller.join();

    CHECK(worker_done);
    CHECK(result == portal_handoff::clean);
    CHECK(storage.calls == 1);
    CHECK(persistence.pending() == 0);
    CHECK(!coordinator.producer_pending());
    CHECK(!coordinator.persist_pending());
    CHECK(!coordinator.retry_pending());
    CHECK(!predrain.pumps_allowed());
}

void test_shared_predrain_retains_pending_retry_and_does_not_freeze_on_failure() {
    event_dispatch producer;
    persistence_queue persistence;
    scripted_storage storage;
    recording_scheduler scheduler;
    persistence_coordinator coordinator(producer, persistence, storage, scheduler);
    portal_predrain predrain;
    CHECK(coordinator.initialize());
    CHECK(coordinator.on_got_ip({0x0a000002}, {92, "retry", "secret"}));
    CHECK(predrain.begin(13));
    CHECK(coordinator.pump_producer());
    storage.next_result = false;
    CHECK(!coordinator.pump_persistence());
    CHECK(coordinator.retry_pending());
    CHECK(persistence.pending() != 0);

    CHECK(predrain.observe({true, true, 13, coordinator.producer_pending(), coordinator.persist_pending(),
                            coordinator.retry_pending(), persistence.pending() != 0 || producer.pending() != 0,
                            scheduler.armed}) == portal_handoff::draining);
    CHECK(predrain.pumps_allowed());
    CHECK(coordinator.retry_pending());
    CHECK(persistence.pending() != 0);
    CHECK(storage.calls == 1);
}

void test_shared_predrain_epoch_loss_is_sticky_and_deadline_wraps() {
    portal_predrain predrain;
    CHECK(predrain.begin(21));
    CHECK(predrain.observe({true, true, 21}) == portal_handoff::clean);
    CHECK(!predrain.pumps_allowed());
    predrain.note_network_change();
    CHECK(predrain.network_changed());
    CHECK(predrain.observe({true, true, 21}) == portal_handoff::network_changed);
    CHECK(!predrain.pumps_allowed());
    CHECK(!portal_predrain_deadline_expired(10U, 11U, 2U));
    CHECK(portal_predrain_deadline_expired(10U, 12U, 2U));
    CHECK(!portal_predrain_deadline_expired(UINT32_MAX - 1U, 0U, 3U));
    CHECK(portal_predrain_deadline_expired(UINT32_MAX - 1U, 1U, 3U));
}

void test_portal_predrain_resumes_only_after_sd_reopens() {
    portal_predrain predrain;
    cyberdeck_sd_io::coordinator gate;
    CHECK(predrain.begin(21));
    CHECK(predrain.observe({true, true, 21}) == portal_handoff::clean);
    const auto owner = gate.begin_close();
    CHECK(owner != 0);
    CHECK(gate.drain(owner, std::chrono::steady_clock::now() + 100ms) ==
          cyberdeck_sd_io::drain_result::drained);
    cyberdeck_sd_io::portal_grant grant;
    CHECK(gate.issue_portal_grant(owner, 1, true, grant) ==
          cyberdeck_sd_io::portal_grant_status::ok);
    CHECK(!predrain.resume_after_portal(gate.state() == cyberdeck_sd_io::gate_state::open));
    CHECK(predrain.fenced() && !predrain.pumps_allowed());
    CHECK(grant.revoke_and_drain(std::chrono::steady_clock::now() + 100ms) ==
          cyberdeck_sd_io::drain_result::drained);
    CHECK(gate.reopen_after_portal(owner));
    CHECK(predrain.resume_after_portal(gate.state() == cyberdeck_sd_io::gate_state::open));
    CHECK(!predrain.fenced() && predrain.pumps_allowed());
    CHECK(!predrain.resume_after_portal(true));
    CHECK(predrain.begin(22));
    CHECK(predrain.fenced_epoch() == 22 && !predrain.network_changed());
}

/* Writer that tries to enter exactly while the gate is closing is denied and
 * never holds a lease after the drain (the empty-queue→close window is sealed
 * by the producer fence in wifi_mgr; here the gate itself is exercised). */
void test_writer_racing_the_close_is_denied() {
    cyberdeck_sd_io::coordinator gate;
    const auto owner = gate.begin_close();
    CHECK(owner != 0);
    std::atomic<bool> admitted{false};
    std::thread racer([&] {
        auto lease = gate.acquire(cyberdeck_sd_io::access::write);
        admitted.store(static_cast<bool>(lease));
        lease.release();
    });
    racer.join();
    CHECK(!admitted.load());
    CHECK(gate.drain(owner, std::chrono::steady_clock::now() + 100ms) == cyberdeck_sd_io::drain_result::drained);
    CHECK(gate.active_leases() == 0);
    CHECK(!gate.acquire(cyberdeck_sd_io::access::write));
}

} // namespace

int main() {
    test_producer_and_persist_slots_are_publicly_coordinated();
    test_coordinator_exposes_producer_admission();
    test_rollback_clears_producer_and_persist_pending_without_storage_call();
    test_disconnect_clears_in_flight_and_invalidates_old_token();
    test_storage_failure_retries_once_after_backoff_and_acknowledges_on_success();
    test_teardown_during_backoff_cancels_retry_and_never_reappears();
    test_portal_handoff_decision_matrix();
    test_global_gate_denies_sink_and_external_writers();
    test_writer_racing_the_close_is_denied();
    test_portal_handoff_decision_is_deterministic_and_network_first();
    test_shared_predrain_waits_for_real_worker_ack_before_freezing_pumps();
    test_shared_predrain_retains_pending_retry_and_does_not_freeze_on_failure();
    test_shared_predrain_epoch_loss_is_sticky_and_deadline_wraps();
    test_portal_predrain_resumes_only_after_sd_reopens();
    std::printf("wifi persistence coordination: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
