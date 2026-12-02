/* NEG-CLICK-A1-01..14: 4o estagio (D) do ACK de falha de UI no coordenador
 * puro.  D = drain nao destrutivo dos cliques sinteticos, executado SEMPRE
 * depois de W -> K -> C com o MESMO saldo do deadline unico; nenhuma flag de
 * presenca inventada, nenhuma destruicao, nenhum segundo budget. */
#include "apps/runtime/cyberdeck_ui_failure_ack.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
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

/* NEG-CLICK-A1-13: os enumeradores novos sao anexados AO FIM; valores
 * numericos existentes (persistidos/diagnosticados em `stage=%d`) inalterados. */
static_assert(static_cast<int>(stage::none) == 0, "stage::none must stay 0");
static_assert(static_cast<int>(stage::wifi_listener) == 1, "stage::wifi_listener must stay 1");
static_assert(static_cast<int>(stage::keyboard) == 2, "stage::keyboard must stay 2");
static_assert(static_cast<int>(stage::workers) == 3, "stage::workers must stay 3");
static_assert(static_cast<int>(stage::click) == 4, "stage::click must be appended after workers");
static_assert(static_cast<int>(step::ack) == 0 && static_cast<int>(step::timeout) == 1 &&
                  static_cast<int>(step::invalid) == 2,
              "step values are part of the diagnostic schema");
static_assert(static_cast<int>(verdict::ack) == 0 && static_cast<int>(verdict::timeout) == 1 &&
                  static_cast<int>(verdict::invalid) == 2,
              "verdict values are part of the diagnostic schema");

enum slot { k_wifi = 0, k_keyboard = 1, k_workers = 2, k_click = 3 };
constexpr int k_slots = 4;

void all_present(state &s) {
    s.wifi_present = true;
    s.keyboard_present = true;
    s.workers_present = true;
}

struct fake {
    std::uint64_t now_us = 1000000;
    std::vector<char> order;
    int calls[k_slots] = {0, 0, 0, 0};
    std::vector<std::uint32_t> budgets[k_slots];
    step results[k_slots] = {step::ack, step::ack, step::ack, step::ack};
    std::uint64_t consumes_us[k_slots] = {0, 0, 0, 0};

    bool block_wifi = false;
    std::mutex gate;
    std::condition_variable gate_cv;
    bool wifi_entered = false;
    bool wifi_release = false;

    static std::uint64_t clock(void *context) {
        return static_cast<fake *>(context)->now_us;
    }
    step record(int index, char tag, std::uint32_t timeout_ms) {
        ++calls[index];
        order.push_back(tag);
        budgets[index].push_back(timeout_ms);
        now_us += consumes_us[index];
        return results[index];
    }
    static step remove_wifi(void *context, std::uint32_t timeout_ms) {
        auto *self = static_cast<fake *>(context);
        if (self->block_wifi) {
            std::unique_lock<std::mutex> lock(self->gate);
            self->wifi_entered = true;
            self->gate_cv.notify_all();
            self->gate_cv.wait(lock, [self] { return self->wifi_release; });
        }
        return self->record(k_wifi, 'W', timeout_ms);
    }
    static step stop_keyboard(void *context, std::uint32_t timeout_ms) {
        return static_cast<fake *>(context)->record(k_keyboard, 'K', timeout_ms);
    }
    static step quiesce_workers(void *context, std::uint32_t timeout_ms) {
        return static_cast<fake *>(context)->record(k_workers, 'C', timeout_ms);
    }
    static step drain_clicks(void *context, std::uint32_t timeout_ms) {
        return static_cast<fake *>(context)->record(k_click, 'D', timeout_ms);
    }
    ports make_ports() {
        return ports{this, clock, remove_wifi, stop_keyboard, quiesce_workers, drain_clicks};
    }
    /* Sem a porta D (NEG-CLICK-A1-14): nada roda e o estado fica intocado. */
    ports make_ports_without_click() {
        return ports{this, clock, remove_wifi, stop_keyboard, quiesce_workers};
    }
};

