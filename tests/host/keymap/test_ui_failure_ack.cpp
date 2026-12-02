#include "apps/runtime/cyberdeck_deinit_coordinator.h"
#include "apps/runtime/cyberdeck_ui_failure_ack.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

using cyberdeck_ui_failure::ports;
using cyberdeck_ui_failure::result_info;
using cyberdeck_ui_failure::stage;
using cyberdeck_ui_failure::state;
using cyberdeck_ui_failure::step;
using cyberdeck_ui_failure::verdict;

namespace {

int failures = 0;
int checks = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(c)) {                                                                                                    \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                   \
        }                                                                                                              \
    } while (false)

struct fake {
    std::uint64_t now_us = 1000000;
    std::atomic<int> wifi_calls{0}, keyboard_calls{0}, workers_calls{0};
    std::vector<std::uint32_t> wifi_budgets, keyboard_budgets, workers_budgets;
    step wifi = step::ack, keyboard = step::ack, workers = step::ack;
    std::uint64_t wifi_consumes_us = 0, keyboard_consumes_us = 0, workers_consumes_us = 0;
    bool block_wifi = false;
    std::mutex gate;
    std::condition_variable gate_cv;
    bool wifi_entered = false, wifi_release = false;
    bool first_read = true;

    /* Reentrancy from a stage callback: the recursive run must fail closed on
     * `busy` and must not deadlock or call another stage. */
    ports *nested_ports = nullptr;
    state *nested_state = nullptr;
    bool reenter_wifi = false;
    int reentrant_outcome = -1;

    /* Nested C binding: quiesce_workers delegates to the real coordinator with
     * the SAME clock and the outer remaining budget. */
    cyberdeck_deinit::ports c_ports{};
    cyberdeck_deinit::state c_state{};

    static std::uint64_t clock(void *context) {
        return static_cast<fake *>(context)->now_us;
    }
    static step remove_wifi(void *context, std::uint32_t timeout_ms) {
        auto *self = static_cast<fake *>(context);
        ++self->wifi_calls;
        self->wifi_budgets.push_back(timeout_ms);
        if (self->reenter_wifi && self->nested_ports != nullptr && self->nested_state != nullptr) {
            self->reenter_wifi = false;
            const auto nested = cyberdeck_ui_failure::run(*self->nested_ports, *self->nested_state, 100);
            self->reentrant_outcome = static_cast<int>(nested.outcome);
        }
        if (self->block_wifi) {
            std::unique_lock<std::mutex> lock(self->gate);
            self->wifi_entered = true;
            self->gate_cv.notify_all();
            self->gate_cv.wait(lock, [self] { return self->wifi_release; });
        }
        self->now_us += self->wifi_consumes_us;
        return self->wifi;
    }
    static step stop_keyboard(void *context, std::uint32_t timeout_ms) {
        auto *self = static_cast<fake *>(context);
        ++self->keyboard_calls;
        self->keyboard_budgets.push_back(timeout_ms);
        self->now_us += self->keyboard_consumes_us;
        return self->keyboard;
    }
    static step quiesce_workers(void *context, std::uint32_t timeout_ms) {
        auto *self = static_cast<fake *>(context);
        ++self->workers_calls;
        self->workers_budgets.push_back(timeout_ms);
        self->now_us += self->workers_consumes_us;
        return self->workers;
    }
    static step quiesce_workers_nested(void *context, std::uint32_t timeout_ms) {
        auto *self = static_cast<fake *>(context);
        ++self->workers_calls;
        self->workers_budgets.push_back(timeout_ms);
        const auto r = cyberdeck_deinit::quiesce(self->c_ports, self->c_state, timeout_ms);
        if (r == cyberdeck_deinit::result::ack)
            return step::ack;
        if (r == cyberdeck_deinit::result::timeout)
            return step::timeout;
        return step::invalid;
    }
    /* SETUP do 4o estagio (D, NEG-CLICK-A1-*): o fake so declara a porta nova
     * sem consumir relogio/budget, para que as assercoes existentes de W/K/C
     * (ordem, saldos, contagens) permanecam identicas.  Nenhuma assercao deste
     * arquivo foi alterada. */
    std::atomic<int> click_calls{0};
    std::vector<std::uint32_t> click_budgets;
    step click = step::ack;
    std::uint64_t click_consumes_us = 0;
    static step drain_clicks(void *context, std::uint32_t timeout_ms) {
        auto *self = static_cast<fake *>(context);
        ++self->click_calls;
        self->click_budgets.push_back(timeout_ms);
        self->now_us += self->click_consumes_us;
        return self->click;
    }
    ports make_ports() {
        return ports{this, clock, remove_wifi, stop_keyboard, quiesce_workers, drain_clicks};
    }
    ports make_nested_ports() {
        return ports{this, clock, remove_wifi, stop_keyboard, quiesce_workers_nested, drain_clicks};
    }
};

