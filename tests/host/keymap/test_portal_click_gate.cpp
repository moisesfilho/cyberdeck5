/* Slice BOUNDED (NEG-CLICK-DRAIN-DEADLINE-03/04/17/20): o hook existe apenas
 * neste TU de teste - a macro nunca e definida em producao/ESP - e permite
 * segurar `mutex_` de forma deterministica para provar que as leituras de
 * contador nao esperam o mutex do gate. */
#define CYBERDECK_PORTAL_CLICK_GATE_HOST_LOCK_HOOK 1
#include "apps/portal/cyberdeck_portal_click_gate.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

namespace {
using cyberdeck_portal::click_gate::gate;

int failures = 0;
#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

namespace bounded_reads {

constexpr auto k_wait_budget = std::chrono::milliseconds(1000);

template <typename Predicate> bool wait_until(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + k_wait_budget;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

/* Retem `mutex_` do gate ate `notify_release()`: contenda deterministica. */
struct mutex_holder {
    gate *target{nullptr};
    std::mutex mutex;
    std::condition_variable cv;
    bool held{false};
    bool release{false};

    void run() {
        target->host_hold_mutex_for_test([this] {
            std::unique_lock<std::mutex> lock(mutex);
            held = true;
            cv.notify_all();
            cv.wait(lock, [this] { return release; });
        });
    }

    void wait_held() {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [this] { return held; });
    }

    void notify_release() {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
        cv.notify_all();
    }
};

/* NEG-CLICK-DRAIN-DEADLINE-03/04: com o mutex retido por outro thread, as
 * leituras respondem dentro de um budget de wall time.  Se elas tomassem o
 * mutex, este caso nunca terminaria (e o drain estouraria o deadline). */
void test_counter_reads_are_bounded_while_mutex_held() {
    gate fence;
    const auto first = fence.schedule();
    const auto second = fence.schedule();
    CHECK(first != 0 && second != 0);
    CHECK(fence.enter(first));
    CHECK(fence.in_flight() == 1);
    CHECK(fence.active_tickets() == 2);
    CHECK(fence.pending_jobs() == 0);

    mutex_holder holder;
    holder.target = &fence;
    std::thread holder_thread([&holder] { holder.run(); });
    holder.wait_held();

    constexpr int k_reads = 2000;
    std::atomic<bool> done{false};
    std::atomic<bool> values_ok{true};
    std::thread reader([&] {
        for (int i = 0; i < k_reads; ++i) {
            if (fence.in_flight() != 1 || fence.active_tickets() != 2)
                values_ok.store(false, std::memory_order_relaxed);
        }
        done.store(true, std::memory_order_release);
    });
    const bool bounded = wait_until([&] { return done.load(std::memory_order_acquire); });
    CHECK(bounded);
    holder.notify_release();
    holder_thread.join();
    reader.join(); /* sem hang: o release acima libera qualquer leitura bloqueada */
    CHECK(values_ok.load());
    CHECK(fence.in_flight() == 1);
    CHECK(fence.active_tickets() == 2);
    fence.exit();
    fence.cancel(first);
    fence.cancel(second);
    CHECK(fence.in_flight() == 0);
    CHECK(fence.active_tickets() == 0);
}

/* NEG-CLICK-DRAIN-DEADLINE-16 (observacao): ticket reservado sem job mantem
 * `active_tickets()` != 0 com `in_flight()==0` e `pending_jobs()==0`; o drain
 * so faz ACK com os tres em zero, entao active-only nunca vira ACK. */
void test_active_ticket_alone_is_visible_without_job() {
    gate fence;
    const auto ticket = fence.schedule();
    CHECK(ticket != 0);
    CHECK(fence.active_tickets() != 0);
    CHECK(fence.in_flight() == 0);
    CHECK(fence.pending_jobs() == 0);
    fence.cancel(ticket);
    CHECK(fence.active_tickets() == 0);
}

/* NEG-CLICK-DRAIN-DEADLINE-17 + invariante do contador: `enter` publica o
 * claim ANTES da decisao final.  Enquanto ele espera o mutex, um leitor bounded
 * ja observa o envio em voo (nunca 0); se a decisao nega (fence publicado no
 * meio), o claim e desfeito e o contador volta exatamente a 0.  O observador
 * roda em thread propria para que uma implementacao bloqueante falhe o CHECK
 * em vez de travar o processo. */
void test_enter_publishes_claim_before_fenced_decision() {
    gate fence;
    const auto ticket = fence.schedule();
    CHECK(ticket != 0);

    mutex_holder holder;
    holder.target = &fence;
    std::thread holder_thread([&holder] { holder.run(); });
    holder.wait_held();

    std::atomic<int> entered{-1};
    std::thread entrant([&] { entered.store(fence.enter(ticket) ? 1 : 0); });
    std::atomic<int> observed{0}; /* 0 = sem resultado, 1 = viu 1, 2 = expirou */
    std::thread observer([&] {
        const auto deadline = std::chrono::steady_clock::now() + k_wait_budget / 2;
        while (std::chrono::steady_clock::now() < deadline) {
            if (fence.in_flight() == 1) {
                observed.store(1);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        observed.store(2);
    });
    const bool finished = wait_until([&] { return observed.load() != 0; });
    CHECK(finished);
    CHECK(observed.load() == 1);
    fence.fence_nowait(); /* fence publicado com o enter ainda indeciso */
    holder.notify_release();
    holder_thread.join();
    entrant.join();
    observer.join();
    CHECK(entered.load() == 0);
    CHECK(fence.in_flight() == 0);
    CHECK(fence.schedule() == 0);
    CHECK(fence.last_schedule_error() == gate::schedule_error::fenced);
}

/* Stop NORMAL (pausa reversivel): uma entrada ja recusada nao publica claim
 * transitorio, entao o `in_flight()==0` do stop/quiesce nunca ve um envio que
 * nao vai acontecer (sem falso "nao limpo").  O pre-check e 0-wait: o entrant
 * nem espera o mutex retido pelo holder. */
void test_paused_enter_publishes_no_claim() {
    gate fence;
    const auto ticket = fence.schedule();
    CHECK(ticket != 0);
    fence.pause();

    mutex_holder holder;
    holder.target = &fence;
    std::thread holder_thread([&holder] { holder.run(); });
    holder.wait_held();

    std::atomic<int> entered{-1};
    std::thread entrant([&] { entered.store(fence.enter(ticket) ? 1 : 0); });
    const bool finished = wait_until([&] { return entered.load() != -1; });
    CHECK(finished);
    CHECK(entered.load() == 0);
    /* Leitura em thread propria: um getter bloqueante falha o CHECK em vez de
     * travar o processo (mesmo padrao do caso bounded). */
    std::atomic<int> observed_claim{-1};
    std::thread claim_reader([&] { observed_claim.store(static_cast<int>(fence.in_flight())); });
    const bool read_finished = wait_until([&] { return observed_claim.load() != -1; });
    CHECK(read_finished);
    CHECK(observed_claim.load() == 0);
    holder.notify_release();
    holder_thread.join();
    claim_reader.join();
    entrant.join();
    CHECK(fence.active_tickets() == 1); /* ticket preservado: nada cancelado */
    CHECK(fence.schedule() == 0);
    CHECK(fence.last_schedule_error() == gate::schedule_error::paused);
}

/* Defeito corrigido (TSan real, tester 17:52): `last_schedule_error()` lia o
 * erro sob o mutex enquanto `schedule` o publica FORA do mutex no pre-check
 * 0-wait — data race e espera de mutex no caminho com display lock.  Agora o
 * erro e atomico: escritor (schedule/cancel) e leitor (getter) concorrentes
 * devem ser race-free (gate do TSan) e o valor observado tem de ser sempre um
 * `schedule_error` valido, com a semantica externa preservada. */
void test_last_schedule_error_is_lock_free_and_consistent() {
    gate fence;
    CHECK(fence.last_schedule_error() == gate::schedule_error::none); /* default */
    const auto first = fence.schedule();
    CHECK(first != 0);
    CHECK(fence.last_schedule_error() == gate::schedule_error::none); /* sucesso */
    fence.cancel(first);

    std::atomic<bool> stop{false};
    std::atomic<int> invalid_values{0};
    std::atomic<int> reads{0};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_acquire)) {
            switch (fence.last_schedule_error()) {
            case gate::schedule_error::none:
            case gate::schedule_error::fenced:
            case gate::schedule_error::paused:
            case gate::schedule_error::backpressure:
                break;
            default:
                invalid_values.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    });
    /* Escritor concorrente: cada rodada esgota o cap (stores `none`), tenta mais
     * um (store `backpressure`) e devolve os tickets. */
    constexpr int k_rounds = 200;
    for (int round = 0; round < k_rounds; ++round) {
        std::uint32_t held[gate::k_max_tickets]{};
        for (auto &slot : held)
            slot = fence.schedule();
        const std::uint32_t overflow = fence.schedule();
        CHECK(overflow == 0);
        CHECK(fence.last_schedule_error() == gate::schedule_error::backpressure);
        for (const auto slot : held)
            fence.cancel(slot);
    }
    /* O leitor roda em paralelo com as rodadas do escritor: espera ele observar
     * o valor pelo menos uma vez antes de encerrar (sem corrida de shutdown). */
    const bool reader_ran = wait_until([&] { return reads.load() > 0; });
    CHECK(reader_ran);
    stop.store(true, std::memory_order_release);
    reader.join();
    CHECK(reads.load() > 0);
    CHECK(invalid_values.load() == 0);
}

} // namespace bounded_reads

struct wait_state {
    std::mutex mutex;
    std::condition_variable cv;
    int signals = 0;
    bool released = false;
    static wait_state *self(void *context) {
        return static_cast<wait_state *>(context);
    }
    static void signal(void *context) {
        auto *state = self(context);
        std::lock_guard<std::mutex> lock(state->mutex);
        ++state->signals;
        state->released = true;
        state->cv.notify_all();
    }
    static bool wait(void *context, std::uint32_t timeout_ms) {
        auto *state = self(context);
        std::unique_lock<std::mutex> lock(state->mutex);
        return state->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [state] { return state->released; });
    }
};