bool order_is(const fake &f, const char *want) {
    return std::vector<char>(want, want + std::strlen(want)) == f.order;
}

/* `run` recebe `ports&`: cada tentativa monta portas novas (stateless) sobre o
 * mesmo fake, sem alterar o estado persistido. */
result_info run_with(fake &f, state &s, std::uint32_t budget_ms) {
    ports p = f.make_ports();
    return cyberdeck_ui_failure::run(p, s, budget_ms);
}
result_info run_without_click(fake &f, state &s, std::uint32_t budget_ms) {
    ports p = f.make_ports_without_click();
    return cyberdeck_ui_failure::run(p, s, budget_ms);
}

/* Leitura segura do budget observado: um estagio que nao foi chamado devolve um
 * valor sentinela (nunca UB por indice em vetor vazio). */
std::uint32_t budget_at(const fake &f, int slot, std::size_t index = 0) {
    return index < f.budgets[slot].size() ? f.budgets[slot][index] : 0xFFFFFFFFu;
}

/* A1-01 (ordem W->K->C->D, uma chamada por estagio) + A1-02 (UM deadline: D
 * recebe o saldo da mesma run, nenhum segundo relogio/budget). */
void test_order_and_single_shared_budget() {
    fake f;
    state s;
    all_present(s);
    f.consumes_us[k_wifi] = 300000;
    f.consumes_us[k_keyboard] = 200000;
    f.consumes_us[k_workers] = 100000;
    const result_info r = run_with(f, s, 2000);
    CHECK(r.outcome == verdict::ack && r.at == stage::none && r.cause == step::ack);
    CHECK(order_is(f, "WKCD"));
    CHECK(f.calls[k_wifi] == 1 && f.calls[k_keyboard] == 1 && f.calls[k_workers] == 1 && f.calls[k_click] == 1);
    CHECK(budget_at(f, k_wifi, 0) == 2000);
    CHECK(budget_at(f, k_keyboard, 0) == 1700);
    CHECK(budget_at(f, k_workers, 0) == 1500);
    CHECK(budget_at(f, k_click, 0) == 1400); /* saldo restante, nao um novo 2000 */
    CHECK(s.wifi_acked && s.keyboard_acked && s.workers_acked && s.click_acked);
    CHECK(s.shutdown_sticky);
}

/* A1-03: saldo sub-milissegundo vira 1 ms por ceiling em TODOS os estagios
 * seguintes; saldo exato 0 nao chama a porta. */
void test_sub_millisecond_ceiling_and_exact_zero() {
    fake f;
    state s;
    all_present(s);
    f.consumes_us[k_wifi] = 9400; /* budget 10 ms -> 600 us restantes */
    result_info r = run_with(f, s, 10);
    CHECK(r.outcome == verdict::ack);
    CHECK(budget_at(f, k_keyboard, 0) == 1);
    CHECK(budget_at(f, k_workers, 0) == 1);
    CHECK(budget_at(f, k_click, 0) == 1);

    fake g;
    state s2;
    all_present(s2);
    g.consumes_us[k_wifi] = 10000; /* consome o budget inteiro */
    r = run_with(g, s2, 10);
    CHECK(r.outcome == verdict::timeout && r.at == stage::keyboard && r.cause == step::timeout);
    CHECK(g.calls[k_keyboard] == 0 && g.calls[k_workers] == 0 && g.calls[k_click] == 0);
    CHECK(s2.wifi_acked && !s2.click_acked);
}

/* A1-04/A1-06/A1-08: timeout em D retem provas, nao destroi nada, nao repete
 * estagio ACKado, nao faz retry automatico dentro da run e prova `click_acked`
 * sticky no retry. */
