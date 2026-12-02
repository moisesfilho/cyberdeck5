#include "apps/wifi/cyberdeck_wifi_state_listener_registry.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace {
using cyberdeck_wifi_state_listeners::add_result;
using cyberdeck_wifi_state_listeners::dispatch_result;
using cyberdeck_wifi_state_listeners::hooks;
using cyberdeck_wifi_state_listeners::quiesce_result;
using cyberdeck_wifi_state_listeners::registry;
using cyberdeck_wifi_state_listeners::remove_result;

int failures = 0;
#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

struct fake_lock {
    std::timed_mutex mutex;
    std::mutex state_mutex;
    std::condition_variable cv;
    /* nullptr = token por thread (dispatch real concorrente nao parece
     * reentrante); um valor fixo simula "a task do marker". */
    void *current_task = nullptr;
    int lock_calls = 0;
    int unlock_calls = 0;

    static bool lock(void *context, std::uint32_t timeout_ms) {
        auto *self = static_cast<fake_lock *>(context);
        {
            std::lock_guard<std::mutex> lock(self->state_mutex);
            ++self->lock_calls;
        }
        if (timeout_ms == UINT32_MAX) {
            self->mutex.lock();
            return true;
        }
        return self->mutex.try_lock_for(std::chrono::milliseconds(timeout_ms));
    }
    static void unlock(void *context) {
        auto *self = static_cast<fake_lock *>(context);
        {
            std::lock_guard<std::mutex> lock(self->state_mutex);
            ++self->unlock_calls;
        }
        self->mutex.unlock();
    }
    static void *task(void *context) {
        auto *self = static_cast<fake_lock *>(context);
        if (self->current_task != nullptr)
            return self->current_task;
        static thread_local char token;
        return &token;
    }
    /* Relogio monotonic do quiesce (host: steady_clock real). */
    static std::uint64_t now_us(void *) {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }
    hooks ops() {
        return hooks{this, lock, unlock, task, now_us};
    }
};

static void cb_a(const wifi_status_t *, bool, void *) {}
static void cb_b(const wifi_status_t *, bool, void *) {}
static void cb_c(const wifi_status_t *, bool, void *) {}

void test_add_dedup_capacity_and_remove() {
    fake_lock locks;
    registry reg(locks.ops());
    CHECK(reg.add(cb_a, nullptr) == add_result::added);
    CHECK(reg.add(cb_a, nullptr) == add_result::duplicate);
    CHECK(reg.add(cb_b, nullptr) == add_result::added);
    CHECK(reg.count() == 2);
    for (std::size_t i = 2; i < registry::capacity; ++i)
        CHECK(reg.add(cb_a, reinterpret_cast<void *>(i)) == add_result::added);
    CHECK(reg.add(cb_c, nullptr) == add_result::full);
    CHECK(reg.remove_bounded(cb_b, nullptr, 100) == remove_result::removed);
    CHECK(reg.remove_bounded(cb_b, nullptr, 100) == remove_result::absent); /* idempotente */
    CHECK(reg.remove_bounded(nullptr, nullptr, 100) == remove_result::invalid);
}

void test_timeout_keeps_listener() {
    fake_lock locks;
    registry reg(locks.ops());
    CHECK(reg.add(cb_a, nullptr) == add_result::added);
    locks.mutex.lock(); /* callback em voo/outra task segurando o lock */
    CHECK(reg.remove_bounded(cb_a, nullptr, 5) == remove_result::timeout);
    locks.mutex.unlock();
    CHECK(reg.count() == 1); /* sem ACK: permanece */
    CHECK(reg.remove_bounded(cb_a, nullptr, 100) == remove_result::removed);
}

