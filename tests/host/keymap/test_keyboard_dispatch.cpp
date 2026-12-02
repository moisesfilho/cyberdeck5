#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"
#include "platform/input/cyberdeck_keyboard_dispatch.h"
#include "platform/input/cyberdeck_keyboard_dispatch_physical.h"
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if !defined(ESP_PLATFORM)
namespace cyberdeck_keyboard_dispatch {
struct test_snapshot {
    bool queue_empty;
    std::uintptr_t first_identity;
    bool first_in_use;
    bool identity_exhausted;
    bool queue_active;
    std::size_t active_tickets;
};
void seed_ticket_identity_for_test(std::uintptr_t identity);
void seed_token_for_test(std::uint32_t token, bool exhausted);
void reset_for_test();
test_snapshot snapshot_for_test();
SemaphoreHandle_t mutex_for_test();
} // namespace cyberdeck_keyboard_dispatch
#endif

using cyberdeck_keyboard_dispatch::event_origin;
struct event {
    std::string text;
    std::uint8_t modifier{};
    std::uint32_t key{};
    event_origin origin{event_origin::remote};
};
struct capture {
    std::vector<event> events;
};

struct gated_capture {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<event> events;
    bool entered = false;
    bool release = false;
};

static void receive(const char *text, std::size_t length, std::uint8_t modifier, std::uint32_t key, event_origin origin,
                    void *context) {
    auto &capture = *static_cast<struct capture *>(context);
    capture.events.push_back({std::string(text, length), modifier, key, origin});
}

static void receive_gated(const char *text, std::size_t length, std::uint8_t modifier, std::uint32_t key,
                          event_origin origin, void *context) {
    auto &capture = *static_cast<gated_capture *>(context);
    std::unique_lock<std::mutex> lock(capture.mutex);
    capture.events.push_back({std::string(text, length), modifier, key, origin});
    capture.entered = true;
    capture.changed.notify_all();
    capture.changed.wait(lock, [&] { return capture.release; });
}

static void reset_host() {
    lv_shim_reset_async();
    lv_shim_reset_wake_count();
}

static void drain_async() {
    while (lv_shim_run_one_async()) {
    }
}

static void test_callbacks_are_scheduled_and_fifo() {
    reset_host();
    capture capture;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &capture));

    assert(dispatcher.submit("one", 3, 1, 0));
    assert(dispatcher.submit("two", 3, 2, 0));
    assert(dispatcher.submit(nullptr, 0, 3, 7));
    assert(!dispatcher.submit(nullptr, 0, 0, 0));

    assert(capture.events.empty());
    assert(lv_shim_pending_async_calls() == 3);
    assert(lv_shim_wake_count() == 3);
    assert(lv_shim_run_one_async());
    assert(capture.events.size() == 1);
    assert(capture.events[0].text == "one");
    assert(capture.events[0].modifier == 1);
    assert(lv_shim_pending_async_calls() == 2);
    drain_async();
    assert(capture.events.size() == 3);
    assert(capture.events[1].text == "two");
    assert(capture.events[2].key == 7);
    assert(lv_shim_wake_count() == 3);
    dispatcher.stop();
}

static void test_bounded_overflow_drops_without_duplicate_delivery() {
    reset_host();
    capture capture;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &capture));
    for (std::uint32_t key = 1; key <= 8; ++key)
        assert(dispatcher.submit(nullptr, 0, 0, key));
    /* Fila cheia: o produtor precisa saber que o evento NAO entrou. */
    assert(!dispatcher.submit(nullptr, 0, 0, 9));

    assert(capture.events.empty());
    assert(lv_shim_pending_async_calls() == 8);
    assert(lv_shim_wake_count() == 8);
    drain_async();
    assert(capture.events.size() == 8);
    for (std::size_t i = 0; i < capture.events.size(); ++i)
        assert(capture.events[i].key == i + 1);
    dispatcher.stop();
}

static void test_reported_submission_confirms_consumption() {
    reset_host();
    capture capture;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &capture));
    assert(dispatcher.submit("one", 3, 0, 0, true));
    assert(dispatcher.submit("two", 3, 0, 0, false));
    drain_async();
    assert(capture.events.size() == 2);
    /* O shim host nao bloqueia: a espera apenas comprova o encaminhamento. */
    assert(dispatcher.wait_delivered(0));
    dispatcher.stop();
}

static void test_reporting_submission_requires_started_dispatcher() {
    reset_host();
    capture capture;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    /* Sem start() nao existe semaforo de conclusao: falha fechado. */
    assert(!dispatcher.submit("one", 3, 0, 0, true));
    assert(dispatcher.start(receive, &capture));
    assert(dispatcher.submit("one", 3, 0, 0, true));
    drain_async();
    dispatcher.stop();
}

static void test_schedule_failure_rolls_back_only_rejected_event() {
    reset_host();
    capture capture;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &capture));
    assert(dispatcher.submit(nullptr, 0, 0, 11));
    lv_shim_set_next_async_result(LV_RESULT_INVALID);
    assert(!dispatcher.submit(nullptr, 0, 0, 12));

    assert(lv_shim_pending_async_calls() == 1);
    assert(lv_shim_wake_count() == 1);
    drain_async();
    assert(capture.events.size() == 1);
    assert(capture.events[0].key == 11);
    dispatcher.stop();
}

static void test_stop_releases_pending_events_once() {
    reset_host();
    capture capture;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &capture));
    for (std::uint32_t key = 1; key <= 8; ++key)
        dispatcher.submit(nullptr, 0, 0, key);
    dispatcher.stop();
    drain_async();
    assert(capture.events.empty());
}

static void test_invalidation_discards_old_generation_and_delivers_new_once() {
    reset_host();
    capture capture;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &capture));
    dispatcher.submit(nullptr, 0, 0, 13);
    assert(dispatcher.invalidate_pending());
    dispatcher.submit(nullptr, 0, 0, 14);
    drain_async();
    assert(capture.events.size() == 1);
    assert(capture.events[0].key == 14);
    dispatcher.stop();
}

static void test_repeated_invalidation_and_reopen_do_not_retarget_stale_event() {
    reset_host();
    capture capture;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &capture));
    dispatcher.submit(nullptr, 0, 0, 21);
    assert(dispatcher.invalidate_pending());
    assert(dispatcher.invalidate_pending());
    drain_async();
    dispatcher.submit(nullptr, 0, 0, 22);
    drain_async();
    assert(capture.events.size() == 1);
    assert(capture.events[0].key == 22);
    dispatcher.stop();
}

