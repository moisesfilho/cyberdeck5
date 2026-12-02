#include "apps/wifi/cyberdeck_wifi_state_listener_registry.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

using cyberdeck_wifi_state_listeners::add_result;
using cyberdeck_wifi_state_listeners::dispatch_result;
using cyberdeck_wifi_state_listeners::hooks;
using cyberdeck_wifi_state_listeners::quiesce_result;
using cyberdeck_wifi_state_listeners::registry;
using cyberdeck_wifi_state_listeners::remove_result;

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
    } while (false)

struct fake_lock {
    std::timed_mutex mutex;

    static fake_lock *self(void *context) {
        return static_cast<fake_lock *>(context);
    }
    static bool lock(void *context, std::uint32_t timeout_ms) {
        auto *state = self(context);
        if (timeout_ms == UINT32_MAX) {
            state->mutex.lock();
            return true;
        }
        return state->mutex.try_lock_for(std::chrono::milliseconds(timeout_ms));
    }
    static void unlock(void *context) {
        self(context)->mutex.unlock();
    }
    static void *current_task(void *) {
        static thread_local char token;
        return &token;
    }
    /* Relogio monotonic do quiesce (host: steady_clock real). */
    static std::uint64_t now_us(void *) {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }
};

hooks make_hooks(fake_lock &state) {
    return hooks{&state, fake_lock::lock, fake_lock::unlock, fake_lock::current_task, fake_lock::now_us};
}

/* Scripted monotonic clock + real fake lock for deadline edge cases:
 * wrap/backwards clock, exact expiry, zero timeout (no lock), late final lock
 * acquisition, and large timeout without 32-bit overflow. */
struct scripted_env {
    fake_lock lock_state;
    std::atomic<std::uint64_t> start_value{0};
    std::atomic<std::uint64_t> after_start{0};
    std::atomic<std::uint64_t> jump_to{0};
    std::atomic<int> now_calls{0};
    std::atomic<int> lock_calls{0};
    std::atomic<std::uint32_t> last_lock_timeout{0};

    static scripted_env *self(void *context) {
        return static_cast<scripted_env *>(context);
    }
    static std::uint64_t now_us(void *context) {
        auto *state = self(context);
        const int call = state->now_calls.fetch_add(1);
        return call == 0 ? state->start_value.load() : state->after_start.load();
    }
    static bool lock(void *context, std::uint32_t timeout_ms) {
        auto *state = self(context);
        state->lock_calls.fetch_add(1);
        state->last_lock_timeout.store(timeout_ms);
        const auto jump = state->jump_to.load();
        if (jump != 0)
            state->after_start.store(jump); /* clock advances during acquisition */
        return fake_lock::lock(&state->lock_state, timeout_ms);
    }
    static void unlock(void *context) {
        fake_lock::unlock(&self(context)->lock_state);
    }
    static void *task(void *context) {
        return fake_lock::current_task(context);
    }
    hooks ops() {
        return hooks{this, lock, unlock, task, now_us};
    }
};

/* Fake with an explicit `held` bit instead of std::timed_mutex ownership, so a
 * test can transfer the lock to a NON-dispatch holder without unlocking a
 * std::mutex from a different thread.  This models an add/remove/reset that is
 * already admitted and holds the registry lock when the quiesce finishes its
 * entrant loop: the final acquisition must still prove the lock free. */
struct deferred_lock {
    std::mutex mutex;
    std::condition_variable cv;
    bool held = false;
    std::atomic<bool> defer_next_unlock{false};
    std::atomic<int> lock_calls{0};