struct c_fake {
    fake *outer = nullptr;
    std::atomic<int> cat_calls{0}, completion_calls{0};
    std::vector<std::uint32_t> cat_budgets, completion_budgets;
    bool cat_ack = true, completion_ack = true;
    std::uint64_t cat_consumes_us = 0, completion_consumes_us = 0;

    static std::uint64_t clock(void *context) {
        return static_cast<c_fake *>(context)->outer->now_us;
    }
    static bool quiesce_cat(void *context, std::uint32_t timeout_ms) {
        auto *self = static_cast<c_fake *>(context);
        ++self->cat_calls;
        self->cat_budgets.push_back(timeout_ms);
        self->outer->now_us += self->cat_consumes_us;
        return self->cat_ack;
    }
    static bool quiesce_completion(void *context, std::uint32_t timeout_ms) {
        auto *self = static_cast<c_fake *>(context);
        ++self->completion_calls;
        self->completion_budgets.push_back(timeout_ms);
        self->outer->now_us += self->completion_consumes_us;
        return self->completion_ack;
    }
    cyberdeck_deinit::ports make_ports() {
        return cyberdeck_deinit::ports{this, clock, quiesce_cat, quiesce_completion};
    }
};

void all_present(state &s) {
    s.wifi_present = true;
    s.keyboard_present = true;
    s.workers_present = true;
}

void test_ack_order_and_shared_budget() {
    fake f;
    f.wifi_consumes_us = 100000; /* 100 ms de 1000 */
    f.keyboard_consumes_us = 200000;
    auto p = f.make_ports();
    state s;
    all_present(s);
    const result_info r = cyberdeck_ui_failure::run(p, s, 1000);
    CHECK(r.outcome == verdict::ack && r.at == stage::none && r.cause == step::ack);
    CHECK(f.wifi_calls.load() == 1 && f.keyboard_calls.load() == 1 && f.workers_calls.load() == 1);
    CHECK(f.wifi_budgets[0] == 1000);
    CHECK(f.keyboard_budgets[0] == 900); /* saldo recalculado */
    CHECK(f.workers_budgets[0] == 700);
    CHECK(s.shutdown_sticky && s.wifi_acked && s.keyboard_acked && s.workers_acked);
    /* idempotente: nao repete estagios */
    CHECK(cyberdeck_ui_failure::run(p, s, 10).outcome == verdict::ack);
    CHECK(f.wifi_calls.load() == 1 && f.keyboard_calls.load() == 1 && f.workers_calls.load() == 1);
}

void test_stage_timeout_retains_and_retry_resumes() {
    fake f;
    f.wifi = step::timeout;
    auto p = f.make_ports();
    state s;
    all_present(s);
    result_info r = cyberdeck_ui_failure::run(p, s, 200);
    CHECK(r.outcome == verdict::timeout && r.at == stage::wifi_listener && r.cause == step::timeout);
    CHECK(f.wifi_calls.load() == 1 && f.keyboard_calls.load() == 0 && f.workers_calls.load() == 0);
    CHECK(s.shutdown_sticky && !s.wifi_acked);

    f.wifi = step::ack;
    f.wifi_consumes_us = 50000;
    f.keyboard = step::timeout;
    r = cyberdeck_ui_failure::run(p, s, 300); /* budget novo */
    CHECK(r.outcome == verdict::timeout && r.at == stage::keyboard);
    CHECK(f.wifi_calls.load() == 2 && s.wifi_acked && !s.keyboard_acked);

    f.keyboard = step::ack;
    f.workers = step::timeout;
    r = cyberdeck_ui_failure::run(p, s, 300);
    CHECK(r.outcome == verdict::timeout && r.at == stage::workers);
    CHECK(f.wifi_calls.load() == 2 && f.keyboard_calls.load() == 2 && !s.workers_acked);

    f.workers = step::ack;
    r = cyberdeck_ui_failure::run(p, s, 500);
    CHECK(r.outcome == verdict::ack);
    CHECK(f.wifi_calls.load() == 2 && f.keyboard_calls.load() == 2 && f.workers_calls.load() == 2);
}