static void test_callback_from_stopped_generation_cannot_consume_reopened_event() {
    reset_host();
    capture old_session;
    capture reopened_session;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &old_session));
    dispatcher.submit(nullptr, 0, 0, 31);
    assert(lv_shim_pending_async_calls() == 1);

    dispatcher.stop();
    assert(old_session.events.empty());
    assert(dispatcher.start(receive, &reopened_session));
    dispatcher.submit(nullptr, 0, 0, 32);

    // The first scheduled callback belongs to the stopped lifecycle. It must
    // not consume an event submitted after reopening.
    assert(lv_shim_run_one_async());
    assert(old_session.events.empty());
    assert(reopened_session.events.empty());
    assert(lv_shim_pending_async_calls() == 1);
    assert(lv_shim_run_one_async());
    assert(old_session.events.empty());
    assert(reopened_session.events.size() == 1);
    assert(reopened_session.events[0].key == 32);
    dispatcher.stop();
}

static void test_submit_invalidation_linearization_orders() {
    // Submit-before-invalidate: the queued event belongs to the old generation
    // and must be discarded, never rerouted to the current handler.
    reset_host();
    capture old_session, reopened_session;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &old_session));
    dispatcher.submit(nullptr, 0, 0, 41);
    assert(dispatcher.invalidate_pending());
    assert(dispatcher.start(receive, &reopened_session));
    dispatcher.submit(nullptr, 0, 0, 42);
    drain_async();
    assert(old_session.events.empty());
    assert(reopened_session.events.size() == 1);
    assert(reopened_session.events[0].key == 42);
    dispatcher.stop();

    // Invalidate-before-submit: the event is stamped with the new generation
    // and is delivered exactly once to its intended route.
    reset_host();
    capture current_session;
    assert(dispatcher.start(receive, &old_session));
    assert(dispatcher.invalidate_pending());
    dispatcher.submit(nullptr, 0, 0, 43);
    drain_async();
    assert(old_session.events.size() == 1);
    assert(old_session.events[0].key == 43);
    assert(current_session.events.empty());
    dispatcher.stop();
}

static void test_claimed_callback_stop_reopen_keeps_session_ownership() {
    reset_host();
    gated_capture old_session;
    capture reopened_session;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive_gated, &old_session));
    dispatcher.submit(nullptr, 0, 0, 51);

    std::thread callback([] { assert(lv_shim_run_one_async()); });
    {
        std::unique_lock<std::mutex> lock(old_session.mutex);
        old_session.changed.wait(lock, [&] { return old_session.entered; });
    }
    /* K (D2b-2a): com o handler em voo o stop NAO pode ACK nem liberar a
     * sessao; o start fica proibido ate o retry ACK. */
    assert(dispatcher.stop(0) == cyberdeck_keyboard_dispatch::stop_result::timeout);
    assert(!dispatcher.start(receive, &reopened_session));
    {
        std::lock_guard<std::mutex> lock(old_session.mutex);
        old_session.release = true;
    }
    old_session.changed.notify_all();
    callback.join();

    assert(old_session.events.size() == 1);
    assert(old_session.events[0].key == 51);
    assert(reopened_session.events.empty());
    /* Retry bounded apos o callback drenar: unico caminho que libera e reabre. */
    assert(dispatcher.stop(1000) == cyberdeck_keyboard_dispatch::stop_result::ack);
    assert(dispatcher.start(receive, &reopened_session));
    dispatcher.submit(nullptr, 0, 0, 52);
    assert(lv_shim_pending_async_calls() == 1);
    drain_async();
    assert(reopened_session.events.size() == 1);
    assert(reopened_session.events[0].key == 52);
    assert(dispatcher.stop(1000) == cyberdeck_keyboard_dispatch::stop_result::ack);
}

/* K/D2b-2a: stop tipado — fecha admissao, espera bounded, retem em timeout e
 * so libera no ACK; o start fica proibido enquanto houver stop pendente. */
static void test_typed_stop_timeout_retains_then_retry_ack() {
    reset_host();
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    /* Nunca iniciado e sem stop pendente: invalid, sem tocar em nada. */
    assert(dispatcher.stop(0) == cyberdeck_keyboard_dispatch::stop_result::invalid);

    gated_capture session;
    assert(dispatcher.start(receive_gated, &session));
    assert(dispatcher.submit_reporting("a", 1, 0, 0, false));
    assert(cyberdeck_keyboard_dispatch::submit_physical("b", 1, 0, 0));
    assert(dispatcher.pending().total == 2);
    assert(dispatcher.pending().physical == 1);

    std::thread callback([] { assert(lv_shim_run_one_async()); });
    {
        std::unique_lock<std::mutex> lock(session.mutex);
        session.changed.wait(lock, [&] { return session.entered; });
    }
    /* Handler em voo: timeout retem fila/tickets/eventos e fecha a admissao. */
    assert(dispatcher.stop(5) == cyberdeck_keyboard_dispatch::stop_result::timeout);
    assert(dispatcher.pending().total == 1); /* o fisico enfileirado foi retido */
    cyberdeck_keyboard_dispatch::submission blocked{};
    assert(dispatcher.submit_reporting("c", 1, 0, 0, false, &blocked) ==
           cyberdeck_keyboard_dispatch::submit_result::unavailable);
    assert(blocked.token == 0);
    assert(dispatcher.pending().total == 1);
    assert(!dispatcher.start(receive_gated, &session)); /* start proibido */

    {
        std::lock_guard<std::mutex> lock(session.mutex);
        session.release = true;
    }
    session.changed.notify_all();
    callback.join();
    assert(session.events.size() == 1);

    /* Retry ACK: unico caminho que libera e reabre. */
    assert(dispatcher.stop(1000) == cyberdeck_keyboard_dispatch::stop_result::ack);
    assert(dispatcher.pending().total == 0);
    capture fresh;
    assert(dispatcher.start(receive, &fresh));
    dispatcher.submit(nullptr, 0, 0, 44);
    drain_async();
    assert(fresh.events.size() == 1);
    assert(fresh.events[0].key == 44);
    assert(dispatcher.stop(1000) == cyberdeck_keyboard_dispatch::stop_result::ack);
}

/* Callback stale apos o ACK: nao entrega na sessao nova, nao faz UAF e o token
 * do evento descartado fica `cancelled` (nunca `delivered`). */