    static deferred_lock *self(void *context) {
        return static_cast<deferred_lock *>(context);
    }
    static bool lock(void *context, std::uint32_t timeout_ms) {
        auto *state = self(context);
        state->lock_calls.fetch_add(1);
        std::unique_lock<std::mutex> lock(state->mutex);
        auto free = [state] { return !state->held; };
        if (timeout_ms == UINT32_MAX) {
            state->cv.wait(lock, free);
            state->held = true;
            return true;
        }
        if (!state->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), free))
            return false;
        state->held = true;
        return true;
    }
    static void unlock(void *context) {
        auto *state = self(context);
        if (state->defer_next_unlock.exchange(false))
            return; /* keep `held`: ownership passed to the non-dispatch holder */
        std::lock_guard<std::mutex> lock(state->mutex);
        state->held = false;
        state->cv.notify_all();
    }
    /* Test-only holder release. */
    static void release(void *context) {
        auto *state = self(context);
        std::lock_guard<std::mutex> lock(state->mutex);
        state->held = false;
        state->cv.notify_all();
    }
    static void *current_task(void *) {
        static thread_local char token;
        return &token;
    }
    /* Relogio monotonic exigido pelo quiesce (deadline de parede unico). */
    static std::uint64_t now_us(void *) {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }
    hooks ops() {
        return hooks{this, lock, unlock, current_task, now_us};
    }
};

std::mutex barrier_mutex;
std::condition_variable barrier_cv;
bool callback_entered = false;
bool callback_release = false;
std::atomic<int> callback_calls{0};
std::atomic<int> rec_remove_result{-1};
std::atomic<int> rec_dispatch_result{-1};
registry *same_registry = nullptr;
registry *recursive_registry = nullptr;
wifi_status_t status{7};
std::vector<int> order;

void inflight_cb(const wifi_status_t *, bool, void *) {
    ++callback_calls;
    std::unique_lock<std::mutex> lock(barrier_mutex);
    callback_entered = true;
    barrier_cv.notify_all();
    barrier_cv.wait(lock, [] { return callback_release; });
}

void same_task_cb(const wifi_status_t *, bool, void *) {
    if (same_registry != nullptr)
        rec_remove_result.store(static_cast<int>(same_registry->remove_bounded(same_task_cb, nullptr, 0)));
    ++callback_calls;
}

void recursive_cb(const wifi_status_t *, bool, void *) {
    if (recursive_registry != nullptr)
        rec_dispatch_result.store(static_cast<int>(recursive_registry->dispatch(&status, true)));
    ++callback_calls;
}

void order_cb(const wifi_status_t *, bool, void *ctx) {
    order.push_back(static_cast<int>(reinterpret_cast<std::intptr_t>(ctx)));
}

void test_inflight_remove_timeout_then_retry() {
    fake_lock lock;
    registry reg(make_hooks(lock));
    callback_entered = false;
    callback_release = false;
    callback_calls = 0;
    CHECK(reg.add(inflight_cb, nullptr) == add_result::added);
    std::atomic<int> dispatch_rc{99};
    std::thread dispatcher([&] { dispatch_rc.store(static_cast<int>(reg.dispatch(&status, true))); });
    {
        std::unique_lock<std::mutex> wait(barrier_mutex);
        barrier_cv.wait(wait, [] { return callback_entered; });
    }
    std::atomic<int> remove_rc{99};
    std::thread remover([&] { remove_rc.store(static_cast<int>(reg.remove_bounded(inflight_cb, nullptr, 20))); });
    remover.join();
    CHECK(remove_rc.load() == static_cast<int>(remove_result::timeout));
    CHECK(reg.count() == 1);
    {
        std::lock_guard<std::mutex> release(barrier_mutex);
        callback_release = true;
    }
    barrier_cv.notify_all();
    dispatcher.join();
    CHECK(dispatch_rc.load() == static_cast<int>(dispatch_result::dispatched));
    CHECK(callback_calls.load() == 1);
    CHECK(reg.remove_bounded(inflight_cb, nullptr, 0) == remove_result::removed);
    CHECK(reg.count() == 0);
    CHECK(reg.dispatch(&status, true) == dispatch_result::empty);
    CHECK(reg.remove_bounded(inflight_cb, nullptr, 0) == remove_result::absent);
}

