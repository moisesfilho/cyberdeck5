#include "apps/runtime/cyberdeck_deinit_coordinator.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

using cyberdeck_deinit::ports;
using cyberdeck_deinit::result;
using cyberdeck_deinit::state;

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

struct fake {
    std::uint64_t now_us = 1000000;
    std::vector<std::uint32_t> cat_budgets;
    std::vector<std::uint32_t> completion_budgets;
    bool cat_ok = true;
    bool completion_ok = true;
    std::uint64_t cat_consumes_us = 0;
    std::uint64_t completion_consumes_us = 0;
    int cat_calls = 0;
    int completion_calls = 0;
    bool first_read = true;

    static std::uint64_t clock(void *context) {
        return static_cast<fake *>(context)->now_us;
    }
    static bool quiesce_cat(void *context, std::uint32_t timeout_ms) {
        auto *self = static_cast<fake *>(context);
        ++self->cat_calls;
        self->cat_budgets.push_back(timeout_ms);
        self->now_us += self->cat_consumes_us;
        return self->cat_ok;
    }
    static bool quiesce_completion(void *context, std::uint32_t timeout_ms) {
        auto *self = static_cast<fake *>(context);
        ++self->completion_calls;
        self->completion_budgets.push_back(timeout_ms);
        self->now_us += self->completion_consumes_us;
        return self->completion_ok;
    }
    ports make_ports() {
        return ports{this, clock, quiesce_cat, quiesce_completion};
    }
};

void test_both_ack_share_one_budget() {
    fake f;
    f.cat_consumes_us = 120000; /* 120 ms dos 500 */
    auto p = f.make_ports();
    state s;
    CHECK(cyberdeck_deinit::quiesce(p, s, 500) == result::ack);
    CHECK(f.cat_calls == 1 && f.completion_calls == 1);
    CHECK(f.cat_budgets.size() == 1 && f.cat_budgets[0] == 500);
    CHECK(f.completion_budgets.size() == 1 && f.completion_budgets[0] == 380); /* mesmo budget */
    CHECK(s.shutdown_sticky && s.cat_quiesced && s.completion_quiesced);
    /* Idempotente: novo ACK sem tocar nas portas. */
    CHECK(cyberdeck_deinit::quiesce(p, s, 10) == result::ack);
    CHECK(f.cat_calls == 1 && f.completion_calls == 1);
}

void test_cat_timeout_retains_and_retry_resumes() {
    fake f;
    f.cat_ok = false;
    auto p = f.make_ports();
    state s;
    CHECK(cyberdeck_deinit::quiesce(p, s, 200) == result::timeout);
    CHECK(f.cat_calls == 1 && f.cat_budgets[0] == 200);
    CHECK(f.completion_calls == 0); /* nao avanca sem ACK do cat */
    CHECK(s.shutdown_sticky && !s.cat_quiesced && !s.completion_quiesced);

    f.cat_ok = true;
    f.cat_consumes_us = 50000;
    CHECK(cyberdeck_deinit::quiesce(p, s, 300) == result::ack); /* budget NOVO */
    CHECK(f.cat_calls == 2 && f.cat_budgets[1] == 300);
    CHECK(f.completion_calls == 1 && f.completion_budgets[0] == 250);
    CHECK(s.cat_quiesced && s.completion_quiesced);
}

void test_completion_timeout_does_not_repeat_cat() {
    fake f;
    f.cat_consumes_us = 80000;
    f.completion_ok = false;
    auto p = f.make_ports();
    state s;
    CHECK(cyberdeck_deinit::quiesce(p, s, 400) == result::timeout);
    CHECK(f.cat_calls == 1 && s.cat_quiesced);
    CHECK(f.completion_calls == 1 && f.completion_budgets[0] == 320);

    f.completion_ok = true;
    CHECK(cyberdeck_deinit::quiesce(p, s, 100) == result::ack);
    CHECK(f.cat_calls == 1); /* prova: cat nao repete */
    CHECK(f.completion_calls == 2 && f.completion_budgets[1] == 100);
    CHECK(s.completion_quiesced);
}

