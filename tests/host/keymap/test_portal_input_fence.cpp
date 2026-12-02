#include "apps/portal/cyberdeck_portal_input_fence.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

namespace {

using cyberdeck_portal::input_fence::decision;
using cyberdeck_portal::input_fence::policy;
using cyberdeck_portal::input_fence::source;

int failures = 0;
#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

/* TEST-PORTAL-INPUT-FENCE-01: arm bloqueia ingresso remoto ate um restore
 * explicitamente concluido; Enter/Esc fisicos do modal continuam passando. */
void test_inert_then_sticky_remote_and_modal_physical() {
    policy fence;
    CHECK(!fence.armed());
    CHECK(!fence.timed_out());
    CHECK(fence.admit(source::physical, false) == decision::allow);
    CHECK(fence.admit(source::remote, false) == decision::allow);
    CHECK(fence.denied_remote() == 0);

    fence.arm();
    CHECK(fence.armed());
    CHECK(fence.admit(source::remote, true) == decision::deny_remote);
    CHECK(fence.admit(source::remote, false) == decision::deny_remote);
    CHECK(fence.denied_remote() == 2);
    /* Enter/Esc fisico do modal continua passando. */
    CHECK(fence.admit(source::physical, true) == decision::allow);
    CHECK(fence.admit(source::physical, false) == decision::deny_physical_outside_confirmation);

    /* Repetir o arm nao reabre nem zera contadores. */
    fence.arm();
    CHECK(fence.admit(source::remote, true) == decision::deny_remote);
    CHECK(fence.denied_remote() == 3);
    CHECK(fence.admit(source::physical, true) == decision::allow);
}

/* Timeout mantem o gate fechado; nao libera ingressos por si so. */
void test_timeout_stays_closed() {
    policy fence;
    fence.arm();
    fence.mark_timeout();
    CHECK(fence.armed());
    CHECK(fence.timed_out());
    CHECK(fence.admit(source::remote, false) == decision::deny_remote);
    CHECK(fence.admit(source::physical, false) == decision::deny_physical_outside_confirmation);
    CHECK(fence.admit(source::physical, true) == decision::allow);
    fence.arm();
    CHECK(fence.timed_out());
    CHECK(fence.admit(source::remote, true) == decision::deny_remote);
}

void test_resume_only_after_restoration() {
    policy fence;
    CHECK(!fence.resume_after_restore(true));
    fence.arm();
    fence.mark_timeout();
    CHECK(!fence.resume_after_restore(false));
    CHECK(fence.armed() && fence.timed_out());
    CHECK(fence.admit(source::remote, false) == decision::deny_remote);
    CHECK(fence.resume_after_restore(true));
    CHECK(!fence.armed() && !fence.timed_out());
    CHECK(fence.admit(source::remote, false) == decision::allow);
    fence.arm();
    CHECK(fence.admit(source::remote, false) == decision::deny_remote);
}

/* TEST-PORTAL-INPUT-FENCE-03 (NEG-INPUT-FENCE-01/06): corrida entre arm e
 * admit.  Quem vence a corrida antes do arm pode passar; depois que `arm()`
 * retorna, NENHUM admit remoto pode ser permitido. */
void test_arm_race_never_allows_remote_after_return() {
    policy fence;
    std::atomic<bool> armed{false};
    std::atomic<int> remote_allowed_after_arm{0};
    std::atomic<int> remote_denied{0};
    std::thread admitter([&] {
        for (int i = 0; i < 20000; ++i) {
            const auto decision_value = fence.admit(source::remote, true);
            if (decision_value == decision::allow) {
                if (armed.load(std::memory_order_acquire))
                    ++remote_allowed_after_arm;
            } else {
                ++remote_denied;
            }
        }
    });
    std::thread armer([&] {
        fence.arm();
        armed.store(true, std::memory_order_release);
    });
    admitter.join();
    armer.join();
    CHECK(remote_allowed_after_arm.load() == 0);
    CHECK(remote_denied.load() > 0);
    CHECK(fence.armed());
    CHECK(fence.admit(source::remote, true) == decision::deny_remote);
}

} // namespace