void test_same_task_remove_is_reentrant_before_lock() {
    fake_lock lock;
    registry reg(make_hooks(lock));
    same_registry = &reg;
    rec_remove_result = -1;
    callback_calls = 0;
    CHECK(reg.add(same_task_cb, nullptr) == add_result::added);
    CHECK(reg.dispatch(&status, true) == dispatch_result::dispatched);
    CHECK(rec_remove_result.load() == static_cast<int>(remove_result::reentrant));
    CHECK(reg.count() == 1); /* reentrant rejection did not remove */
    CHECK(callback_calls.load() == 1);
    same_registry = nullptr;
}

void test_recursive_dispatch_returns_before_lock() {
    fake_lock lock;
    registry reg(make_hooks(lock));
    recursive_registry = &reg;
    rec_dispatch_result = -1;
    callback_calls = 0;
    CHECK(reg.add(recursive_cb, nullptr) == add_result::added);
    CHECK(reg.dispatch(&status, true) == dispatch_result::dispatched);
    CHECK(rec_dispatch_result.load() == static_cast<int>(dispatch_result::reentrant));
    CHECK(reg.count() == 1);
    CHECK(callback_calls.load() == 1);
    recursive_registry = nullptr;
}

/* Adversarial: reset() takes the injected lock with timeout 0; while a
 * callback holds it, reset silently skips and the listener remains.  The
 * production stop must not destroy the queue/context in that case. */
void test_reset_concurrent_dispatch_silently_skips() {
    fake_lock lock;
    registry reg(make_hooks(lock));
    callback_entered = false;
    callback_release = false;
    callback_calls = 0;
    CHECK(reg.add(inflight_cb, nullptr) == add_result::added);
    std::thread dispatcher([&] { (void)reg.dispatch(&status, true); });
    {
        std::unique_lock<std::mutex> wait(barrier_mutex);
        barrier_cv.wait(wait, [] { return callback_entered; });
    }
    CHECK(!reg.reset(0)); /* callback still holds the fake lock: no ACK */
    CHECK(reg.count() == 1);
    {
        std::lock_guard<std::mutex> release(barrier_mutex);
        callback_release = true;
    }
    barrier_cv.notify_all();
    dispatcher.join();
    CHECK(callback_calls.load() == 1);
    CHECK(reg.count() == 1);
    /* After the callback returns, the bounded reset can ACK and clear. */
    CHECK(reg.reset(0));
    CHECK(reg.count() == 0);
    CHECK(reg.dispatch(&status, true) == dispatch_result::empty);
    CHECK(callback_calls.load() == 1);
}

void test_dedup_capacity_order_and_other_subscribers() {
    fake_lock lock;
    registry reg(make_hooks(lock));
    order.clear();
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(1)) == add_result::added);
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(2)) == add_result::added);
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(1)) == add_result::duplicate);
    CHECK(reg.count() == 2);
    CHECK(reg.dispatch(&status, true) == dispatch_result::dispatched);
    CHECK((order == std::vector<int>{1, 2}));
    CHECK(reg.remove_bounded(order_cb, reinterpret_cast<void *>(1), 0) == remove_result::removed);
    order.clear();
    CHECK(reg.dispatch(&status, true) == dispatch_result::dispatched);
    CHECK((order == std::vector<int>{2}));
    CHECK(reg.remove_bounded(order_cb, reinterpret_cast<void *>(1), 0) == remove_result::absent);
    /* capacity is bounded (4); duplicate/absent semantics stay stable. */
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(3)) == add_result::added);
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(4)) == add_result::added);
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(5)) == add_result::added);
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(6)) == add_result::full);
    CHECK(reg.count() == registry::capacity);
    CHECK(reg.reset());
    CHECK(reg.count() == 0);
    CHECK(reg.dispatch(&status, true) == dispatch_result::empty);
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(7)) == add_result::added);
    CHECK(reg.count() == 1);
}