void test_zero_budget_and_zero_remaining_fail_closed() {
    fake f;
    auto p = f.make_ports();
    state s;
    CHECK(cyberdeck_deinit::quiesce(p, s, 0) == result::timeout);
    CHECK(f.cat_calls == 0 && f.completion_calls == 0);
    CHECK(s.shutdown_sticky); /* sticky mesmo sem chamar worker */
    CHECK(!s.cat_quiesced);

    fake g;
    g.cat_consumes_us = 400000; /* consome o budget inteiro */
    auto p2 = g.make_ports();
    state s2;
    CHECK(cyberdeck_deinit::quiesce(p2, s2, 400) == result::timeout);
    CHECK(g.cat_calls == 1 && g.completion_calls == 0); /* saldo zero: nao chama */
    CHECK(s2.cat_quiesced && !s2.completion_quiesced);
    CHECK(cyberdeck_deinit::quiesce(p2, s2, 50) == result::ack);
    CHECK(g.cat_calls == 1 && g.completion_calls == 1 && g.completion_budgets[0] == 50);
}

void test_backwards_clock_is_fail_closed() {
    fake f;
    auto p = f.make_ports();
    state s;
    /* Primeira leitura (inicio) = 1 s; leituras seguintes voltam no tempo. */
    p.now_us = [](void *context) -> std::uint64_t {
        auto *self = static_cast<fake *>(context);
        if (self->first_read) {
            self->first_read = false;
            return 1000000;
        }
        return 900000;
    };
    CHECK(cyberdeck_deinit::quiesce(p, s, 100) == result::timeout);
    CHECK(f.cat_calls == 0 && f.completion_calls == 0); /* nunca chama worker */
    CHECK(s.shutdown_sticky);
}

void test_invalid_ports_leave_state_untouched() {
    state s;
    ports empty;
    CHECK(cyberdeck_deinit::quiesce(empty, s, 100) == result::invalid);
    CHECK(!s.shutdown_sticky && !s.cat_quiesced && !s.completion_quiesced);

    fake f;
    auto no_cat = f.make_ports();
    no_cat.quiesce_cat = nullptr;
    CHECK(cyberdeck_deinit::quiesce(no_cat, s, 100) == result::invalid);
    CHECK(!s.shutdown_sticky);
    CHECK(f.cat_calls == 0 && f.completion_calls == 0);
}

} // namespace

struct concurrent_fake {
    std::atomic<std::uint64_t> now_us{1000000};
    std::atomic<int> cat_calls{0};
    std::atomic<int> completion_calls{0};
    std::mutex gate;
    std::condition_variable gate_cv;
    int cat_entered = 0;

    static std::uint64_t clock(void *context) {
        return static_cast<concurrent_fake *>(context)->now_us.load();
    }
    static bool quiesce_cat(void *context, std::uint32_t) {
        auto *self = static_cast<concurrent_fake *>(context);
        ++self->cat_calls;
        std::unique_lock<std::mutex> lock(self->gate);
        ++self->cat_entered;
        self->gate_cv.notify_all();
        /* Bounded: a serialized/mutex fix lets only one thread enter the cat
         * port; it must not deadlock waiting forever for a second. */
        self->gate_cv.wait_for(lock, std::chrono::milliseconds(100), [&] { return self->cat_entered == 2; });
        return true;
    }
    static bool quiesce_completion(void *context, std::uint32_t) {
        ++static_cast<concurrent_fake *>(context)->completion_calls;
        return true;
    }
    ports make_ports() {
        return ports{this, clock, quiesce_cat, quiesce_completion};
    }
};

/* C: o coordenador e um helper puro sem mutex; duas chamadas concorrentes
 * podem ambas passar pelo check de completion e chamar os workers duas vezes,
 * alem de corromper o state (TSan).  Se o contrato for single-owner, deve ser
 * documentado/lockeado; o teste exige um ACK/uma chamada por worker. */