void test_reentrant_guards_before_lock() {
    fake_lock locks;
    registry reg(locks.ops());
    CHECK(reg.add(cb_a, nullptr) == add_result::added);
    locks.current_task = reinterpret_cast<void *>(7);
    /* Simula o marker do dispatch atual para esta task. */
    /* dispatch() nao pode ser chamado aqui sem um callback; usamos um callback
     * que tenta dispatch/remove reentrante durante o dispatch real. */
    static bool remove_reentrant_result = false;
    static bool dispatch_reentrant_result = false;
    static registry *active_registry = nullptr;
    static fake_lock *active_locks = nullptr;
    static int reentrant_added_locks = -1;
    struct probe {
        static void callback(const wifi_status_t *, bool, void *) {
            const int locks_before_reentrant = active_locks->lock_calls;
            remove_reentrant_result = active_registry->remove_bounded(cb_a, nullptr, 100) == remove_result::reentrant;
            dispatch_reentrant_result = active_registry->dispatch(nullptr, false) == dispatch_result::reentrant;
            reentrant_added_locks = active_locks->lock_calls - locks_before_reentrant;
        }
    };
    registry reentrant(locks.ops());
    CHECK(reentrant.add(probe::callback, nullptr) == add_result::added);
    active_registry = &reentrant;
    active_locks = &locks;
    CHECK(reentrant.dispatch(nullptr, true) == dispatch_result::dispatched);
    CHECK(remove_reentrant_result);
    CHECK(dispatch_reentrant_result);
    /* Guardas retornaram ANTES do lock: apenas o lock do dispatch real. */
    CHECK(reentrant_added_locks == 0); /* guardas reentrantes nao tocam o lock */
}

void test_dispatch_order_and_no_callback_after_remove() {
    fake_lock locks;
    registry reg(locks.ops());
    static int a_calls = 0;
    static int b_calls = 0;
    struct counters {
        static void ca(const wifi_status_t *, bool, void *) {
            ++a_calls;
        }
        static void cb(const wifi_status_t *, bool, void *) {
            ++b_calls;
        }
    };
    CHECK(reg.add(counters::ca, nullptr) == add_result::added);
    CHECK(reg.add(counters::cb, nullptr) == add_result::added);
    CHECK(reg.dispatch(nullptr, true) == dispatch_result::dispatched);
    CHECK(a_calls == 1 && b_calls == 1);
    CHECK(reg.remove_bounded(counters::ca, nullptr, 100) == remove_result::removed);
    CHECK(reg.dispatch(nullptr, true) == dispatch_result::dispatched);
    CHECK(a_calls == 1 && b_calls == 2); /* removido nao roda mais */
}

void test_dispatch_guard_and_reset_concurrency() {
    fake_lock locks;
    registry reg(locks.ops());
    static registry *active = nullptr;
    static bool inside = false;
    struct probe {
        static void cb(const wifi_status_t *, bool, void *) {
            inside = active->dispatching_on_current_task();
        }
    };
    CHECK(reg.add(probe::cb, nullptr) == add_result::added);
    active = &reg;
    CHECK(!reg.dispatching_on_current_task());
    CHECK(reg.dispatch(nullptr, true) == dispatch_result::dispatched);
    CHECK(inside);
    CHECK(!reg.dispatching_on_current_task()); /* marker restaurado apos o callback */

    /* reset concorrente a um callback/lock: try-lock 0 falha, NAO limpa. */
    locks.mutex.lock();
    CHECK(!reg.reset(0)); /* ACK ausente: retem listeners */
    locks.mutex.unlock();
    CHECK(reg.count() == 1);
    CHECK(reg.reset(1000));
    CHECK(reg.count() == 0);
}

/* --- quiesce/resume da admissao de dispatch (W-retry, registry-only) ------ */

struct quiesce_barrier {
    std::mutex mutex;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;

    void wait_entered() {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [this] { return entered; });
    }
    void open() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            release = true;
        }
        cv.notify_all();
    }
};

quiesce_barrier *active_barrier = nullptr;
std::atomic<int> blocked_calls{0};
std::vector<int> quiesce_order;