static void test_typed_stop_stale_callback_is_safe_and_not_delivered() {
    reset_host();
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    gated_capture session;
    assert(dispatcher.start(receive_gated, &session));
    cyberdeck_keyboard_dispatch::submission sub{};
    assert(dispatcher.submit_reporting("x", 1, 0, 0, true, &sub) == cyberdeck_keyboard_dispatch::submit_result::queued);
    assert(sub.token != 0);

    std::thread callback([] { assert(lv_shim_run_one_async()); });
    {
        std::unique_lock<std::mutex> lock(session.mutex);
        session.changed.wait(lock, [&] { return session.entered; });
    }
    assert(dispatcher.stop(0) == cyberdeck_keyboard_dispatch::stop_result::timeout);
    {
        std::lock_guard<std::mutex> lock(session.mutex);
        session.release = true;
    }
    session.changed.notify_all();
    callback.join();
    assert(dispatcher.stop(1000) == cyberdeck_keyboard_dispatch::stop_result::ack);
    /* Token do callback que rodou na sessao antiga: entregue uma unica vez. */
    assert(dispatcher.delivery_of(sub.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);

    capture fresh;
    assert(dispatcher.start(receive, &fresh));
    session.events.clear();
    assert(dispatcher.submit_reporting("y", 1, 0, 0, false));
    drain_async();
    assert(fresh.events.size() == 1); /* so o evento novo */
    assert(session.events.empty());   /* callback stale nao rodou de novo */
    assert(dispatcher.stop(1000) == cyberdeck_keyboard_dispatch::stop_result::ack);
}

/* Tester K: com o mutex da fila RETIDO por outra thread, o stop ainda precisa
 * (1) fechar a admissao ANTES de esperar e (2) respeitar o deadline (nunca
 * portMAX_DELAY), retendo tudo e exigindo retry ACK. */
static void test_typed_stop_is_bounded_while_queue_mutex_is_held() {
    reset_host();
    capture session;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &session));
    SemaphoreHandle_t held = cyberdeck_keyboard_dispatch::mutex_for_test();
    assert(held != nullptr);
    assert(xSemaphoreTake(held, portMAX_DELAY) == pdTRUE); /* outra thread/owner */

    std::atomic<int> rc{-1};
    std::atomic<long> elapsed_ms{-1};
    std::thread stopper([&] {
        const auto begin = std::chrono::steady_clock::now();
        rc.store(static_cast<int>(dispatcher.stop(50)));
        elapsed_ms.store(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count());
    });
    /* Admissao fechada ANTES da espera: submit remoto e recusado sem fila. */
    bool rejected = false;
    for (int i = 0; i < 200 && !rejected; ++i) {
        cyberdeck_keyboard_dispatch::submission sub{};
        rejected = dispatcher.submit_reporting("z", 1, 0, 0, false, &sub) ==
                       cyberdeck_keyboard_dispatch::submit_result::unavailable &&
                   sub.token == 0;
        if (!rejected)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(rejected);
    stopper.join();
    assert(rc.load() == static_cast<int>(cyberdeck_keyboard_dispatch::stop_result::timeout));
    assert(elapsed_ms.load() >= 0 && elapsed_ms.load() <= 250); /* bounded, longe de infinito */
    assert(!dispatcher.start(receive, &session));               /* start proibido com stop pendente */
    assert(dispatcher.stop(0) == cyberdeck_keyboard_dispatch::stop_result::timeout);

    xSemaphoreGive(held); /* libera o mutex: retry bounded conclui */
    assert(dispatcher.stop(1000) == cyberdeck_keyboard_dispatch::stop_result::ack);
    assert(dispatcher.start(receive, &session));
    assert(dispatcher.stop(1000) == cyberdeck_keyboard_dispatch::stop_result::ack);
}

static void test_duplicate_callback_cannot_claim_a_reused_ticket() {
    reset_host();
    capture capture;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &capture));
    dispatcher.submit(nullptr, 0, 0, 61);
    auto &calls = lv_shim_async_calls();
    assert(calls.size() == 1);
    const auto stale = calls.front();
    assert(lv_shim_run_one_async());

    dispatcher.submit(nullptr, 0, 0, 62);
    assert(lv_shim_pending_async_calls() == 1);
    // Simulate duplicate invocation of the already completed LVGL callback.
    stale.callback(stale.parameter);
    assert(capture.events.size() == 1);
    assert(capture.events[0].key == 61);
    assert(lv_shim_pending_async_calls() == 1);
    assert(lv_shim_run_one_async());
    assert(capture.events.size() == 2);
    assert(capture.events[1].key == 62);
    dispatcher.stop();
}

static void test_ticket_exhaustion_fails_closed_until_stale_callbacks_retire() {
    reset_host();
    capture capture;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &capture));
    for (std::uint32_t key = 1; key <= 8; ++key)
        dispatcher.submit(nullptr, 0, 0, key);
    assert(lv_shim_pending_async_calls() == 8);
    dispatcher.stop();

    assert(dispatcher.start(receive, &capture));
    dispatcher.submit(nullptr, 0, 0, 99);
    assert(lv_shim_pending_async_calls() == 8);
    assert(capture.events.empty());
    drain_async();
    dispatcher.submit(nullptr, 0, 0, 100);
    assert(lv_shim_pending_async_calls() == 1);
    drain_async();
    assert(capture.events.size() == 1);
    assert(capture.events[0].key == 100);
    dispatcher.stop();
}

static void test_ticket_identity_uintptr_limit_fails_closed_without_reuse() {
    reset_host();
    capture capture;
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(UINTPTR_MAX);
    assert(dispatcher.start(receive, &capture));

    dispatcher.submit(nullptr, 0, 0, 71);
    assert(lv_shim_pending_async_calls() == 1);
    auto snapshot = cyberdeck_keyboard_dispatch::snapshot_for_test();
    assert(snapshot.first_in_use);
    assert(snapshot.first_identity == UINTPTR_MAX);
    assert(snapshot.identity_exhausted);
    assert(snapshot.queue_active);
    assert(!snapshot.queue_empty);

    auto &calls = lv_shim_async_calls();
    const auto last_admissible = calls.front();
    dispatcher.submit(nullptr, 0, 0, 72);
    assert(lv_shim_pending_async_calls() == 1);
    snapshot = cyberdeck_keyboard_dispatch::snapshot_for_test();
    assert(!snapshot.queue_empty);
    assert(snapshot.first_identity == UINTPTR_MAX);

    assert(lv_shim_run_one_async());
    assert(capture.events.size() == 1 && capture.events[0].key == 71);
    snapshot = cyberdeck_keyboard_dispatch::snapshot_for_test();
    assert(!snapshot.first_in_use);
    assert(snapshot.queue_empty);

    dispatcher.submit(nullptr, 0, 0, 73);
    assert(lv_shim_pending_async_calls() == 0);
    snapshot = cyberdeck_keyboard_dispatch::snapshot_for_test();
    assert(snapshot.queue_empty);
    assert(snapshot.active_tickets == 0);
    last_admissible.callback(last_admissible.parameter);
    assert(capture.events.size() == 1);
    assert(cyberdeck_keyboard_dispatch::snapshot_for_test().queue_empty);
    dispatcher.stop();
    assert(!cyberdeck_keyboard_dispatch::snapshot_for_test().queue_active);
}