void test_schedule_and_cap_without_fence() {
    gate fence;
    std::uint32_t tickets[gate::k_max_tickets]{};
    for (auto &ticket : tickets) {
        ticket = fence.schedule();
        CHECK(ticket != 0);
    }
    CHECK(fence.schedule() == 0);
    CHECK(fence.last_schedule_error() == gate::schedule_error::backpressure);
    for (const auto ticket : tickets)
        CHECK(fence.enter(ticket));
    for (std::size_t i = 0; i < gate::k_max_tickets; ++i)
        fence.exit();
    CHECK(fence.in_flight() == 0);
    /* cancel libera o slot sem envio */
    for (const auto ticket : tickets)
        fence.cancel(ticket);
    CHECK(fence.active_tickets() == 0);
}

void test_enter_rechecks_fence_and_stale_ticket() {
    gate fence;
    const auto ticket = fence.schedule();
    CHECK(ticket != 0);
    fence.arm(0); /* publica fenced imediatamente */
    CHECK(fence.fenced());
    CHECK(!fence.enter(ticket));
    gate stale;
    const auto second = stale.schedule();
    stale.invalidate(second);
    CHECK(!stale.enter(second));
    const auto third = stale.schedule();
    stale.invalidate_all();
    CHECK(!stale.enter(third));
}