void blocking_cb(const wifi_status_t *, bool, void *) {
    ++blocked_calls;
    quiesce_barrier *barrier = active_barrier;
    if (barrier == nullptr)
        return;
    std::unique_lock<std::mutex> lock(barrier->mutex);
    barrier->entered = true;
    barrier->cv.notify_all();
    barrier->cv.wait(lock, [barrier] { return barrier->release; });
}

void order_ctx_cb(const wifi_status_t *, bool, void *ctx) {
    quiesce_order.push_back(static_cast<int>(reinterpret_cast<std::intptr_t>(ctx)));
}

void test_quiesce_ack_preserves_slots_order_and_blocks_dispatch() {
    fake_lock locks;
    registry reg(locks.ops());
    quiesce_order.clear();
    CHECK(reg.add(order_ctx_cb, reinterpret_cast<void *>(1)) == add_result::added);
    CHECK(reg.add(order_ctx_cb, reinterpret_cast<void *>(2)) == add_result::added);
    CHECK(reg.add(order_ctx_cb, reinterpret_cast<void *>(3)) == add_result::added);
    CHECK(reg.dispatch(nullptr, true) == dispatch_result::dispatched);
    CHECK((quiesce_order == std::vector<int>{1, 2, 3}));
    CHECK(!reg.dispatch_quiesced());
    CHECK(reg.quiesce_dispatch(100) == quiesce_result::ack);
    CHECK(reg.dispatch_quiesced());
    CHECK(reg.count() == 3); /* slots/capacidade/ordem preservados */
    quiesce_order.clear();
    CHECK(reg.dispatch(nullptr, true) == dispatch_result::quiesced);
    CHECK(quiesce_order.empty()); /* nenhum callback roda apos o ACK */
    CHECK(reg.resume_dispatch());
    CHECK(!reg.dispatch_quiesced());
    CHECK(reg.dispatch(nullptr, true) == dispatch_result::dispatched);
    CHECK((quiesce_order == std::vector<int>{1, 2, 3}));
    CHECK(!reg.resume_dispatch()); /* admissao ja aberta */
}

void test_quiesce_timeout_retains_then_retry_ack() {
    fake_lock locks;
    registry reg(locks.ops());
    quiesce_barrier barrier;
    active_barrier = &barrier;
    blocked_calls = 0;
    CHECK(reg.add(blocking_cb, nullptr) == add_result::added);
    std::atomic<int> dispatch_rc{99};
    std::thread dispatcher([&] { dispatch_rc.store(static_cast<int>(reg.dispatch(nullptr, true))); });
    barrier.wait_entered();
    CHECK(reg.quiesce_dispatch(5) == quiesce_result::timeout); /* callback em voo */
    CHECK(reg.count() == 1);                                   /* nada resetado */
    CHECK(reg.dispatch_quiesced());                            /* fail-closed retido */
    CHECK(reg.dispatch(nullptr, true) == dispatch_result::quiesced);
    CHECK(blocked_calls.load() == 1);
    barrier.open();
    dispatcher.join();
    CHECK(dispatch_rc.load() == static_cast<int>(dispatch_result::dispatched));
    CHECK(reg.quiesce_dispatch(500) == quiesce_result::ack); /* retry drenado */
    CHECK(reg.count() == 1);
    CHECK(blocked_calls.load() == 1); /* ACK: nada roda depois */
    CHECK(reg.resume_dispatch());
    CHECK(reg.remove_bounded(blocking_cb, nullptr, 100) == remove_result::removed);
    active_barrier = nullptr;
}