void test_click_timeout_keeps_state_and_retries_only_click() {
    fake f;
    state s;
    all_present(s);
    f.results[k_click] = step::timeout;
    result_info r = run_with(f, s, 500);
    CHECK(r.outcome == verdict::timeout && r.at == stage::click && r.cause == step::timeout);
    CHECK(r.at != stage::none);
    CHECK(order_is(f, "WKCD"));
    CHECK(f.calls[k_click] == 1); /* sem retry automatico/loop */
    CHECK(s.wifi_acked && s.keyboard_acked && s.workers_acked);
    CHECK(!s.click_acked);

    f.results[k_click] = step::ack;
    r = run_with(f, s, 500);
    CHECK(r.outcome == verdict::ack && r.at == stage::none);
    CHECK(f.calls[k_wifi] == 1 && f.calls[k_keyboard] == 1 && f.calls[k_workers] == 1);
    CHECK(f.calls[k_click] == 2); /* retomou so o pendente */
    CHECK(s.click_acked);

    r = run_with(f, s, 500);
    CHECK(r.outcome == verdict::ack && r.at == stage::none);
    CHECK(f.calls[k_click] == 2); /* ACK completo e idempotente: nada repete */
}

/* A1-06/A1-14: `invalid` do D nunca vira ACK; resultado/causa tipados. */
void test_click_invalid_never_acks() {
    fake f;
    state s;
    all_present(s);
    f.results[k_click] = step::invalid;
    const result_info r = run_with(f, s, 500);
    CHECK(r.outcome == verdict::invalid && r.at == stage::click && r.cause == step::invalid);
    CHECK(!s.click_acked);
    CHECK(f.calls[k_click] == 1);
}

/* A1-14: porta D ausente em `ports` => invalid com estado intocado (nunca ACK
 * sem prova de triple-zero). */
void test_missing_click_port_is_invalid_and_untouched() {
    fake f;
    state s;
    all_present(s);
    const result_info r = run_without_click(f, s, 100);
    CHECK(r.outcome == verdict::invalid && r.at == stage::none && r.cause == step::invalid);
    CHECK(!s.shutdown_sticky);
    CHECK(f.calls[k_wifi] == 0 && f.calls[k_keyboard] == 0 && f.calls[k_workers] == 0 && f.calls[k_click] == 0);
}

/* A1-07/A1-12: sem bridge/recursos antes do estagio, D E presente (fail-closed):
 * roda e ACK trivial com os contadores em zero.  Nenhuma ausencia e inferida de
 * `attempted=false`/presenca desconhecida. */
void test_click_always_runs_even_without_other_resources() {
    fake f;
    state s; /* nada presente: W/K/C sao pulados, D nao */
    const result_info r = run_with(f, s, 100);
    CHECK(order_is(f, "D"));
    CHECK(r.outcome == verdict::ack && r.at == stage::none);
    CHECK(f.calls[k_click] == 1);
    CHECK(budget_at(f, k_click, 0) == 100); /* budget inteiro: nada consumido antes */
    CHECK(s.click_acked);

    fake g;
    state s2; /* presenca desconhecida explicita: nada e inferido */
    s2.wifi_present = false;
    s2.keyboard_present = false;
    s2.workers_present = false;
    const result_info r2 = run_with(g, s2, 50);
    CHECK(r2.outcome == verdict::ack);
    CHECK(g.calls[k_click] == 1);
}

/* A1-02: saldo zero depois de W nao chama K/C/D. */
void test_zero_remaining_after_wifi_never_calls_click() {
    fake f;
    state s;
    all_present(s);
    f.consumes_us[k_wifi] = 100000; /* budget 100 ms consumido por W */
    const result_info r = run_with(f, s, 100);
    CHECK(r.outcome == verdict::timeout && r.at == stage::keyboard);
    CHECK(f.calls[k_click] == 0);
}