void test_concurrent_calls_do_not_duplicate_workers() {
    concurrent_fake f;
    auto p = f.make_ports();
    state s;
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    int entered = 0;
    std::atomic<int> acks{0};
    std::atomic<int> timeouts{0};
    auto run = [&] {
        {
            std::unique_lock<std::mutex> lock(gate_mutex);
            ++entered;
            gate_cv.notify_all();
            gate_cv.wait(lock, [&] { return entered == 2; });
        }
        const result rc = cyberdeck_deinit::quiesce(p, s, 100);
        if (rc == result::ack)
            ++acks;
        else if (rc == result::timeout)
            ++timeouts;
    };
    std::thread first(run);
    std::thread second(run);
    first.join();
    second.join();
    CHECK(f.cat_calls.load() == 1);        /* ownership: no duplicate cat */
    CHECK(f.completion_calls.load() == 1); /* ownership: no duplicate completion */
    CHECK(acks.load() == 1);               /* owner ACK */
    CHECK(timeouts.load() == 1);           /* loser fail-closed, typed timeout */
    /* After the owner ACK, retry is idempotent and does not touch workers. */
    CHECK(cyberdeck_deinit::quiesce(p, s, 100) == result::ack);
    CHECK(f.cat_calls.load() == 1);
    CHECK(f.completion_calls.load() == 1);
}

/* C: dono exclusivo com cat bloqueado por barreira — o concorrente nao pode
 * chamar worker nem publicar ACK duplicado; saldo esgotado => timeout. */
struct blocking_fake {
    std::atomic<std::uint64_t> now_us{1000000};
    std::atomic<int> cat_calls{0};
    std::atomic<int> completion_calls{0};
    int cat_budget{-1};
    int completion_budget{-1};
    std::mutex gate;
    std::condition_variable gate_cv;
    bool cat_entered = false;
    bool cat_release = false;

    static std::uint64_t clock(void *context) {
        return static_cast<blocking_fake *>(context)->now_us.load();
    }
    static bool quiesce_cat(void *context, std::uint32_t timeout_ms) {
        auto *self = static_cast<blocking_fake *>(context);
        ++self->cat_calls;
        self->cat_budget = static_cast<int>(timeout_ms);
        std::unique_lock<std::mutex> lock(self->gate);
        self->cat_entered = true;
        self->gate_cv.notify_all();
        self->gate_cv.wait(lock, [self] { return self->cat_release; });
        return true;
    }
    static bool quiesce_completion(void *context, std::uint32_t timeout_ms) {
        auto *self = static_cast<blocking_fake *>(context);
        ++self->completion_calls;
        self->completion_budget = static_cast<int>(timeout_ms);
        return true;
    }
    ports make_ports() {
        return ports{this, clock, quiesce_cat, quiesce_completion};
    }
    void wait_cat_entered() {
        std::unique_lock<std::mutex> lock(gate);
        gate_cv.wait(lock, [this] { return cat_entered; });
    }
    int fake_completion_calls() const {
        return completion_calls.load();
    }
    void release_cat() {
        {
            std::lock_guard<std::mutex> lock(gate);
            cat_release = true;
        }
        gate_cv.notify_all();
    }
};