/* NEG-INPUT-HTTP-01..11: reserve_remote roda a checagem do arm sob o mutex da
 * politica e o commit da fila FORA dele (ordem fila->politica, sem deadlock).
 * Pre-arm reservado continua enfileirado (202 cancelavel); depois do arm a
 * reserva nega sem chamar o commit; backpressure e tipado. */
struct commit_probe {
    std::mutex mutex;
    std::condition_variable cv;
    int result = 0;
    int calls = 0;
    bool block = false;
    bool entered = false;
    bool release = false;
    bool enqueued = false;

    static commit_probe *self(void *context) {
        return static_cast<commit_probe *>(context);
    }
    static int commit(void *context) {
        auto *probe = self(context);
        std::unique_lock<std::mutex> lock(probe->mutex);
        ++probe->calls;
        if (probe->block) {
            probe->entered = true;
            probe->cv.notify_all();
            probe->cv.wait_for(lock, std::chrono::seconds(5), [probe] { return probe->release; });
        }
        probe->enqueued = true; /* side effect of the commit: the queue enqueue */
        return probe->result;
    }
};

void test_reserve_remote_transaction() {
    using cyberdeck_portal::input_fence::reserve_result;
    {
        policy fence;
        commit_probe probe;
        CHECK(fence.reserve_remote(commit_probe::commit, &probe) == reserve_result::reserved);
        CHECK(probe.calls == 1);
        CHECK(fence.reservations() == 1);

        fence.arm();
        CHECK(fence.reserve_remote(commit_probe::commit, &probe) == reserve_result::fenced);
        CHECK(probe.calls == 1); /* negado antes do commit */
        CHECK(fence.denied_remote() == 1);

        commit_probe backpressure;
        backpressure.result = 2;
        policy open;
        CHECK(open.reserve_remote(commit_probe::commit, &backpressure) == reserve_result::backpressure);
        CHECK(!open.armed());

        commit_probe refused;
        refused.result = 1;
        policy other;
        CHECK(other.reserve_remote(commit_probe::commit, &refused) == reserve_result::fenced);
    }
}

/* NEG-INPUT-HTTP-03 (deterministic barrier at the ENQUEUE moment): the commit
 * must run under the same policy mutex as arm.  While the commit is parked
 * before its enqueue side effect, arm() must NOT complete; if it does, the
 * enqueue happens after the fence and a 202 would be returned post-arm. */
void test_reserve_commit_is_linearized_with_arm() {
    using cyberdeck_portal::input_fence::reserve_result;
    policy fence;
    commit_probe probe;
    probe.block = true;
    std::atomic<int> reserved{99};
    std::thread runner([&] { reserved.store(static_cast<int>(fence.reserve_remote(commit_probe::commit, &probe))); });
    {
        std::unique_lock<std::mutex> lock(probe.mutex);
        CHECK(probe.cv.wait_for(lock, std::chrono::seconds(5), [&] { return probe.entered; }));
    }
    std::atomic<bool> arm_done{false};
    std::thread armer([&] {
        fence.arm();
        arm_done.store(true);
    });
    /* Correct transaction: commit holds the policy mutex, so arm waits. */
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(!arm_done.load());
    {
        std::lock_guard<std::mutex> lock(probe.mutex);
        probe.release = true;
    }
    probe.cv.notify_all();
    runner.join();
    armer.join();
    CHECK(reserved.load() == static_cast<int>(reserve_result::reserved));
    CHECK(probe.enqueued);
    CHECK(fence.reserve_remote(commit_probe::commit, &probe) == reserve_result::fenced);
}

int main() {
    test_inert_then_sticky_remote_and_modal_physical();
    test_timeout_stays_closed();
    test_resume_only_after_restoration();
    test_arm_race_never_allows_remote_after_return();
    test_reserve_remote_transaction();
    test_reserve_commit_is_linearized_with_arm();
    if (failures)
        return 1;
    std::puts("PASS: cyberdeck_portal_input_fence");
    return 0;
}