/* --- quiesce/resume da admissao (W-retry, registry real) ------------------ */

std::atomic<bool> ack_published{false};
std::atomic<bool> post_ack_callback{false};

void ack_probe_cb(const wifi_status_t *, bool, void *) {
    ++callback_calls;
    if (ack_published.load())
        post_ack_callback.store(true);
}

std::mutex gate_mutex;
std::condition_variable gate_cv;
bool gate_entered = false;
bool gate_release = false;

/* Last-slot callback: the test arms `defer_next_unlock` while it runs, so the
 * registry's unlock leaves the lock held by a hypothetical non-dispatch
 * holder (add/remove/reset) exactly after the final slot. */
void deferred_gate_cb(const wifi_status_t *, bool, void *) {
    std::unique_lock<std::mutex> lock(gate_mutex);
    gate_entered = true;
    gate_cv.notify_all();
    gate_cv.wait(lock, [] { return gate_release; });
}

void test_quiesce_busy_timeout_then_retry_ack() {
    fake_lock lock;
    registry reg(make_hooks(lock));
    callback_entered = false;
    callback_release = false;
    callback_calls = 0;
    CHECK(reg.add(inflight_cb, nullptr) == add_result::added);
    std::atomic<int> dispatch_rc{99};
    std::thread dispatcher([&] { dispatch_rc.store(static_cast<int>(reg.dispatch(&status, true))); });
    {
        std::unique_lock<std::mutex> wait(barrier_mutex);
        barrier_cv.wait(wait, [] { return callback_entered; });
    }
    CHECK(reg.quiesce_dispatch(10) == quiesce_result::timeout);
    CHECK(reg.count() == 1); /* slots retidos */
    CHECK(reg.dispatch_quiesced());
    CHECK(reg.dispatch(&status, true) == dispatch_result::quiesced);
    {
        std::lock_guard<std::mutex> release(barrier_mutex);
        callback_release = true;
    }
    barrier_cv.notify_all();
    dispatcher.join();
    CHECK(dispatch_rc.load() == static_cast<int>(dispatch_result::dispatched));
    CHECK(callback_calls.load() == 1);
    CHECK(reg.quiesce_dispatch(1000) == quiesce_result::ack); /* retry ACK */
    CHECK(reg.count() == 1);
    CHECK(!reg.dispatching_on_current_task());
    CHECK(reg.dispatch(&status, true) == dispatch_result::quiesced);
    CHECK(callback_calls.load() == 1); /* nenhum callback apos o ACK */
    CHECK(reg.resume_dispatch());
    CHECK(reg.dispatch(&status, true) == dispatch_result::dispatched);
    CHECK(callback_calls.load() == 2);
}

void test_quiesce_no_callback_after_ack_with_concurrent_entrants() {
    fake_lock lock;
    registry reg(make_hooks(lock));
    callback_calls = 0;
    ack_published = false;
    post_ack_callback = false;
    CHECK(reg.add(ack_probe_cb, nullptr) == add_result::added);
    std::atomic<bool> stop_hammers{false};
    std::atomic<int> quiesced_seen{0};
    auto hammer = [&] {
        while (!stop_hammers.load()) {
            if (reg.dispatch(&status, true) == dispatch_result::quiesced)
                quiesced_seen.fetch_add(1);
        }
    };
    std::thread first(hammer);
    std::thread second(hammer);
    CHECK(reg.quiesce_dispatch(1000) == quiesce_result::ack);
    ack_published = true; /* qualquer callback a partir daqui seria pos-ACK */
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    stop_hammers = true;
    first.join();
    second.join();
    CHECK(!post_ack_callback.load());
    CHECK(quiesced_seen.load() > 0);
    CHECK(reg.count() == 1);
    CHECK(reg.resume_dispatch());
    CHECK(reg.dispatch(&status, true) == dispatch_result::dispatched);
}