/* TEST-INPUT-FENCE-ORIGIN (NEG-INPUT-FENCE-01/02): a origem e atribuida pelo
 * dispatcher, nunca pelo chamador.  `submit_physical` (header privado) produz
 * `physical`; `submit_reporting` e o alias `submit` produzem `remote`. */
static void test_origin_is_recorded_per_event() {
    reset_host();
    capture capture;
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &capture));

    assert(dispatcher.submit("a", 1, 0, 0));
    assert(dispatcher.submit_reporting("b", 1, 0, 0, false));
    assert(cyberdeck_keyboard_dispatch::submit_physical(nullptr, 0, 0, 0x1B));

    const auto queued = dispatcher.pending();
    assert(queued.total == 3);
    assert(queued.physical == 1);
    assert(queued.remote == 2);

    drain_async();
    assert(capture.events.size() == 3);
    assert(capture.events[0].origin == event_origin::remote);
    assert(capture.events[1].origin == event_origin::remote);
    assert(capture.events[2].origin == event_origin::physical);
    assert(capture.events[2].key == 0x1B);
    assert(dispatcher.pending().total == 0);
    dispatcher.stop();
}

/* TEST-INPUT-FENCE-DRAIN (NEG-INPUT-FENCE-01/04): o dreno seletivo remove apenas
 * `remote`, completa o ticket reportado sem depender do pump e preserva o
 * Enter/Esc fisico enfileirado para o modal. */
static void test_selective_drain_keeps_physical_and_releases_reported_remote() {
    reset_host();
    capture capture;
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    assert(dispatcher.start(receive, &capture));

    assert(dispatcher.submit_reporting("rm", 2, 0, 0, true));
    assert(cyberdeck_keyboard_dispatch::submit_physical(nullptr, 0, 0, 0x1B));
    assert(dispatcher.submit_reporting("tail", 4, 0, 0, false));
    assert(dispatcher.pending().total == 3);
    assert(dispatcher.pending().physical == 1);
    assert(dispatcher.pending().remote == 2);

    const auto drained = dispatcher.drain_remote_pending();
    assert(drained.discarded_remote == 2);
    assert(drained.kept_physical == 1);
    /* O ticket reportado do evento remoto descartado ja foi completado. */
    assert(dispatcher.wait_delivered(0));
    assert(dispatcher.pending().total == 1);
    assert(dispatcher.pending().physical == 1);

    drain_async();
    assert(capture.events.size() == 1);
    assert(capture.events[0].origin == event_origin::physical);
    assert(capture.events[0].key == 0x1B);

    /* Sem fence / sem remote pendente o dreno e no-op. */
    const auto again = dispatcher.drain_remote_pending();
    assert(again.discarded_remote == 0);
    assert(again.kept_physical == 0);
    dispatcher.stop();
}

/* --- D1: admissao remota injetavel + token/resultado por evento ----------- */

struct admission_hook {
    std::atomic<bool> allow{true};
};

/* Estatico de proposito: em producao o contexto do hook e a politica da UI,
 * que vive por todo o boot; o dispatcher nao assume ownership do ponteiro. */
static admission_hook g_admission_hook;

static bool admission_hook_fn(void *context) {
    return static_cast<admission_hook *>(context)->allow.load(std::memory_order_acquire);
}

/* TEST-PORTAL-INPUT-FENCE-01 (NEG-INPUT-D1-01/07/09): hook armado nega o remoto
 * ANTES de alocar/enfileirar; sem handler, sem ticket, sem s_done consumido;
 * hook ausente/allow mantem o comportamento normal e o token/entrega. */