/* A1-10: concorrencia (busy) nao executa estagio algum; o dono roda D uma vez. */
void test_concurrent_run_never_calls_click() {
    fake f;
    f.block_wifi = true;
    state s;
    all_present(s);
    std::atomic<int> winner{-1};
    std::thread owner([&] { winner.store(static_cast<int>(run_with(f, s, 1000).outcome)); });
    {
        std::unique_lock<std::mutex> lock(f.gate);
        f.gate_cv.wait(lock, [&] { return f.wifi_entered; });
    }
    const result_info loser = run_with(f, s, 1000);
    CHECK(loser.outcome == verdict::timeout);
    CHECK(f.calls[k_click] == 0);
    {
        std::lock_guard<std::mutex> lock(f.gate);
        f.wifi_release = true;
    }
    f.gate_cv.notify_all();
    owner.join();
    CHECK(winner.load() == static_cast<int>(verdict::ack));
    CHECK(f.calls[k_click] == 1);
}

/* A1-11: clamp do budget, `UINT32_MAX`, relogio saturado e regressivo. */
void test_budget_clamp_and_clock_domain() {
    fake f;
    state s;
    all_present(s);
    result_info r = run_with(f, s, 1000000);
    CHECK(r.outcome == verdict::ack);
    CHECK(budget_at(f, k_wifi, 0) == 600000);
    CHECK(budget_at(f, k_click, 0) == 600000);

    fake g;
    state s2;
    all_present(s2);
    r = run_with(g, s2, UINT32_MAX);
    CHECK(r.outcome == verdict::ack);
    CHECK(budget_at(g, k_wifi, 0) == 600000);
    CHECK(budget_at(g, k_click, 0) == 600000);

    fake h;
    state s3;
    all_present(s3);
    h.now_us = UINT64_MAX; /* deadline saturado: saldo 0 sem wrap */
    r = run_with(h, s3, 100);
    CHECK(r.outcome == verdict::timeout && r.cause == step::timeout);
    CHECK(h.calls[k_wifi] == 0 && h.calls[k_click] == 0);

    fake b;
    state s4;
    all_present(s4);
    b.consumes_us[k_wifi] = 0;
    ports regressive = b.make_ports();
    regressive.now_us = [](void *context) -> std::uint64_t {
        auto *self = static_cast<fake *>(context);
        ++self->calls[k_wifi]; /* reaproveitado: conta leituras do relogio */
        return self->calls[k_wifi] == 1 ? 1000000 : 900000;
    };
    r = cyberdeck_ui_failure::run(regressive, s4, 100);
    CHECK(r.outcome == verdict::timeout && r.at == stage::wifi_listener);
    CHECK(b.calls[k_keyboard] == 0 && b.calls[k_click] == 0);
}

/* A1-09: o ACK do D nao e proof de resume/B: o estado so marca as provas e o
 * sticky; nenhuma outra transicao acontece. */
void test_click_ack_is_not_a_resume_proof() {
    fake f;
    state s;
    all_present(s);
    CHECK(run_with(f, s, 300).outcome == verdict::ack);
    CHECK(s.shutdown_sticky);
    CHECK(s.click_acked);
    CHECK(s.wifi_acked && s.keyboard_acked && s.workers_acked);
    /* Retomada continua exigindo uma nova decisao do dono; nada aqui reabre. */
    const result_info again = run_with(f, s, 300);
    CHECK(again.outcome == verdict::ack);
    CHECK(f.calls[k_click] == 1);
}

} // namespace

int main() {
    test_order_and_single_shared_budget();
    test_sub_millisecond_ceiling_and_exact_zero();
    test_click_timeout_keeps_state_and_retries_only_click();
    test_click_invalid_never_acks();
    test_missing_click_port_is_invalid_and_untouched();
    test_click_always_runs_even_without_other_resources();
    test_zero_remaining_after_wifi_never_calls_click();
    test_concurrent_run_never_calls_click();
    test_budget_clamp_and_clock_domain();
    test_click_ack_is_not_a_resume_proof();
    if (failures)
        return 1;
    std::printf("PASS: ui failure ack click stage (%d checks)\n", checks);
    return 0;
}