void test_quiesce_add_remove_during_quiesce() {
    fake_lock lock;
    registry reg(make_hooks(lock));
    order.clear();
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(1)) == add_result::added);
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(2)) == add_result::added);
    CHECK(reg.quiesce_dispatch(1000) == quiesce_result::ack);
    /* Admissao fechada: nao registra listener na geracao de stop. */
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(3)) == add_result::invalid);
    CHECK(reg.count() == 2);
    /* Remocao seletiva do owner continua permitida durante o quiesce. */
    CHECK(reg.remove_bounded(order_cb, reinterpret_cast<void *>(1), 0) == remove_result::removed);
    CHECK(reg.count() == 1);
    CHECK(reg.remove_bounded(order_cb, reinterpret_cast<void *>(1), 0) == remove_result::absent);
    CHECK(reg.resume_dispatch());
    CHECK(reg.dispatch(&status, true) == dispatch_result::dispatched);
    CHECK((order == std::vector<int>{2}));
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(3)) == add_result::added);
}

void test_quiesce_preserves_four_slots_order_and_resume_allows_new() {
    fake_lock lock;
    registry reg(make_hooks(lock));
    order.clear();
    for (int slot = 1; slot <= 4; ++slot)
        CHECK(reg.add(order_cb, reinterpret_cast<void *>(slot)) == add_result::added);
    CHECK(reg.count() == registry::capacity);
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(9)) == add_result::full);
    CHECK(reg.quiesce_dispatch(1000) == quiesce_result::ack);
    CHECK(reg.count() == registry::capacity); /* 4 slots preservados */
    CHECK(reg.resume_dispatch());
    CHECK(reg.dispatch(&status, true) == dispatch_result::dispatched);
    CHECK((order == std::vector<int>{1, 2, 3, 4}));
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(9)) == add_result::full);
}

/* Adversarial barrier: a second dispatch was already admitted and is queued on
 * the registry lock while the first callback is in flight.  Quiesce must NOT
 * publish an ACK while that entrant is pending; after the queued entrant runs,
 * a retry may ACK and no callback may start after it. */