void test_invalid_stage_and_absent_resources() {
    fake f;
    f.keyboard = step::invalid;
    auto p = f.make_ports();
    state s;
    all_present(s);
    result_info r = cyberdeck_ui_failure::run(p, s, 500);
    CHECK(r.outcome == verdict::invalid && r.at == stage::keyboard);
    CHECK(f.wifi_calls.load() == 1 && f.keyboard_calls.load() == 1 && f.workers_calls.load() == 0);
    CHECK(!s.keyboard_acked && !s.workers_acked);

    fake g;
    auto p2 = g.make_ports();
    state s2; /* nada inicializado */
    s2.wifi_present = false;
    s2.keyboard_present = false;
    s2.workers_present = false;
    r = cyberdeck_ui_failure::run(p2, s2, 100);
    CHECK(r.outcome == verdict::ack); /* nada a quiescer, sem ACK falso de recurso */
    CHECK(g.wifi_calls.load() == 0 && g.keyboard_calls.load() == 0 && g.workers_calls.load() == 0);
    CHECK(s2.shutdown_sticky);
}

void test_zero_and_backward_clock_fail_closed() {
    fake f;
    auto p = f.make_ports();
    state s;
    all_present(s);
    CHECK(cyberdeck_ui_failure::run(p, s, 0).outcome == verdict::timeout);
    CHECK(f.wifi_calls.load() == 0 && f.keyboard_calls.load() == 0 && f.workers_calls.load() == 0);

    fake b;
    auto p2 = b.make_ports();
    p2.now_us = [](void *context) -> std::uint64_t {
        auto *self = static_cast<fake *>(context);
        if (self->first_read) {
            self->first_read = false;
            return 1000000;
        }
        return 900000; /* regressivo */
    };
    state s2;
    all_present(s2);
    CHECK(cyberdeck_ui_failure::run(p2, s2, 100).outcome == verdict::timeout);
    CHECK(b.wifi_calls.load() == 0);
}

void test_concurrent_owner_returns_timeout_without_stages() {
    fake f;
    f.block_wifi = true;
    auto p = f.make_ports();
    state s;
    all_present(s);
    std::atomic<int> winner{-1};
    std::thread owner([&] { winner.store(static_cast<int>(cyberdeck_ui_failure::run(p, s, 1000).outcome)); });
    {
        std::unique_lock<std::mutex> lock(f.gate);
        f.gate_cv.wait(lock, [&] { return f.wifi_entered; });
    }
    const auto begin = std::chrono::steady_clock::now();
    const result_info loser = cyberdeck_ui_failure::run(p, s, 1000);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
    CHECK(loser.outcome == verdict::timeout);
    CHECK(elapsed <= 50);
    CHECK(f.wifi_calls.load() == 1); /* perdedor nao chama estagio */
    {
        std::lock_guard<std::mutex> lock(f.gate);
        f.wifi_release = true;
    }
    f.gate_cv.notify_all();
    owner.join();
    CHECK(winner.load() == static_cast<int>(verdict::ack));
}

void test_invalid_ports_leave_state_untouched() {
    state s;
    all_present(s);
    ports empty;
    CHECK(cyberdeck_ui_failure::run(empty, s, 100).outcome == verdict::invalid);
    CHECK(!s.shutdown_sticky);
}

void test_invalid_ports_cause_is_typed_and_retry_succeeds() {
    state s;
    all_present(s);
    ports empty;
    const result_info invalid = cyberdeck_ui_failure::run(empty, s, 100);
    CHECK(invalid.outcome == verdict::invalid);
    CHECK(invalid.cause == step::invalid); /* nao pode reportar causa ack sem ACK */
    CHECK(!s.shutdown_sticky);
    fake f;
    auto p = f.make_ports();
    const result_info retry = cyberdeck_ui_failure::run(p, s, 100);
    CHECK(retry.outcome == verdict::ack); /* estado intocado permite retry */
    CHECK(f.wifi_calls.load() == 1 && f.keyboard_calls.load() == 1 && f.workers_calls.load() == 1);
}