void test_concurrent_owner_blocks_duplicates_and_acks_after_winner() {
    blocking_fake f;
    auto p = f.make_ports();
    state s;
    std::atomic<int> winner_rc{-1};
    std::thread winner([&] { winner_rc.store(static_cast<int>(cyberdeck_deinit::quiesce(p, s, 400))); });
    f.wait_cat_entered();
    const int cat_during = f.cat_calls.load();
    /* Concorrente: fail-closed IMEDIATO (sem spin/deadline/prova). */
    const auto begin = std::chrono::steady_clock::now();
    const result loser = cyberdeck_deinit::quiesce(p, s, 400);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin).count();
    CHECK(loser == result::timeout);
    CHECK(elapsed < 20000);                  /* imediato, nao bounded por spin/budget */
    CHECK(f.cat_calls.load() == cat_during); /* nenhum worker duplicado */
    CHECK(f.fake_completion_calls() == 0);
    f.release_cat();
    winner.join();
    CHECK(winner_rc.load() == static_cast<int>(result::ack)); /* dono conclui */
    CHECK(f.cat_calls.load() == 1);
    CHECK(f.fake_completion_calls() == 1);
    /* Retry apos o dono: idempotente, sem repetir workers. */
    CHECK(cyberdeck_deinit::quiesce(p, s, 100) == result::ack);
    CHECK(f.cat_calls.load() == 1);
    CHECK(f.fake_completion_calls() == 1);
}

void test_contender_times_out_when_budget_expires_then_retry_completes() {
    blocking_fake f;
    auto p = f.make_ports();
    state s;
    std::atomic<int> winner_rc{-1};
    std::thread winner([&] { winner_rc.store(static_cast<int>(cyberdeck_deinit::quiesce(p, s, 50))); });
    f.wait_cat_entered();
    f.now_us.fetch_add(500000); /* 500 ms: o saldo do concorrente expira */
    const result loser = cyberdeck_deinit::quiesce(p, s, 100);
    CHECK(loser == result::timeout); /* fail-closed, sem worker duplicado */
    CHECK(f.cat_calls.load() == 1);
    f.release_cat();
    winner.join();
    /* O dono tambem expirou o saldo do completion (relogio avancado). */
    CHECK(winner_rc.load() == static_cast<int>(result::timeout));
    CHECK(f.fake_completion_calls() == 0);
    f.now_us.fetch_add(1000000);
    CHECK(cyberdeck_deinit::quiesce(p, s, 1000) == result::ack); /* retry com budget novo */
    CHECK(f.cat_calls.load() == 1);                              /* cat provado: nao repete */
    CHECK(f.fake_completion_calls() == 1);
}

/* C: frozen clock (now == start, not backwards) must not let the 400M-spin
 * fallback run for minutes; the loser has a bounded wall budget and no worker
 * may run.  A safe default (immediate timeout/yield/real-time fallback) is
 * required; a spin cap alone is not a time deadline. */
void test_frozen_clock_contender_returns_timely() {
    blocking_fake f;
    auto p = f.make_ports();
    state s;
    std::atomic<int> winner_rc{-1};
    std::thread winner([&] { winner_rc.store(static_cast<int>(cyberdeck_deinit::quiesce(p, s, 1000))); });
    f.wait_cat_entered();
    const auto begin = std::chrono::steady_clock::now();
    const result loser = cyberdeck_deinit::quiesce(p, s, 20);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
    CHECK(loser == result::timeout);
    CHECK(elapsed <= 100);                 /* same wall budget + scheduler margin, not spin cap */
    CHECK(f.cat_calls.load() == 1);        /* no duplicate worker */
    CHECK(f.fake_completion_calls() == 0); /* loser never reached completion */
    f.release_cat();
    winner.join();
    CHECK(winner_rc.load() == static_cast<int>(result::ack));
}

int main() {
    test_both_ack_share_one_budget();
    test_cat_timeout_retains_and_retry_resumes();
    test_completion_timeout_does_not_repeat_cat();
    test_zero_budget_and_zero_remaining_fail_closed();
    test_backwards_clock_is_fail_closed();
    test_invalid_ports_leave_state_untouched();
    test_concurrent_calls_do_not_duplicate_workers();
    test_concurrent_owner_blocks_duplicates_and_acks_after_winner();
    test_contender_times_out_when_budget_expires_then_retry_completes();
    test_frozen_clock_contender_returns_timely();
    std::printf("%s: deinit coordinator (%d checks, %d failures)\n", failures == 0 ? "PASS" : "FAIL", checks, failures);
    return failures == 0 ? 0 : 1;
}