void test_quiesce_waits_admitted_entrant_queued_on_lock() {
    fake_lock lock;
    registry reg(make_hooks(lock));
    callback_entered = false;
    callback_release = false;
    callback_calls = 0;
    CHECK(reg.add(inflight_cb, nullptr) == add_result::added);
    std::atomic<int> first_rc{99};
    std::atomic<int> second_rc{99};
    std::thread first([&] { first_rc.store(static_cast<int>(reg.dispatch(&status, true))); });
    {
        std::unique_lock<std::mutex> wait(barrier_mutex);
        barrier_cv.wait(wait, [] { return callback_entered; });
    }
    /* Second entrant is admitted before the quiesce closes admission; it waits
     * on the same lock the in-flight callback holds. */
    std::thread second([&] { second_rc.store(static_cast<int>(reg.dispatch(&status, true))); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(reg.quiesce_dispatch(10) == quiesce_result::timeout);
    CHECK(callback_calls.load() == 1);
    {
        std::lock_guard<std::mutex> release(barrier_mutex);
        callback_release = true;
    }
    barrier_cv.notify_all();
    first.join();
    second.join();
    CHECK(first_rc.load() == static_cast<int>(dispatch_result::dispatched));
    CHECK(second_rc.load() == static_cast<int>(dispatch_result::dispatched));
    CHECK(callback_calls.load() == 2); /* nenhuma notificacao perdida */
    CHECK(reg.quiesce_dispatch(500) == quiesce_result::ack);
    CHECK(callback_calls.load() == 2); /* nenhum callback depois do ACK */
    CHECK(reg.resume_dispatch());
}

/* The quiesce ACK also requires the injected lock to be free after the entrant
 * count reaches zero.  A non-dispatch holder (add/remove/reset in another
 * task) must force a bounded timeout, not a false ACK. */
void test_quiesce_does_not_ack_while_nondispatch_holder() {
    fake_lock lock;
    registry reg(make_hooks(lock));
    callback_calls = 0;
    CHECK(reg.add(ack_probe_cb, nullptr) == add_result::added);
    lock.mutex.lock(); /* non-dispatch holder: simulated concurrent add/remove */
    CHECK(reg.quiesce_dispatch(20) == quiesce_result::timeout);
    CHECK(reg.count() == 1);
    CHECK(reg.dispatch_quiesced());
    CHECK(reg.dispatch(&status, true) == dispatch_result::quiesced);
    CHECK(callback_calls.load() == 0);
    lock.mutex.unlock();
    CHECK(reg.quiesce_dispatch(100) == quiesce_result::ack);
    CHECK(reg.resume_dispatch());
}

/* Signed deadline: stop uses ONE bounded budget.  The quiesce consumes slices
 * waiting for an admitted entrant, then must give the final lock proof only the
 * REMAINING budget.  This test measures the real function duration and fails if
 * the lock proof receives a second full timeout (the historical ~2x bug). */
void test_quiesce_deadline_is_one_budget() {
    deferred_lock lock;
    registry reg(lock.ops());
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(1)) == add_result::added);
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(2)) == add_result::added);
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(3)) == add_result::added);
    gate_entered = false;
    gate_release = false;
    CHECK(reg.add(deferred_gate_cb, nullptr) == add_result::added);

    std::atomic<int> dispatch_rc{99};
    std::thread dispatcher([&] { dispatch_rc.store(static_cast<int>(reg.dispatch(&status, true))); });
    {
        std::unique_lock<std::mutex> wait(gate_mutex);
        gate_cv.wait(wait, [] { return gate_entered; });
    }

    std::atomic<long> elapsed_ms{-1};
    std::atomic<int> quiesce_rc{-1};
    std::thread quiescer([&] {
        const auto started = std::chrono::steady_clock::now();
        const auto rc = reg.quiesce_dispatch(200);
        elapsed_ms.store(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
        quiesce_rc.store(static_cast<int>(rc));
    });
    /* Wait until the quiesce is really consuming its entrant-wait budget. */
    for (int i = 0; i < 2000 && lock.lock_calls.load() < 50; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(lock.lock_calls.load() >= 50);

    /* Leave the mutex held by the non-dispatch holder after the last slot. */
    lock.defer_next_unlock.store(true);
    {
        std::lock_guard<std::mutex> release(gate_mutex);
        gate_release = true;
    }
    gate_cv.notify_all();
    dispatcher.join();
    quiescer.join();

    CHECK(quiesce_rc.load() == static_cast<int>(quiesce_result::timeout));
    if (elapsed_ms.load() > 205)
        std::printf("quiesce deadline exceeded: %ld ms for a 200 ms budget\n", elapsed_ms.load());
    CHECK(elapsed_ms.load() <= 205); /* one 200 ms budget (+5 ms scheduler margin) */
    CHECK(reg.count() == registry::capacity);
    CHECK(reg.dispatch_quiesced());
    deferred_lock::release(&lock);
    CHECK(reg.quiesce_dispatch(100) == quiesce_result::ack); /* new budget */
    CHECK(reg.resume_dispatch());
}

void test_quiesce_single_wall_clock_deadline() {
    fake_lock lock;
    registry reg(make_hooks(lock));
    callback_entered = false;
    callback_release = false;
    callback_calls = 0;
    CHECK(reg.add(inflight_cb, nullptr) == add_result::added);
    std::thread dispatcher([&] { (void)reg.dispatch(&status, true); });
    {
        std::unique_lock<std::mutex> wait(barrier_mutex);
        barrier_cv.wait(wait, [] { return callback_entered; });
    }
    const auto begin = std::chrono::steady_clock::now();
    CHECK(reg.quiesce_dispatch(300) == quiesce_result::timeout);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
    /* UM deadline de parede: o poll de entrantes e o lock final dividem o mesmo
     * orcamento.  Orcamento duplo dava ~600 ms; a margem cobre scheduler/ASan
     * sem aceitar o bug de dois orcamentos. */
    CHECK(elapsed_ms >= 250);
    CHECK(elapsed_ms < 450);
    CHECK(reg.count() == 1);        /* timeout retem slots */
    CHECK(reg.dispatch_quiesced()); /* e permanece fail-closed */
    {
        std::lock_guard<std::mutex> release(barrier_mutex);
        callback_release = true;
    }
    barrier_cv.notify_all();
    dispatcher.join();
    CHECK(callback_calls.load() == 1);
    CHECK(reg.quiesce_dispatch(1000) == quiesce_result::ack);
}

void test_quiesce_zero_timeout_never_acks() {
    scripted_env env;
    registry reg(env.ops());
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(1)) == add_result::added);
    env.lock_calls.store(0); /* add took the lock; measure only quiesce */
    CHECK(reg.quiesce_dispatch(0) == quiesce_result::timeout);
    CHECK(env.lock_calls.load() == 0); /* zero budget never waits for the lock */
    CHECK(reg.count() == 1);
    CHECK(reg.dispatch_quiesced());
    CHECK(reg.dispatch(&status, true) == dispatch_result::quiesced);
}