void test_budget_cap_and_deadline_overflow() {
    fake f;
    auto p = f.make_ports();
    state s;
    all_present(s);
    CHECK(cyberdeck_ui_failure::run(p, s, 1000000).outcome == verdict::ack);
    CHECK(f.wifi_budgets[0] == 600000); /* cap defensivo, sem overflow */

    fake g;
    g.now_us = UINT64_MAX - 500;
    auto p2 = g.make_ports();
    state s2;
    all_present(s2);
    CHECK(cyberdeck_ui_failure::run(p2, s2, 1000).outcome == verdict::ack);
    CHECK(g.wifi_budgets[0] == 1); /* 500us restantes -> 1ms; deadline saturado */
}

void test_total_budget_and_zero_remaining_skips_next_stage() {
    fake f;
    f.wifi_consumes_us = 100000;
    f.keyboard_consumes_us = 200000;
    f.workers_consumes_us = 300000;
    auto p = f.make_ports();
    state s;
    all_present(s);
    const std::uint64_t start = f.now_us;
    CHECK(cyberdeck_ui_failure::run(p, s, 1000).outcome == verdict::ack);
    CHECK(f.now_us - start == 600000);
    CHECK(f.wifi_budgets[0] == 1000 && f.keyboard_budgets[0] == 900 && f.workers_budgets[0] == 700);

    fake g;
    g.wifi_consumes_us = 100000;
    auto p2 = g.make_ports();
    state s2;
    all_present(s2);
    const result_info r = cyberdeck_ui_failure::run(p2, s2, 100);
    CHECK(r.outcome == verdict::timeout && r.at == stage::keyboard && r.cause == step::timeout);
    CHECK(g.wifi_calls.load() == 1 && g.keyboard_calls.load() == 0 && g.workers_calls.load() == 0);
}

void test_partial_presence_skips_absent_without_false_proof() {
    fake f;
    auto p = f.make_ports();
    state s;
    s.wifi_present = false;
    s.keyboard_present = true;
    s.workers_present = true;
    CHECK(cyberdeck_ui_failure::run(p, s, 500).outcome == verdict::ack);
    CHECK(f.wifi_calls.load() == 0 && f.keyboard_calls.load() == 1 && f.workers_calls.load() == 1);
    CHECK(!s.wifi_acked && s.keyboard_acked && s.workers_acked);

    fake g;
    auto p2 = g.make_ports();
    state s2;
    s2.wifi_present = true;
    s2.keyboard_present = false;
    s2.workers_present = true;
    CHECK(cyberdeck_ui_failure::run(p2, s2, 500).outcome == verdict::ack);
    CHECK(g.wifi_calls.load() == 1 && g.keyboard_calls.load() == 0 && g.workers_calls.load() == 1);
    CHECK(s2.wifi_acked && !s2.keyboard_acked && s2.workers_acked);

    fake h;
    auto p3 = h.make_ports();
    state s3;
    s3.wifi_present = true;
    s3.keyboard_present = true;
    s3.workers_present = false;
    CHECK(cyberdeck_ui_failure::run(p3, s3, 500).outcome == verdict::ack);
    CHECK(h.wifi_calls.load() == 1 && h.keyboard_calls.load() == 1 && h.workers_calls.load() == 0);
    CHECK(s3.wifi_acked && s3.keyboard_acked && !s3.workers_acked);
}

void test_reentrant_stage_callback_fails_closed() {
    fake f;
    auto p = f.make_ports();
    state s;
    all_present(s);
    f.nested_ports = &p;
    f.nested_state = &s;
    f.reenter_wifi = true;
    const result_info r = cyberdeck_ui_failure::run(p, s, 500);
    CHECK(r.outcome == verdict::ack);
    CHECK(f.reentrant_outcome == static_cast<int>(verdict::timeout));
    CHECK(f.wifi_calls.load() == 1 && f.keyboard_calls.load() == 1 && f.workers_calls.load() == 1);
}