void test_arm_waits_in_flight_without_lock_and_timeout_is_sticky() {
    wait_state state;
    cyberdeck_portal::click_gate::wait_ops ops{&state, wait_state::wait, wait_state::signal};
    gate fence(ops);
    const auto ticket = fence.schedule();
    CHECK(fence.enter(ticket));
    std::atomic<int> result{99};
    std::thread armer([&] { result.store(static_cast<int>(fence.arm(2000))); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(fence.fenced()); /* arm publica fenced antes de esperar */
    fence.exit();          /* signal must be produced by exit, not by the test */
    armer.join();
    CHECK(result.load() == static_cast<int>(gate::arm_result::drained));

    gate timeout_gate;
    const auto pending = timeout_gate.schedule();
    CHECK(timeout_gate.enter(pending));
    CHECK(timeout_gate.arm(0) == gate::arm_result::timeout);
    CHECK(timeout_gate.timed_out());
    timeout_gate.exit();
    /* Sticky: continua negando schedule/enter. */
    CHECK(timeout_gate.schedule() == 0);
    CHECK(timeout_gate.last_schedule_error() == gate::schedule_error::fenced);
    CHECK(!timeout_gate.enter(pending));
}

/* A0: `fence_nowait` must publish the sticky fence WITHOUT the gate mutex while
 * other threads contend that mutex through schedule/enter/exit/paused.  The
 * start barrier keeps the scenario deterministic and the assertions are
 * semantic (no timing): after the lock-free publication every new schedule is
 * fenced and arm stays fail-closed.  Non-blocking arm is additionally pinned
 * structurally by the tester A0 contract (try_to_lock). */
void test_fence_nowait_under_mutex_contention() {
    gate fence;
    std::atomic<bool> start{false};
    std::atomic<bool> stop{false};
    auto worker = [&] {
        while (!start.load(std::memory_order_acquire)) {
        }
        while (!stop.load(std::memory_order_acquire)) {
            const auto ticket = fence.schedule();
            if (ticket != 0) {
                if (fence.enter(ticket))
                    fence.exit();
                fence.cancel(ticket);
            }
            (void)fence.paused();
        }
    };
    std::thread a(worker);
    std::thread b(worker);
    start.store(true, std::memory_order_release);
    std::this_thread::yield();
    fence.fence_nowait();
    CHECK(fence.sticky_fenced());
    stop.store(true, std::memory_order_release);
    a.join();
    b.join();
    CHECK(fence.schedule() == 0);
    CHECK(fence.last_schedule_error() == gate::schedule_error::fenced);
    (void)fence.arm(0);
    CHECK(fence.schedule() == 0);
}

} // namespace

/* D2 18:35: teardown/reinit com callback descartado trava o gate (fail-closed)
 * e um arm futuro nunca reporta sucesso; schedule segue negando depois do arm. */
void test_quarantine_fails_arm_closed() {
    gate fence;
    fence.quarantine();
    CHECK(fence.quarantined());
    CHECK(fence.arm(100) == gate::arm_result::timeout);
    CHECK(fence.timed_out());
    CHECK(fence.schedule() == 0);
    CHECK(fence.last_schedule_error() == gate::schedule_error::fenced);
}

/* D2b-1 (NEG-CLICK-STOP): pause reversivel distinta do fence sticky; resume
 * exige proof nao forjavel emitido pelo proprio gate com drain provado. */
void test_pause_resume_requires_clean_proof() {
    gate fence;
    const auto ticket = fence.schedule();
    CHECK(ticket != 0);
    CHECK(fence.enter(ticket)); /* em andamento */
    fence.pause();
    CHECK(fence.paused());
    CHECK(fence.schedule() == 0);
    CHECK(fence.last_schedule_error() == gate::schedule_error::paused);
    CHECK(!fence.enter(ticket)); /* callback pendente self-drop */
    gate::resume_proof proof{};
    CHECK(!fence.prove_clean(&proof)); /* dirty: in-flight */
    fence.exit();
    /* ticket ainda ativo -> ainda sujo */
    CHECK(!fence.prove_clean(&proof));
    fence.cancel(ticket);
    CHECK(fence.prove_clean(&proof));
    CHECK(fence.resume(proof) == gate::resume_result::resumed);
    CHECK(!fence.paused());
    /* Pausa repetida e idempotente; resume sem pausa nao reabre nada. */
    /* Pausa repetida e idempotente. */
    fence.pause();
    fence.pause();
    CHECK(fence.paused());
    /* Atividade depois do primeiro proof o torna stale. */
    gate::resume_proof second{};
    CHECK(fence.prove_clean(&second));
    CHECK(fence.resume(second) == gate::resume_result::resumed);
    const auto later = fence.schedule();
    CHECK(later != 0);
    fence.cancel(later);
    fence.pause();
    CHECK(fence.resume(proof) == gate::resume_result::stale_proof);
    gate::resume_proof third{};
    CHECK(fence.prove_clean(&third));
    CHECK(fence.resume(third) == gate::resume_result::resumed);
    CHECK(fence.resume(third) == gate::resume_result::not_paused);
}

/* Sticky arm/quarantine nunca sao reabertos pelo resume. */
/* Mesmo com proof antigo, pausa suja nao pode ser reaberta. */
void test_resume_rejects_dirty_even_with_old_proof() {
    gate fence;
    fence.pause();
    gate::resume_proof proof{};
    CHECK(fence.prove_clean(&proof));
    CHECK(fence.resume(proof) == gate::resume_result::resumed);
    const auto ticket = fence.schedule();
    CHECK(ticket != 0);
    fence.pause();
    CHECK(fence.resume(proof) == gate::resume_result::dirty);
    CHECK(fence.paused());
    fence.cancel(ticket);
    CHECK(fence.resume(proof) == gate::resume_result::stale_proof);
}

/* Um proof default/forjado nao pode reabrir a pausa. */
void test_default_proof_is_invalid() {
    gate fence;
    fence.pause();
    gate::resume_proof invalid{};
    CHECK(fence.resume(invalid) == gate::resume_result::stale_proof);
    CHECK(fence.paused());
    CHECK(!fence.fenced());
    CHECK(!fence.quarantined());
}

void test_resume_never_reopens_sticky() {
    gate armed;
    armed.pause();
    gate::resume_proof proof{};
    CHECK(armed.prove_clean(&proof));
    armed.arm(0);
    CHECK(armed.resume(proof) == gate::resume_result::fenced);
    CHECK(armed.fenced());
    CHECK(armed.paused());

    gate quarantined;
    quarantined.pause();
    gate::resume_proof second{};
    CHECK(quarantined.prove_clean(&second));
    quarantined.quarantine();
    CHECK(quarantined.resume(second) == gate::resume_result::quarantined);
    CHECK(quarantined.quarantined());
}

/* NEG-CLICK-EPOCH-02: resume vence, stop posterior pausa e callback queued recusa. */
void test_epoch_resume_before_stop_closes_queued_callback() {
    gate fence;
    fence.pause();
    gate::resume_proof proof{};
    CHECK(fence.prove_clean(&proof));
    CHECK(fence.resume(proof) == gate::resume_result::resumed);
    const auto ticket = fence.schedule();
    CHECK(ticket != 0);
    fence.pause(); /* stop depois do resume: nova epoch */
    CHECK(fence.paused());
    CHECK(!fence.enter(ticket)); /* callback queued recusa */
    fence.cancel(ticket);
    gate::resume_proof next{};
    CHECK(fence.prove_clean(&next));
    CHECK(fence.resume(next) == gate::resume_result::resumed);
}

/* NEG-CLICK-EPOCH: pausa repetida e idempotente no estado, mas abre nova epoca;
 * proof antigo vira stale e um proof emitido apos a ultima pausa resume. */
void test_repeated_pause_epoch_invalidates_old_proof() {
    gate fence;
    fence.pause();
    const std::uint64_t epoch_first = fence.pause_epoch();
    gate::resume_proof old_proof{};
    CHECK(fence.prove_clean(&old_proof));
    CHECK(epoch_first != 0);

    fence.pause(); /* estado ja pausado: idempotente, mas nova epoca */
    CHECK(fence.paused());
    CHECK(fence.pause_epoch() == epoch_first + 1);
    CHECK(fence.resume(old_proof) == gate::resume_result::stale_proof);
    CHECK(fence.paused()); /* stale nao reabre */

    gate::resume_proof fresh{};
    CHECK(fence.prove_clean(&fresh));
    CHECK(fence.resume(fresh) == gate::resume_result::resumed);
    CHECK(!fence.paused());
}

int main() {
    test_schedule_and_cap_without_fence();
    test_enter_rechecks_fence_and_stale_ticket();
    test_arm_waits_in_flight_without_lock_and_timeout_is_sticky();
    test_fence_nowait_under_mutex_contention();
    test_quarantine_fails_arm_closed();
    test_pause_resume_requires_clean_proof();
    test_resume_never_reopens_sticky();
    test_repeated_pause_epoch_invalidates_old_proof();
    test_epoch_resume_before_stop_closes_queued_callback();
    test_default_proof_is_invalid();
    test_resume_rejects_dirty_even_with_old_proof();
    bounded_reads::test_counter_reads_are_bounded_while_mutex_held();
    bounded_reads::test_active_ticket_alone_is_visible_without_job();
    bounded_reads::test_enter_publishes_claim_before_fenced_decision();
    bounded_reads::test_paused_enter_publishes_no_claim();
    bounded_reads::test_last_schedule_error_is_lock_free_and_consistent();
    if (failures)
        return 1;
    std::puts("PASS: cyberdeck_portal_click_gate");
    return 0;
}