void test_quiesce_exact_deadline_is_timeout_before_lock() {
    scripted_env env;
    env.start_value = 0;
    env.after_start = 100000; /* exactly the 100 ms budget */
    registry reg(env.ops());
    CHECK(reg.quiesce_dispatch(100) == quiesce_result::timeout);
    CHECK(env.lock_calls.load() == 0); /* no lock attempt at/after expiry */
    CHECK(reg.dispatch_quiesced());
}

void test_quiesce_late_lock_acquisition_never_acks() {
    scripted_env env;
    env.start_value = 0;
    env.after_start = 0;
    env.jump_to = 100001; /* clock passes the 100 ms deadline during the final lock */
    registry reg(env.ops());
    CHECK(reg.quiesce_dispatch(100) == quiesce_result::timeout);
    CHECK(env.lock_calls.load() == 1); /* acquired late... */
    CHECK(env.last_lock_timeout.load() == 100);
    CHECK(reg.dispatch_quiesced()); /* ...but no ACK */
}

void test_quiesce_backwards_clock_fails_closed() {
    scripted_env env;
    env.start_value = 1000;
    env.after_start = 500; /* clock went backwards: elapsed saturates huge */
    registry reg(env.ops());
    CHECK(reg.quiesce_dispatch(100) == quiesce_result::timeout);
    CHECK(env.lock_calls.load() == 0);
    CHECK(reg.dispatch_quiesced());
}

void test_quiesce_wrapped_clock_uses_unsigned_elapsed() {
    scripted_env env;
    env.start_value = UINT64_MAX - 50;
    env.after_start = 49; /* 100 us after start, across the uint64 wrap */
    registry reg(env.ops());
    CHECK(reg.quiesce_dispatch(100) == quiesce_result::ack);
    CHECK(env.lock_calls.load() == 1);
}

void test_quiesce_large_timeout_does_not_overflow() {
    scripted_env env;
    const std::uint64_t budget_us = static_cast<std::uint64_t>(UINT32_MAX - 1) * 1000u;
    env.start_value = 0;
    env.after_start = budget_us - 1; /* 1 us of the large budget remains */
    registry reg(env.ops());
    CHECK(reg.quiesce_dispatch(UINT32_MAX - 1) == quiesce_result::ack);
    CHECK(env.lock_calls.load() == 1);
    CHECK(env.last_lock_timeout.load() == 1); /* 1 us rounds up to 1 ms */
}