void test_quiesce_waits_admitted_entrant_waiting_on_mutex() {
    fake_lock locks;
    registry reg(locks.ops());
    quiesce_barrier barrier;
    active_barrier = &barrier;
    blocked_calls = 0;
    CHECK(reg.add(blocking_cb, nullptr) == add_result::added);
    std::atomic<int> first_rc{99};
    std::atomic<int> second_rc{99};
    std::thread first([&] { first_rc.store(static_cast<int>(reg.dispatch(nullptr, true))); });
    barrier.wait_entered();
    /* Entrante ja admitido, aguardando o mutex que o callback em voo segura. */
    std::thread second([&] { second_rc.store(static_cast<int>(reg.dispatch(nullptr, true))); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(reg.quiesce_dispatch(10) == quiesce_result::timeout);
    CHECK(blocked_calls.load() == 1); /* o entrante aguardando ainda nao rodou */
    barrier.open();
    first.join();
    second.join();
    CHECK(first_rc.load() == static_cast<int>(dispatch_result::dispatched));
    CHECK(second_rc.load() == static_cast<int>(dispatch_result::dispatched));
    CHECK(blocked_calls.load() == 2);
    CHECK(reg.quiesce_dispatch(500) == quiesce_result::ack);
    CHECK(blocked_calls.load() == 2); /* nenhum callback apos o ACK */
    CHECK(reg.resume_dispatch());
    active_barrier = nullptr;
}

void test_quiesce_allows_selective_remove_and_rejects_add() {
    fake_lock locks;
    registry reg(locks.ops());
    CHECK(reg.add(cb_a, nullptr) == add_result::added);
    CHECK(reg.add(cb_b, nullptr) == add_result::added);
    CHECK(reg.quiesce_dispatch(100) == quiesce_result::ack);
    CHECK(reg.add(cb_c, nullptr) == add_result::invalid); /* nao registra na geracao de stop */
    CHECK(reg.count() == 2);
    CHECK(reg.remove_bounded(cb_a, nullptr, 100) == remove_result::removed);
    CHECK(reg.count() == 1);
    CHECK(reg.remove_bounded(cb_a, nullptr, 0) == remove_result::absent);
    CHECK(reg.dispatch_quiesced());
    CHECK(reg.resume_dispatch());
    CHECK(reg.add(cb_c, nullptr) == add_result::added);
    CHECK(reg.count() == 2);
}

void test_quiesce_invalid_state_leaves_admission_open() {
    registry bare;
    CHECK(bare.quiesce_dispatch(10) == quiesce_result::invalid_state);
    CHECK(!bare.dispatch_quiesced());

    fake_lock locks;
    /* Sem relogio monotonic injetado nao existe prova do deadline. */
    registry no_clock(hooks{&locks, fake_lock::lock, fake_lock::unlock, fake_lock::task, nullptr});
    CHECK(no_clock.quiesce_dispatch(10) == quiesce_result::invalid_state);
    CHECK(!no_clock.dispatch_quiesced());

    registry reg(locks.ops());
    CHECK(reg.add(cb_a, nullptr) == add_result::added);
    CHECK(reg.quiesce_dispatch(UINT32_MAX) == quiesce_result::invalid_state); /* precisa ser bounded */
    CHECK(!reg.dispatch_quiesced());
    CHECK(reg.dispatch(nullptr, true) == dispatch_result::dispatched);
    CHECK(reg.count() == 1);
    /* timeout_ms == 0 nao espera nada: nunca um ACK nao-provado. */
    CHECK(reg.quiesce_dispatch(0) == quiesce_result::timeout);
    CHECK(reg.count() == 1);
    CHECK(reg.dispatch_quiesced()); /* timeout zero nao ACK e retem fail-closed */
}

} // namespace

int main() {
    test_add_dedup_capacity_and_remove();
    test_timeout_keeps_listener();
    test_reentrant_guards_before_lock();
    test_dispatch_order_and_no_callback_after_remove();
    test_dispatch_guard_and_reset_concurrency();
    test_quiesce_ack_preserves_slots_order_and_blocks_dispatch();
    test_quiesce_timeout_retains_then_retry_ack();
    test_quiesce_waits_admitted_entrant_waiting_on_mutex();
    test_quiesce_allows_selective_remove_and_rejects_add();
    test_quiesce_invalid_state_leaves_admission_open();
    if (failures)
        return 1;
    std::puts("PASS: cyberdeck_wifi_state_listener_registry");
    return 0;
}
