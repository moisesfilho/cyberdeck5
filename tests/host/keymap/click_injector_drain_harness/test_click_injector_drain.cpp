#include "lvgl.h"

#include "bsp/esp-bsp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform/display/cyberdeck_serial_click_injector.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <thread>

using cyberdeck_display_click::click_at;
using cyberdeck_display_click::close_admission_nowait;
using cyberdeck_display_click::drain_pending;
using cyberdeck_display_click::drain_result;
using cyberdeck_display_click::pause_for_serial_stop;
using cyberdeck_display_click::result;
using cyberdeck_display_click::resume_after_serial_start;
using cyberdeck_display_click::teardown_click_jobs_status;
using cyberdeck_display_click::teardown_result;

namespace {

int failures = 0;
int checks = 0;
int clicked = 0;
lv_obj_t target;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

void reset_target() {
    g_root.children.clear();
    target = lv_obj_t{};
    target.parent = &g_root;
    target.clickable = true;
    g_root.children.push_back(&target);
}

void reset_async() {
    g_async_queue.clear();
    g_running_cb = nullptr;
    g_running_user = nullptr;
}

void reset_click() {
    clicked = 0;
}

std::mutex g_block_mutex;
std::condition_variable g_block_cv;
bool g_entered = false;
bool g_release = false;

void blocking_click(lv_event_t *) {
    std::unique_lock<std::mutex> lock(g_block_mutex);
    g_entered = true;
    g_block_cv.notify_all();
    g_block_cv.wait(lock, [] { return g_release; });
    ++clicked;
}

void test_empty() {
    CHECK(drain_pending(0) == drain_result::timeout);
    CHECK(drain_pending(50) == drain_result::ack);
}

void test_queued_timeout_then_retry() {
    CHECK(click_at(10, 10) == result::scheduled);
    CHECK(drain_pending(50) == drain_result::timeout);
    CHECK(lv_async_pending() == 1);
    CHECK(lv_async_run_one());
    CHECK(drain_pending(50) == drain_result::ack);
}

void test_zombie_delete_before_async() {
    CHECK(click_at(10, 10) == result::scheduled);
    /* DELETE callback invalidates the ticket and nulls the target; the async
     * job remains registered (pending_jobs=1), so active/in-flight are zero
     * but the drain must NOT ACK. */
    lv_obj_delete(&target);
    CHECK(drain_pending(50) == drain_result::timeout);
    CHECK(lv_async_pending() == 1);
    CHECK(lv_async_run_one());
    CHECK(clicked == 0);
    CHECK(drain_pending(50) == drain_result::ack);
}

void test_inflight_barrier() {
    CHECK(click_at(10, 10) == result::scheduled);
    lv_obj_add_event_cb(&target, blocking_click, LV_EVENT_CLICKED, nullptr);
    std::thread consumer([] { (void)lv_async_run_one(); });
    {
        std::unique_lock<std::mutex> lock(g_block_mutex);
        g_block_cv.wait(lock, [] { return g_entered; });
    }
    CHECK(drain_pending(5) == drain_result::timeout);
    {
        std::lock_guard<std::mutex> lock(g_block_mutex);
        g_release = true;
    }
    g_block_cv.notify_all();
    consumer.join();
    CHECK(drain_pending(50) == drain_result::ack);
}

void test_clock_regression() {
    CHECK(click_at(10, 10) == result::scheduled);
    g_fake_regress_countdown = 1; /* first read is start, second goes backwards */
    CHECK(drain_pending(50) == drain_result::timeout);
    g_fake_regress_countdown = -1;
    /* DRAIN-BOUNDED: o relogio injetado ficou negativo apos o regresso e uma
     * base <= 0 falha fechado (dominio int64 do slice).  Voltando ao dominio
     * valido, o mesmo job retido e drenado: a semantica do caso nao muda. */
    g_fake_now_us = 1000;
    CHECK(lv_async_run_one());
    CHECK(drain_pending(50) == drain_result::ack);
}

void test_concurrent_fence_and_drain() {
    CHECK(click_at(10, 10) == result::scheduled);
    std::thread drainer([] { (void)drain_pending(50); });
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    close_admission_nowait();
    CHECK(lv_async_run_one());
    drainer.join();
    CHECK(drain_pending(50) == drain_result::ack);
}

void test_normal_stop_keeps_counter_consistent() {
    CHECK(click_at(10, 10) == result::scheduled);
    CHECK(pause_for_serial_stop(1000, 1));
    CHECK(resume_after_serial_start(1));
    /* The normal stop cancelled/freed the job; no pending job remains. */
    CHECK(drain_pending(50) == drain_result::ack);
}

/* NEG-CLICK-DRAIN-DEADLINE-08: budget minimo > 0 com job que nao libera ->
 * timeout, job/ticket retidos; retry com budget novo pode ACK. */
void test_tiny_budget_retains_and_retries() {
    CHECK(click_at(10, 10) == result::scheduled);
    CHECK(drain_pending(1) == drain_result::timeout);
    CHECK(lv_async_pending() == 1);
    CHECK(lv_async_run_one());
    CHECK(drain_pending(50) == drain_result::ack);
}

/* NEG-CLICK-DRAIN-DEADLINE-10/11: base negativa do relogio injetado falha
 * fechado (timeout) mesmo sem job, sem hang e sem cancelar nada; com job
 * pendente ele e retido e, de volta ao dominio valido, o drain ACK. */
void test_negative_clock_fails_closed() {
    CHECK(click_at(10, 10) == result::scheduled);
    g_fake_now_us = -1000000;
    CHECK(drain_pending(50) == drain_result::timeout);
    CHECK(lv_async_pending() == 1); /* retido: nada cancelado/liberado */
    g_fake_now_us = 2000;
    CHECK(lv_async_run_one());
    CHECK(drain_pending(50) == drain_result::ack);
}

/* Variante vazia: sem job/ticket/in-flight a base invalida ainda falha fechado
 * (nunca ACK inventado) e o fence sticky permanece. */
void test_negative_clock_empty_fails_closed() {
    g_fake_now_us = -1000000;
    CHECK(drain_pending(50) == drain_result::timeout);
    g_fake_now_us = 3000;
    CHECK(drain_pending(50) == drain_result::ack);
}

/* NEG-CLICK-DRAIN-DEADLINE-12 (overflow): start + budget*1000 estouraria o
 * dominio int64; falha fechado em vez de wrap/espera absurda. */
void test_wrap_clock_fails_closed() {
    g_fake_now_us = std::numeric_limits<std::int64_t>::max() - 500;
    CHECK(drain_pending(50) == drain_result::timeout);
    g_fake_now_us = 3000;
    CHECK(drain_pending(50) == drain_result::ack);
}

/* NEG-CLICK-DRAIN-DEADLINE-12 (budget maximo): UINT32_MAX ms cabe no dominio e
 * o drain termina (ack imediato com os contadores em zero). */
void test_max_budget_terminates() {
    g_fake_now_us = 5000;
    CHECK(drain_pending(std::numeric_limits<std::uint32_t>::max()) == drain_result::ack);
}

/* NEG-CLICK-DRAIN-DEADLINE-20 (site `teardown_click_jobs_status`): o getter
 * bounded do gate continua provando o drain pelo mesmo contrato — registry
 * vazio + in_flight==0 => `drained`; job ambiguo retido => `ambiguous`. */
/* BLOCKER do reviewer (18:26): slot do registry esgotado NAO pode enfileirar um
 * job sem contagem.  Um zumbi (alvo deletado) invalida o ticket mas mantem o
 * slot ocupado ate o async consumir, entao o gate aceita um ticket novo
 * (active volta a 0) com os 4 slots cheios — exatamente o caminho que antes
 * chamava `lv_async_call` sem `+1` em `pending_jobs` (ACK falso no drain). */
void test_registry_full_refuses_without_enqueuing() {
    for (int i = 0; i < 4; ++i)
        CHECK(click_at(10, 10) == result::scheduled);
    CHECK(lv_async_pending() == 4);
    lv_obj_delete(&target);                            /* 4 zumbis: tickets invalidados, slots ocupados */
    reset_target();                                    /* novo alvo clicavel para a 5a tentativa */
    CHECK(click_at(10, 10) == result::backpressure);   /* registry cheio: recusa */
    CHECK(lv_async_pending() == 4);                    /* NADA enfileirado */
    CHECK(drain_pending(20) == drain_result::timeout); /* jobs contados: sem ACK */
    for (int i = 0; i < 4; ++i)
        CHECK(lv_async_run_one());
    CHECK(lv_async_pending() == 0);
    CHECK(drain_pending(50) == drain_result::ack); /* ACK so com triple-zero real */
}

/* A recusa anterior nao deixa lixo: com slots livres o agendamento volta ao
 * normal (e o `quarantine` dos deletes nao bloqueia schedule/enter). */
void test_registry_full_recovers_after_free_slot() {
    for (int i = 0; i < 4; ++i)
        CHECK(click_at(10, 10) == result::scheduled);
    lv_obj_delete(&target);
    reset_target();
    CHECK(click_at(10, 10) == result::backpressure);
    CHECK(lv_async_pending() == 4);
    for (int i = 0; i < 4; ++i)
        CHECK(lv_async_run_one());
    CHECK(lv_async_pending() == 0);
    CHECK(click_at(10, 10) == result::scheduled); /* slot livre: volta ao normal */
    CHECK(lv_async_pending() == 1);
    CHECK(lv_async_run_one());
    CHECK(lv_async_pending() == 0);
}

/* BLOCKER do reviewer (18:26) - invariante do TESTER: enquanto a fila do LVGL
 * tiver QUALQUER async, o drain NAO pode ACK (todo job enfileirado tem de estar
 * contado).  A recusa por registry cheio nao enfileira nada e nao quarentena:
 * os 4 jobs antigos continuam contados e o ACK so vem depois de consumi-los. */
void test_registry_full_never_false_acks() {
    for (int i = 0; i < 4; ++i)
        CHECK(click_at(10, 10) == result::scheduled);
    CHECK(lv_async_pending() == 4);
    lv_obj_delete(&target); /* 4 zumbis: slots ocupados, pending=4, active=0 */
    reset_target();
    CHECK(click_at(10, 10) == result::backpressure); /* registry cheio: recusa */
    CHECK(lv_async_pending() == 4);                  /* NADA enfileirado */
    CHECK(drain_pending(1) == drain_result::timeout);
    for (int remaining = 3; remaining >= 0; --remaining) {
        CHECK(lv_async_run_one());
        if (remaining > 0)
            CHECK(drain_pending(1) == drain_result::timeout); /* fila nao vazia: sem ACK */
        else
            CHECK(drain_pending(50) == drain_result::ack); /* so com fila realmente vazia */
    }
}

void test_teardown_status_uses_bounded_getter() {
    CHECK(teardown_click_jobs_status() == teardown_result::drained);

    /* Job ainda na fila: o teardown cancela e prova o drain pelo getter bounded. */
    CHECK(click_at(10, 10) == result::scheduled);
    CHECK(teardown_click_jobs_status() == teardown_result::drained);
    CHECK(lv_async_pending() == 0);

    /* Callback ja rodando: cancel e INVALID => job retido + quarentena. */
    CHECK(click_at(10, 10) == result::scheduled);
    lv_obj_add_event_cb(&target, blocking_click, LV_EVENT_CLICKED, nullptr);
    std::thread consumer([] { (void)lv_async_run_one(); });
    {
        std::unique_lock<std::mutex> lock(g_block_mutex);
        g_block_cv.wait(lock, [] { return g_entered; });
    }
    CHECK(teardown_click_jobs_status() == teardown_result::ambiguous);
    {
        std::lock_guard<std::mutex> lock(g_block_mutex);
        g_release = true;
    }
    g_block_cv.notify_all();
    consumer.join();
    /* Depois do release o callback termina e libera o job uma vez. */
    CHECK(teardown_click_jobs_status() == teardown_result::drained);
}

std::atomic<int> g_async_clicks{0};

void counting_click(lv_event_t *) {
    g_async_clicks.fetch_add(1, std::memory_order_relaxed);
}

/* NEG-CLICK-DRAIN-DEADLINE-03/04/06: tres threads leem o gate pelo drain
 * enquanto o produtor (unico dono da fila do shim) consome o callback.  O drain
 * retorna sob contenda, sem deadlock, e nao deixa job retido.  O fence publicado
 * pelo drain fecha a admissao: o callback agendado se descarta (sem clique),
 * exatamente a semantica A0 preservada. */
void test_contention_bounded_drain() {
    g_async_clicks.store(0);
    lv_obj_add_event_cb(&target, counting_click, LV_EVENT_CLICKED, nullptr);
    CHECK(click_at(10, 10) == result::scheduled);

    std::atomic<int> acked{0};
    std::atomic<int> timed_out{0};
    auto drainer = [&] {
        if (drain_pending(20) == drain_result::ack)
            acked.fetch_add(1);
        else
            timed_out.fetch_add(1);
    };
    std::thread first(drainer);
    std::thread second(drainer);
    std::thread producer([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        (void)lv_async_run_one();
    });
    drainer(); /* terceiro leitor concorrente, na thread principal */
    first.join();
    second.join();
    producer.join();
    CHECK(acked.load() + timed_out.load() == 3);
    CHECK(g_async_clicks.load() == 0); /* fence fechou a admissao: sem clique */
    CHECK(drain_pending(50) == drain_result::ack);
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::printf("usage: %s <empty|queued|zombie|inflight|clock|concurrent|normal_stop|tiny_budget|"
                    "negative_clock|negative_clock_empty|wrap_clock|max_budget|contention|teardown|"
                    "registry_full|registry_full_recover|registry_full_no_false_ack>\n",
                    argv[0]);
        return 2;
    }
    reset_target();
    reset_async();
    reset_click();
    const std::string scenario(argv[1]);
    if (scenario == "empty")
        test_empty();
    else if (scenario == "queued")
        test_queued_timeout_then_retry();
    else if (scenario == "zombie")
        test_zombie_delete_before_async();
    else if (scenario == "inflight")
        test_inflight_barrier();
    else if (scenario == "clock")
        test_clock_regression();
    else if (scenario == "concurrent")
        test_concurrent_fence_and_drain();
    else if (scenario == "normal_stop")
        test_normal_stop_keeps_counter_consistent();
    else if (scenario == "tiny_budget")
        test_tiny_budget_retains_and_retries();
    else if (scenario == "negative_clock")
        test_negative_clock_fails_closed();
    else if (scenario == "negative_clock_empty")
        test_negative_clock_empty_fails_closed();
    else if (scenario == "wrap_clock")
        test_wrap_clock_fails_closed();
    else if (scenario == "max_budget")
        test_max_budget_terminates();
    else if (scenario == "contention")
        test_contention_bounded_drain();
    else if (scenario == "teardown")
        test_teardown_status_uses_bounded_getter();
    else if (scenario == "registry_full")
        test_registry_full_refuses_without_enqueuing();
    else if (scenario == "registry_full_recover")
        test_registry_full_recovers_after_free_slot();
    else if (scenario == "registry_full_no_false_ack")
        test_registry_full_never_false_acks();
    else {
        std::printf("unknown scenario: %s\n", argv[1]);
        return 2;
    }
    std::printf("%s: drain case %s (%d checks, %d failures)\n", failures == 0 ? "PASS" : "FAIL", argv[1], checks,
                failures);
    return failures == 0 ? 0 : 1;
}