/* Sequencia do stop/start NORMAL do manager, no registry real: 4 slots (um
 * deles em voo) -> quiesce timeout retendo -> retry ACK -> nenhum callback ->
 * resume -> os MESMOS slots na mesma ordem (sem re-registro).  A fila
 * coalescida/drain e estrutural no wifi_mgr (nao ha fila no registry). */
void test_manager_stop_start_sequence_keeps_four_slots() {
    fake_lock lock;
    registry reg(make_hooks(lock));
    order.clear();
    callback_entered = false;
    callback_release = false;
    callback_calls = 0;
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(1)) == add_result::added);
    CHECK(reg.add(inflight_cb, nullptr) == add_result::added);
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(2)) == add_result::added);
    CHECK(reg.add(order_cb, reinterpret_cast<void *>(3)) == add_result::added);
    CHECK(reg.count() == registry::capacity);
    std::atomic<int> dispatch_rc{99};
    std::thread dispatcher([&] { dispatch_rc.store(static_cast<int>(reg.dispatch(&status, true))); });
    {
        std::unique_lock<std::mutex> wait(barrier_mutex);
        barrier_cv.wait(wait, [] { return callback_entered; });
    }
    /* stop: callback em voo => sem ACK, mas os 4 slots ficam. */
    CHECK(reg.quiesce_dispatch(10) == quiesce_result::timeout);
    CHECK(reg.count() == registry::capacity);
    CHECK(reg.dispatch(&status, true) == dispatch_result::quiesced);
    {
        std::lock_guard<std::mutex> release(barrier_mutex);
        callback_release = true;
    }
    barrier_cv.notify_all();
    dispatcher.join();
    CHECK(dispatch_rc.load() == static_cast<int>(dispatch_result::dispatched));
    /* retry bounded com orcamento novo => ACK. */
    CHECK(reg.quiesce_dispatch(1000) == quiesce_result::ack);
    CHECK(reg.count() == registry::capacity);
    const int calls_after_ack = callback_calls.load();
    CHECK(reg.dispatch(&status, true) == dispatch_result::quiesced);
    CHECK(callback_calls.load() == calls_after_ack); /* nada roda no intervalo */
    /* start: reabre e os mesmos 4 subscribers seguem, na mesma ordem. */
    order.clear();
    CHECK(reg.resume_dispatch());
    CHECK(reg.dispatch(&status, true) == dispatch_result::dispatched);
    CHECK((order == std::vector<int>{1, 2, 3}));
    CHECK(reg.count() == registry::capacity);
}

} // namespace

int main() {
    test_inflight_remove_timeout_then_retry();
    test_same_task_remove_is_reentrant_before_lock();
    test_recursive_dispatch_returns_before_lock();
    test_dedup_capacity_order_and_other_subscribers();
    test_reset_concurrent_dispatch_silently_skips();
    test_quiesce_busy_timeout_then_retry_ack();
    test_quiesce_no_callback_after_ack_with_concurrent_entrants();
    test_quiesce_add_remove_during_quiesce();
    test_quiesce_preserves_four_slots_order_and_resume_allows_new();
    test_quiesce_single_wall_clock_deadline();
    test_manager_stop_start_sequence_keeps_four_slots();
    test_quiesce_zero_timeout_never_acks();
    test_quiesce_exact_deadline_is_timeout_before_lock();
    test_quiesce_late_lock_acquisition_never_acks();
    test_quiesce_backwards_clock_fails_closed();
    test_quiesce_wrapped_clock_uses_unsigned_elapsed();
    test_quiesce_large_timeout_does_not_overflow();
    test_quiesce_waits_admitted_entrant_queued_on_lock();
    test_quiesce_does_not_ack_while_nondispatch_holder();
    test_quiesce_deadline_is_one_budget();
    std::printf("%s: wifi listener registry harness (%d checks, %d failures)\n", failures == 0 ? "PASS" : "FAIL",
                checks, failures);
    return failures == 0 ? 0 : 1;
}