static void test_remote_admission_hook_blocks_before_queue() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(500, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    admission_hook &hook = g_admission_hook;
    assert(dispatcher.start(receive, &capture));
    hook.allow.store(true);
    dispatcher.set_remote_admission(admission_hook_fn, &hook);

    /* O shim host nao modela o semaforo legacy (take sempre pdTRUE); a prova de
     * "reject nao consome s_done" fica no estado observavel: zero async e zero
     * ticket alocado. */
    hook.allow.store(false);
    const auto before = cyberdeck_keyboard_dispatch::snapshot_for_test();
    cyberdeck_keyboard_dispatch::submission submission{0xdead};
    assert(dispatcher.submit_reporting("x", 1, 0, 0, true, &submission) ==
           cyberdeck_keyboard_dispatch::submit_result::rejected_fenced);
    assert(submission.token == 0);
    assert(lv_shim_pending_async_calls() == 0);
    assert(cyberdeck_keyboard_dispatch::snapshot_for_test().active_tickets == before.active_tickets);

    hook.allow.store(true);
    assert(dispatcher.submit_reporting("y", 1, 0, 0, true, &submission) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    assert(submission.token != 0);
    assert(dispatcher.delivery_of(submission.token) == cyberdeck_keyboard_dispatch::delivery_result::pending);
    drain_async();
    assert(dispatcher.delivery_of(submission.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    assert(dispatcher.wait_delivered(submission.token, 50) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    assert(capture.events.size() == 1 && capture.events[0].origin == event_origin::remote);
    dispatcher.set_remote_admission(nullptr, nullptr);
    dispatcher.stop();
}

/* TEST-PORTAL-INPUT-FENCE-02 (NEG-INPUT-D1-05): recheck sob o mutex antes de
 * invocar; handler remoto nao roda depois do arm e o token fecha denied_fenced. */
static void test_remote_inflight_recheck_denies_before_handler() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(600, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    admission_hook &hook = g_admission_hook;
    assert(dispatcher.start(receive, &capture));
    hook.allow.store(true);
    dispatcher.set_remote_admission(admission_hook_fn, &hook);
    cyberdeck_keyboard_dispatch::submission submission{};
    assert(dispatcher.submit_reporting("z", 1, 0, 0, true, &submission) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    hook.allow.store(false);
    drain_async();
    assert(capture.events.empty());
    assert(dispatcher.delivery_of(submission.token) == cyberdeck_keyboard_dispatch::delivery_result::denied_fenced);
    assert(dispatcher.wait_delivered(submission.token, 50) ==
           cyberdeck_keyboard_dispatch::delivery_result::denied_fenced);
    dispatcher.stop();
}

/* TEST-PORTAL-INPUT-FENCE-02 (NEG-INPUT-D1-03/04/06/09): dreno marca cada token
 * `cancelled` (waiter isolado), nao coalesce resultados, preserva o fisico e o
 * timeout e bounded sem reenvio. */
static void test_drain_cancels_tokens_and_wait_timeout_is_bounded() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(700, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    admission_hook &hook = g_admission_hook;
    assert(dispatcher.start(receive, &capture));
    hook.allow.store(true);
    dispatcher.set_remote_admission(admission_hook_fn, &hook);

    cyberdeck_keyboard_dispatch::submission a{};
    cyberdeck_keyboard_dispatch::submission b{};
    assert(dispatcher.submit_reporting("a", 1, 0, 0, true, &a) == cyberdeck_keyboard_dispatch::submit_result::queued);
    assert(dispatcher.submit_reporting("b", 1, 0, 0, true, &b) == cyberdeck_keyboard_dispatch::submit_result::queued);
    assert(cyberdeck_keyboard_dispatch::submit_physical(nullptr, 0, 0, 0x1B));
    assert(a.token != b.token);

    /* Timeout bounded: sem conclusao, nao reenvia e nao consome o resultado. */
    assert(dispatcher.wait_delivered(a.token, 2) == cyberdeck_keyboard_dispatch::delivery_result::timeout);
    assert(lv_shim_pending_async_calls() == 3);

    hook.allow.store(false);
    const auto drained = dispatcher.drain_remote_pending();
    assert(drained.discarded_remote == 2 && drained.kept_physical == 1);
    assert(dispatcher.wait_delivered(a.token, 50) == cyberdeck_keyboard_dispatch::delivery_result::cancelled);
    assert(dispatcher.wait_delivered(b.token, 50) == cyberdeck_keyboard_dispatch::delivery_result::cancelled);
    assert(dispatcher.delivery_of(a.token) == cyberdeck_keyboard_dispatch::delivery_result::cancelled);
    assert(dispatcher.delivery_of(0) == cyberdeck_keyboard_dispatch::delivery_result::invalid);
    assert(dispatcher.wait_delivered(0, 10) == cyberdeck_keyboard_dispatch::delivery_result::invalid);
    assert(dispatcher.wait_delivered(0xffffffffu, 10) == cyberdeck_keyboard_dispatch::delivery_result::invalid);

    drain_async();
    assert(capture.events.size() == 1 && capture.events[0].origin == event_origin::physical);
    dispatcher.stop();
}

/* NEG-INPUT-D1-01/09: token monotono nao nulo com wrap que nunca reutiliza e
 * falha fechada quando o espaco acaba. */
static void test_token_wrap_and_exhaustion_fail_closed() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(0, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    assert(dispatcher.start(receive, &capture));
    cyberdeck_keyboard_dispatch::submission from_zero{};
    assert(dispatcher.submit_reporting("z", 1, 0, 0, false, &from_zero) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    assert(from_zero.token == 1); /* 0 nunca e token */
    drain_async();
    dispatcher.stop();

    cyberdeck_keyboard_dispatch::seed_token_for_test(0xffffffffu, false);
    assert(dispatcher.start(receive, &capture));
    cyberdeck_keyboard_dispatch::submission last{};
    assert(dispatcher.submit_reporting("u", 1, 0, 0, false, &last) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    assert(last.token == 0xffffffffu);
    cyberdeck_keyboard_dispatch::submission exhausted{0xdead};
    assert(dispatcher.submit_reporting("v", 1, 0, 0, false, &exhausted) ==
           cyberdeck_keyboard_dispatch::submit_result::unavailable);
    assert(exhausted.token == 0);
    drain_async();
    dispatcher.stop();
}

/* NEG-INPUT-D1-04/09: exact retained capacity is 32 completed-unconsumed
 * results; the 33rd token submission must fail before ticket/queue/async and a
 * release must free exactly one slot. */
static void test_completion_capacity_32_completed_and_release() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(3000, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    assert(dispatcher.start(receive, &capture));

    std::vector<cyberdeck_keyboard_dispatch::submission> tokens;
    for (int index = 0; index < 32; ++index) {
        cyberdeck_keyboard_dispatch::submission submitted{};
        assert(dispatcher.submit_reporting("x", 1, 0, 0, false, &submitted) ==
               cyberdeck_keyboard_dispatch::submit_result::queued);
        tokens.push_back(submitted);
        drain_async();
        assert(dispatcher.delivery_of(submitted.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    }
    cyberdeck_keyboard_dispatch::submission overflow{0xdead};
    const auto overflow_result = dispatcher.submit_reporting("y", 1, 0, 0, false, &overflow);
    if (overflow_result != cyberdeck_keyboard_dispatch::submit_result::unavailable)
        std::cerr << "capacity overflow: result=" << static_cast<int>(overflow_result) << " token=" << overflow.token
                  << " first=" << static_cast<int>(dispatcher.delivery_of(tokens.front().token))
                  << " async=" << lv_shim_pending_async_calls() << "\n";
    assert(overflow_result == cyberdeck_keyboard_dispatch::submit_result::unavailable);
    assert(overflow.token == 0);
    assert(lv_shim_pending_async_calls() == 0);
    assert(dispatcher.pending().total == 0);

    assert(dispatcher.release(tokens.front().token));
    assert(!dispatcher.release(tokens.front().token));
    assert(dispatcher.delivery_of(tokens.front().token) == cyberdeck_keyboard_dispatch::delivery_result::invalid);
    cyberdeck_keyboard_dispatch::submission next{};
    assert(dispatcher.submit_reporting("z", 1, 0, 0, false, &next) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    drain_async();
    assert(dispatcher.delivery_of(next.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    dispatcher.stop();
}

/* NEG-INPUT-D1-09: queue/tickets bound concurrent pending to 8 (completion
 * capacity 32 only retains results); the 9th pending submit fails closed with no
 * extra async, pending results cannot be released, and final ones can. */
static void test_pending_capacity_is_queue_bound_and_release_rules() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(4000, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    assert(dispatcher.start(receive, &capture));

    std::vector<cyberdeck_keyboard_dispatch::submission> tokens;
    for (int index = 0; index < 8; ++index) {
        cyberdeck_keyboard_dispatch::submission submitted{};
        assert(dispatcher.submit_reporting("p", 1, 0, 0, false, &submitted) ==
               cyberdeck_keyboard_dispatch::submit_result::queued);
        tokens.push_back(submitted);
    }
    assert(lv_shim_pending_async_calls() == 8);
    assert(dispatcher.pending().total == 8);
    cyberdeck_keyboard_dispatch::submission ninth{0xdead};
    assert(dispatcher.submit_reporting("q", 1, 0, 0, false, &ninth) ==
           cyberdeck_keyboard_dispatch::submit_result::unavailable);
    assert(ninth.token == 0);
    assert(lv_shim_pending_async_calls() == 8);
    for (const auto &token : tokens)
        assert(!dispatcher.release(token.token));
    assert(!dispatcher.release(0));
    assert(!dispatcher.release(0xdeadbeefu));

    drain_async();
    for (const auto &token : tokens) {
        assert(dispatcher.delivery_of(token.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
        assert(dispatcher.release(token.token));
        assert(!dispatcher.release(token.token));
        assert(dispatcher.delivery_of(token.token) == cyberdeck_keyboard_dispatch::delivery_result::invalid);
    }
    dispatcher.stop();
}

/* NEG-INPUT-D1-04: a released slot reused by a newer token never resurrects the
 * old token and keeps the new one independent. */
static void test_released_slot_reuse_does_not_resurrect_old_token() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(5000, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    assert(dispatcher.start(receive, &capture));

    cyberdeck_keyboard_dispatch::submission old{};
    assert(dispatcher.submit_reporting("o", 1, 0, 0, false, &old) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    drain_async();
    assert(dispatcher.release(old.token));
    cyberdeck_keyboard_dispatch::submission fresh{};
    assert(dispatcher.submit_reporting("n", 1, 0, 0, false, &fresh) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    assert(fresh.token != old.token);
    assert(dispatcher.delivery_of(old.token) == cyberdeck_keyboard_dispatch::delivery_result::invalid);
    assert(dispatcher.delivery_of(fresh.token) == cyberdeck_keyboard_dispatch::delivery_result::pending);
    drain_async();
    assert(dispatcher.delivery_of(fresh.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    assert(dispatcher.release(fresh.token));
    dispatcher.stop();
}

/* NEG-INPUT-D1-04/09: start/stop finalize pending tokens as cancelled but never
 * evict retained results; capacity stays reserved across sessions until release. */
static void test_start_stop_do_not_evict_retained_results() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(6000, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    assert(dispatcher.start(receive, &capture));

    std::vector<cyberdeck_keyboard_dispatch::submission> tokens;
    for (int index = 0; index < 32; ++index) {
        cyberdeck_keyboard_dispatch::submission submitted{};
        assert(dispatcher.submit_reporting("x", 1, 0, 0, false, &submitted) ==
               cyberdeck_keyboard_dispatch::submit_result::queued);
        tokens.push_back(submitted);
        drain_async();
        assert(dispatcher.delivery_of(submitted.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    }
    dispatcher.stop();
    assert(dispatcher.delivery_of(tokens.front().token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    assert(dispatcher.start(receive, &capture));
    assert(dispatcher.delivery_of(tokens.front().token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    cyberdeck_keyboard_dispatch::submission denied{0xdead};
    assert(dispatcher.submit_reporting("y", 1, 0, 0, false, &denied) ==
           cyberdeck_keyboard_dispatch::submit_result::unavailable);
    assert(denied.token == 0);
    assert(dispatcher.release(tokens.front().token));
    cyberdeck_keyboard_dispatch::submission accepted{};
    assert(dispatcher.submit_reporting("z", 1, 0, 0, false, &accepted) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    drain_async();
    assert(dispatcher.delivery_of(accepted.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    assert(dispatcher.release(accepted.token));
    dispatcher.stop();

    /* A pending token becomes cancelled on stop and is retained across start. */
    assert(dispatcher.start(receive, &capture));
    cyberdeck_keyboard_dispatch::submission pending{};
    assert(dispatcher.submit_reporting("p", 1, 0, 0, false, &pending) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    dispatcher.stop();
    assert(dispatcher.delivery_of(pending.token) == cyberdeck_keyboard_dispatch::delivery_result::cancelled);
    assert(dispatcher.start(receive, &capture));
    assert(dispatcher.delivery_of(pending.token) == cyberdeck_keyboard_dispatch::delivery_result::cancelled);
    assert(dispatcher.release(pending.token));
    assert(dispatcher.delivery_of(pending.token) == cyberdeck_keyboard_dispatch::delivery_result::invalid);
    dispatcher.stop();
}

/* NEG-INPUT-D1-04 (sticky): a completed token whose waiter has not consumed the
 * result must not be evicted by later submissions.  A bounded ring of 8 cannot
 * recycle a completed slot into `invalid` while the sticky result is owed. */
static void test_completed_token_result_is_not_evicted_by_ring_pressure() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(1000, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    assert(dispatcher.start(receive, &capture));

    std::vector<cyberdeck_keyboard_dispatch::submission> tokens;
    for (int index = 0; index < 8; ++index) {
        cyberdeck_keyboard_dispatch::submission submitted{};
        assert(dispatcher.submit_reporting("x", 1, 0, 0, false, &submitted) ==
               cyberdeck_keyboard_dispatch::submit_result::queued);
        tokens.push_back(submitted);
        drain_async();
        assert(dispatcher.delivery_of(submitted.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    }
    cyberdeck_keyboard_dispatch::submission extra{};
    assert(dispatcher.submit_reporting("y", 1, 0, 0, false, &extra) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    const auto first_after_pressure = dispatcher.delivery_of(tokens.front().token);
    if (first_after_pressure != cyberdeck_keyboard_dispatch::delivery_result::delivered)
        std::cerr << "completed token evicted: result=" << static_cast<int>(first_after_pressure) << "\n";
    assert(first_after_pressure == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    drain_async();
    dispatcher.stop();
}

/* NEG-INPUT-D1-04: two concurrent waiters receive their own sticky result
 * (delivered vs cancelled) without the legacy binary `s_done` coalescing. */
static void test_two_concurrent_waiters_get_their_own_token_result() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(2000, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    assert(dispatcher.start(receive, &capture));

    cyberdeck_keyboard_dispatch::submission delivered{};
    assert(dispatcher.submit_reporting("a", 1, 0, 0, false, &delivered) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    drain_async();
    cyberdeck_keyboard_dispatch::submission cancelled{};
    assert(dispatcher.submit_reporting("b", 1, 0, 0, false, &cancelled) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    assert(dispatcher.drain_remote_pending().discarded_remote == 1);

    std::atomic<int> delivered_ok{0};
    std::atomic<int> cancelled_ok{0};
    std::thread first([&] {
        if (dispatcher.wait_delivered(delivered.token, 100) == cyberdeck_keyboard_dispatch::delivery_result::delivered)
            ++delivered_ok;
    });
    std::thread second([&] {
        if (dispatcher.wait_delivered(cancelled.token, 100) == cyberdeck_keyboard_dispatch::delivery_result::cancelled)
            ++cancelled_ok;
    });
    first.join();
    second.join();
    assert(delivered_ok.load() == 1);
    assert(cancelled_ok.load() == 1);
    dispatcher.stop();
}

/* TEST-PORTAL-INPUT-FENCE-02 (NEG-INPUT-D1-04/06/09): slots de resultado nunca
 * sao evictados; capacidade/limpeza e release explicito sao fail-closed. */
static void test_completion_release_pending_capacity_and_waiters() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(900, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    assert(dispatcher.start(receive, &capture));

    std::vector<cyberdeck_keyboard_dispatch::submission> tokens;
    for (int index = 0; index < 8; ++index) {
        cyberdeck_keyboard_dispatch::submission submitted{};
        assert(dispatcher.submit_reporting("p", 1, 0, 0, false, &submitted) ==
               cyberdeck_keyboard_dispatch::submit_result::queued);
        tokens.push_back(submitted);
    }
    /* 8 eventos ativos: o 9o falha fechado sem ticket/fila/async. */
    cyberdeck_keyboard_dispatch::submission extra{0xdead};
    assert(dispatcher.submit_reporting("q", 1, 0, 0, false, &extra) ==
           cyberdeck_keyboard_dispatch::submit_result::unavailable);
    assert(extra.token == 0);
    assert(lv_shim_pending_async_calls() == 8);
    /* Pendente nunca pode ser liberado. */
    assert(!dispatcher.release(tokens.front().token));

    drain_async();
    for (const auto &submitted : tokens) {
        assert(dispatcher.delivery_of(submitted.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    }
    /* Release: token 0/desconhecido/repetido sao fail-safe. */
    assert(!dispatcher.release(0));
    assert(!dispatcher.release(0xfffffffeu));
    assert(dispatcher.release(tokens.front().token));
    assert(!dispatcher.release(tokens.front().token));
    assert(dispatcher.delivery_of(tokens.front().token) == cyberdeck_keyboard_dispatch::delivery_result::invalid);

    /* Depois do release um novo token e aceito. */
    cyberdeck_keyboard_dispatch::submission fresh{};
    assert(dispatcher.submit_reporting("r", 1, 0, 0, true, &fresh) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    assert(fresh.token != 0);
    drain_async();
    std::atomic<int> delivered{0};
    std::thread first([&] {
        if (dispatcher.wait_delivered(fresh.token, 100000) == cyberdeck_keyboard_dispatch::delivery_result::delivered)
            ++delivered;
    });
    std::thread second([&] {
        if (dispatcher.wait_delivered(fresh.token, 100000) == cyberdeck_keyboard_dispatch::delivery_result::delivered)
            ++delivered;
    });
    first.join();
    second.join();
    assert(delivered.load() == 2);
    assert(dispatcher.release(fresh.token));
    dispatcher.stop();
}

/* NEG-INPUT-D1-04/09: capacidade sticky exata (token == 0 = livre).  Com 32
 * resultados entregues e NAO consumidos o 33o submit falha fechado; o release
 * explicito devolve o slot e preserva os demais. */
static void test_completion_capacity_32_fails_closed_until_release() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(2000, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    assert(dispatcher.start(receive, &capture));

    std::vector<cyberdeck_keyboard_dispatch::submission> tokens;
    for (int index = 0; index < 32; ++index) {
        cyberdeck_keyboard_dispatch::submission submitted{};
        assert(dispatcher.submit_reporting("x", 1, 0, 0, false, &submitted) ==
               cyberdeck_keyboard_dispatch::submit_result::queued);
        tokens.push_back(submitted);
        drain_async();
        assert(dispatcher.delivery_of(submitted.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    }
    cyberdeck_keyboard_dispatch::submission extra{0xdead};
    assert(dispatcher.submit_reporting("y", 1, 0, 0, false, &extra) ==
           cyberdeck_keyboard_dispatch::submit_result::unavailable);
    assert(extra.token == 0);
    assert(dispatcher.delivery_of(tokens.front().token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);

    assert(dispatcher.release(tokens.front().token));
    assert(dispatcher.delivery_of(tokens.front().token) == cyberdeck_keyboard_dispatch::delivery_result::invalid);
    cyberdeck_keyboard_dispatch::submission reused{};
    assert(dispatcher.submit_reporting("z", 1, 0, 0, false, &reused) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    assert(reused.token != 0 && reused.token != tokens.front().token);
    drain_async();
    assert(dispatcher.delivery_of(reused.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    dispatcher.stop();
}

struct admission_gate {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool release = false;
    bool deny = false;
};

static bool gated_admission(void *context) {
    auto &gate = *static_cast<admission_gate *>(context);
    std::unique_lock<std::mutex> lock(gate.mutex);
    gate.entered = true;
    gate.changed.notify_all();
    gate.changed.wait(lock, [&] { return gate.release; });
    return !gate.deny;
}

/* NEG-INPUT-D1-02/09 (real mutex): while an admission hook holds the queue
 * mutex, delivery_of reports busy (not invalid) and wait_delivered stays bounded
 * instead of collapsing; after release the sticky result is still delivered. */
static void test_real_mutex_reports_busy_and_wait_is_bounded() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(7000, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    assert(dispatcher.start(receive, &capture));

    cyberdeck_keyboard_dispatch::submission delivered{};
    assert(dispatcher.submit_reporting("a", 1, 0, 0, false, &delivered) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    drain_async();
    assert(dispatcher.delivery_of(delivered.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);

    admission_gate gate;
    dispatcher.set_remote_admission(gated_admission, &gate);
    cyberdeck_keyboard_dispatch::submission second{};
    std::atomic<int> second_result{99};
    std::thread submitter(
        [&] { second_result.store(static_cast<int>(dispatcher.submit_reporting("b", 1, 0, 0, false, &second))); });
    {
        std::unique_lock<std::mutex> lock(gate.mutex);
        gate.changed.wait(lock, [&] { return gate.entered; });
    }
    assert(dispatcher.delivery_of(delivered.token) == cyberdeck_keyboard_dispatch::delivery_result::busy);
    assert(dispatcher.wait_delivered(delivered.token, 1) == cyberdeck_keyboard_dispatch::delivery_result::timeout);
    {
        std::lock_guard<std::mutex> lock(gate.mutex);
        gate.release = true;
    }
    gate.changed.notify_all();
    submitter.join();
    assert(second_result.load() == static_cast<int>(cyberdeck_keyboard_dispatch::submit_result::queued));
    drain_async();
    assert(dispatcher.delivery_of(second.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    assert(dispatcher.delivery_of(delivered.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    assert(dispatcher.release(delivered.token));
    assert(dispatcher.release(second.token));
    dispatcher.stop();
}

/* NEG-INPUT-D1-02 (arm x submit under the real mutex): deny becomes visible
 * while a submission is inside the hook; it is rejected, and every later submit
 * is rejected without queue/async. */
static void test_real_mutex_deny_before_submit_admission() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(8000, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    assert(dispatcher.start(receive, &capture));

    admission_gate gate;
    dispatcher.set_remote_admission(gated_admission, &gate);
    cyberdeck_keyboard_dispatch::submission first{};
    std::atomic<int> first_result{99};
    std::thread submitter(
        [&] { first_result.store(static_cast<int>(dispatcher.submit_reporting("a", 1, 0, 0, false, &first))); });
    {
        std::unique_lock<std::mutex> lock(gate.mutex);
        gate.changed.wait(lock, [&] { return gate.entered; });
    }
    {
        std::lock_guard<std::mutex> lock(gate.mutex);
        gate.deny = true;
        gate.release = true;
    }
    gate.changed.notify_all();
    submitter.join();
    assert(first_result.load() == static_cast<int>(cyberdeck_keyboard_dispatch::submit_result::rejected_fenced));
    assert(first.token == 0);
    cyberdeck_keyboard_dispatch::submission second{0xdead};
    assert(dispatcher.submit_reporting("b", 1, 0, 0, false, &second) ==
           cyberdeck_keyboard_dispatch::submit_result::rejected_fenced);
    assert(second.token == 0);
    assert(lv_shim_pending_async_calls() == 0);
    dispatcher.stop();
}

/* NEG-INPUT-D1-03/04 (real mutex): drain cancels queued remote tokens; their
 * stale async callbacks later find no ticket and cannot mark delivered. */
static void test_real_mutex_drain_then_stale_async_stays_cancelled() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(9000, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    capture capture;
    assert(dispatcher.start(receive, &capture));

    cyberdeck_keyboard_dispatch::submission first{};
    cyberdeck_keyboard_dispatch::submission second{};
    assert(dispatcher.submit_reporting("a", 1, 0, 0, false, &first) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    assert(dispatcher.submit_reporting("b", 1, 0, 0, false, &second) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    assert(lv_shim_pending_async_calls() == 2);
    assert(dispatcher.drain_remote_pending().discarded_remote == 2);
    assert(dispatcher.delivery_of(first.token) == cyberdeck_keyboard_dispatch::delivery_result::cancelled);
    assert(dispatcher.delivery_of(second.token) == cyberdeck_keyboard_dispatch::delivery_result::cancelled);
    drain_async();
    assert(dispatcher.delivery_of(first.token) == cyberdeck_keyboard_dispatch::delivery_result::cancelled);
    assert(dispatcher.delivery_of(second.token) == cyberdeck_keyboard_dispatch::delivery_result::cancelled);
    assert(dispatcher.release(first.token));
    assert(dispatcher.release(second.token));
    dispatcher.stop();
}

/* NEG-INPUT-D1-05 (real mutex): process_async releases the queue mutex before
 * the handler, so an in-flight handler leaves delivery_of pending (not busy and
 * no deadlock) and finalizes delivered after it returns. */
static void test_real_mutex_inflight_handler_is_outside_the_lock() {
    reset_host();
    cyberdeck_keyboard_dispatch::reset_for_test();
    cyberdeck_keyboard_dispatch::seed_ticket_identity_for_test(1);
    cyberdeck_keyboard_dispatch::seed_token_for_test(10000, false);
    cyberdeck_keyboard_dispatch::dispatcher dispatcher;
    gated_capture capture;
    assert(dispatcher.start(receive_gated, &capture));

    cyberdeck_keyboard_dispatch::submission token{};
    assert(dispatcher.submit_reporting("a", 1, 0, 0, false, &token) ==
           cyberdeck_keyboard_dispatch::submit_result::queued);
    std::thread worker([&] { (void)lv_shim_run_one_async(); });
    {
        std::unique_lock<std::mutex> lock(capture.mutex);
        capture.changed.wait(lock, [&] { return capture.entered; });
    }
    assert(dispatcher.delivery_of(token.token) == cyberdeck_keyboard_dispatch::delivery_result::pending);
    assert(dispatcher.drain_remote_pending().discarded_remote == 0);
    {
        std::lock_guard<std::mutex> lock(capture.mutex);
        capture.release = true;
    }
    capture.changed.notify_all();
    worker.join();
    assert(dispatcher.delivery_of(token.token) == cyberdeck_keyboard_dispatch::delivery_result::delivered);
    assert(dispatcher.release(token.token));
    dispatcher.stop();
}

/* K: o stop tipado deve ser bounded mesmo quando o mutex da fila esta retido
 * por um submit dentro do admission hook; portMAX_DELAY aqui viola o prazo e
 * pode deadlock sob display lock. */

int main() {
    test_callbacks_are_scheduled_and_fifo();
    test_bounded_overflow_drops_without_duplicate_delivery();
    test_reported_submission_confirms_consumption();
    test_reporting_submission_requires_started_dispatcher();
    test_schedule_failure_rolls_back_only_rejected_event();
    test_stop_releases_pending_events_once();
    test_invalidation_discards_old_generation_and_delivers_new_once();
    test_repeated_invalidation_and_reopen_do_not_retarget_stale_event();
    test_callback_from_stopped_generation_cannot_consume_reopened_event();
    test_submit_invalidation_linearization_orders();
    test_claimed_callback_stop_reopen_keeps_session_ownership();
    test_typed_stop_timeout_retains_then_retry_ack();
    test_typed_stop_stale_callback_is_safe_and_not_delivered();
    test_typed_stop_is_bounded_while_queue_mutex_is_held();
    test_duplicate_callback_cannot_claim_a_reused_ticket();
    test_ticket_exhaustion_fails_closed_until_stale_callbacks_retire();
    test_ticket_identity_uintptr_limit_fails_closed_without_reuse();
    test_origin_is_recorded_per_event();
    test_selective_drain_keeps_physical_and_releases_reported_remote();
    test_remote_admission_hook_blocks_before_queue();
    test_remote_inflight_recheck_denies_before_handler();
    test_drain_cancels_tokens_and_wait_timeout_is_bounded();
    test_token_wrap_and_exhaustion_fail_closed();
    test_completion_release_pending_capacity_and_waiters();
    test_completion_capacity_32_fails_closed_until_release();
    test_two_concurrent_waiters_get_their_own_token_result();
    test_completed_token_result_is_not_evicted_by_ring_pressure();
    test_pending_capacity_is_queue_bound_and_release_rules();
    test_released_slot_reuse_does_not_resurrect_old_token();
    test_start_stop_do_not_evict_retained_results();
    test_completion_capacity_32_completed_and_release();
    test_real_mutex_reports_busy_and_wait_is_bounded();
    test_real_mutex_deny_before_submit_admission();
    test_real_mutex_drain_then_stale_async_stays_cancelled();
    test_real_mutex_inflight_handler_is_outside_the_lock();
    test_typed_stop_is_bounded_while_queue_mutex_is_held();
    std::cout << "keyboard dispatch latency tests passed\n";
}