void test_invalid_stage_retains_and_retry_succeeds() {
    fake f;
    f.wifi = step::invalid;
    auto p = f.make_ports();
    state s;
    all_present(s);
    result_info r = cyberdeck_ui_failure::run(p, s, 500);
    CHECK(r.outcome == verdict::invalid && r.at == stage::wifi_listener && r.cause == step::invalid);
    CHECK(f.wifi_calls.load() == 1 && f.keyboard_calls.load() == 0 && f.workers_calls.load() == 0);
    CHECK(s.shutdown_sticky && !s.wifi_acked);
    f.wifi = step::ack;
    r = cyberdeck_ui_failure::run(p, s, 500);
    CHECK(r.outcome == verdict::ack);
    CHECK(f.wifi_calls.load() == 2 && f.keyboard_calls.load() == 1 && f.workers_calls.load() == 1);

    fake g;
    g.keyboard = step::invalid;
    auto p2 = g.make_ports();
    state s2;
    all_present(s2);
    r = cyberdeck_ui_failure::run(p2, s2, 500);
    CHECK(r.outcome == verdict::invalid && r.at == stage::keyboard && r.cause == step::invalid);
    CHECK(s2.wifi_acked && !s2.keyboard_acked && !s2.workers_acked);
    g.keyboard = step::ack;
    r = cyberdeck_ui_failure::run(p2, s2, 500);
    CHECK(r.outcome == verdict::ack);
    CHECK(g.wifi_calls.load() == 1 && g.keyboard_calls.load() == 2 && g.workers_calls.load() == 1);

    fake h;
    h.workers = step::invalid;
    auto p3 = h.make_ports();
    state s3;
    all_present(s3);
    r = cyberdeck_ui_failure::run(p3, s3, 500);
    CHECK(r.outcome == verdict::invalid && r.at == stage::workers && r.cause == step::invalid);
    CHECK(s3.wifi_acked && s3.keyboard_acked && !s3.workers_acked);
    h.workers = step::ack;
    r = cyberdeck_ui_failure::run(p3, s3, 500);
    CHECK(r.outcome == verdict::ack);
    CHECK(h.wifi_calls.load() == 1 && h.keyboard_calls.load() == 1 && h.workers_calls.load() == 2);
}

void test_nested_c_timeout_shares_global_budget_and_retries_only_c() {
    fake f;
    c_fake c;
    c.outer = &f;
    f.c_ports = c.make_ports();
    auto p = f.make_nested_ports();
    state s;
    all_present(s);
    c.cat_ack = false;
    result_info r = cyberdeck_ui_failure::run(p, s, 1000);
    CHECK(r.outcome == verdict::timeout && r.at == stage::workers && r.cause == step::timeout);
    CHECK(f.wifi_calls.load() == 1 && f.keyboard_calls.load() == 1);
    CHECK(c.cat_calls.load() == 1 && c.completion_calls.load() == 0);
    CHECK(s.wifi_acked && s.keyboard_acked && !s.workers_acked);
    CHECK(c.cat_budgets[0] == 1000);

    c.cat_ack = true;
    c.cat_consumes_us = 300000;
    c.completion_ack = false;
    r = cyberdeck_ui_failure::run(p, s, 800);
    CHECK(r.outcome == verdict::timeout && r.at == stage::workers);
    CHECK(f.wifi_calls.load() == 1 && f.keyboard_calls.load() == 1);
    CHECK(c.cat_calls.load() == 2 && c.completion_calls.load() == 1);
    CHECK(c.cat_budgets[1] == 800 && c.completion_budgets[0] == 500);

    c.completion_ack = true;
    r = cyberdeck_ui_failure::run(p, s, 200);
    CHECK(r.outcome == verdict::ack);
    CHECK(c.cat_calls.load() == 2 && c.completion_calls.load() == 2);
    CHECK(f.wifi_calls.load() == 1 && f.keyboard_calls.load() == 1);
}

} // namespace

int main() {
    test_ack_order_and_shared_budget();
    test_stage_timeout_retains_and_retry_resumes();
    test_invalid_stage_and_absent_resources();
    test_zero_and_backward_clock_fail_closed();
    test_concurrent_owner_returns_timeout_without_stages();
    test_invalid_ports_leave_state_untouched();
    test_invalid_ports_cause_is_typed_and_retry_succeeds();
    test_budget_cap_and_deadline_overflow();
    test_total_budget_and_zero_remaining_skips_next_stage();
    test_partial_presence_skips_absent_without_false_proof();
    test_reentrant_stage_callback_fails_closed();
    test_invalid_stage_retains_and_retry_succeeds();
    test_nested_c_timeout_shares_global_budget_and_retries_only_c();
    std::printf("%s: ui failure ack coordinator (%d checks, %d failures)\n", failures == 0 ? "PASS" : "FAIL", checks,
                failures);
    return failures == 0 ? 0 : 1;
}
