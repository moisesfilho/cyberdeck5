#include "platform/display/cyberdeck_serial_click_injector.h"

#include "bsp/esp-bsp.h"
#include "esp_timer.h"
#include "lvgl.h"

#include <cstdio>

using cyberdeck_display_click::admission_paused;
using cyberdeck_display_click::click_at;
using cyberdeck_display_click::close_admission;
using cyberdeck_display_click::drain_pending;
using cyberdeck_display_click::drain_result;
using cyberdeck_display_click::pause_admission;
using cyberdeck_display_click::pause_for_serial_stop;
using cyberdeck_display_click::pending_generation;
using cyberdeck_display_click::quiesce_for_shutdown;
using cyberdeck_display_click::result;
using cyberdeck_display_click::resume_after_serial_start;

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

void physical_click(lv_event_t *) {
    ++clicked;
}

void delete_on_click(lv_event_t *event) {
    ++clicked;
    lv_obj_delete(event->target);
}

void test_burst_normal_stop_resume() {
    reset_target();
    reset_async();
    reset_click();
    for (int i = 0; i < 4; ++i)
        CHECK(click_at(10, 10) == result::scheduled);
    CHECK(click_at(10, 10) == result::backpressure);
    CHECK(lv_async_pending() == 4);
    CHECK(pause_for_serial_stop(1000, 1));
    CHECK(lv_async_pending() == 0);
    CHECK(resume_after_serial_start(1));
    CHECK(!admission_paused());
    CHECK(click_at(10, 10) == result::scheduled);
    CHECK(pause_for_serial_stop(1000, 2));
    CHECK(resume_after_serial_start(2));
    CHECK(!admission_paused());
}

void test_generation_mismatch_cannot_resume() {
    reset_target();
    reset_async();
    CHECK(click_at(10, 10) == result::scheduled);
    CHECK(pause_for_serial_stop(1000, 3));
    CHECK(pending_generation() == 3);
    CHECK(!resume_after_serial_start(4));
    CHECK(resume_after_serial_start(3));
    CHECK(!admission_paused());
}

void test_stop_after_getter_rejects_stale_epoch() {
    reset_target();
    reset_async();
    CHECK(click_at(10, 10) == result::scheduled);
    CHECK(pause_for_serial_stop(1000, 5));
    CHECK(pending_generation() == 5);
    pause_admission(); /* stop after the getter, before the resume */
    CHECK(!resume_after_serial_start(5));
    CHECK(admission_paused());
    CHECK(pause_for_serial_stop(1000, 6));
    CHECK(resume_after_serial_start(6));
    CHECK(!admission_paused());
}

void test_lock_timeout_retains_then_drains() {
    reset_target();
    reset_async();
    reset_click();
    CHECK(click_at(10, 10) == result::scheduled);
    g_display_lock_available = false;
    CHECK(!pause_for_serial_stop(1000, 7));
    g_display_lock_available = true;
    CHECK(lv_async_pending() == 1);
    CHECK(lv_async_run_one());
    CHECK(lv_async_pending() == 0);
    CHECK(clicked == 0);
    CHECK(pause_for_serial_stop(1000, 8));
    CHECK(resume_after_serial_start(8));
    CHECK(!admission_paused());
}

void test_ambiguous_cancel_retains_job() {
    reset_target();
    reset_async();
    reset_click();
    CHECK(click_at(10, 10) == result::scheduled);
    void (*callback)(void *) = nullptr;
    void *user_data = nullptr;
    CHECK(lv_async_begin_one(&callback, &user_data));
    CHECK(callback != nullptr);
    CHECK(!pause_for_serial_stop(1000, 9)); /* running -> cancel INVALID */
    CHECK(lv_async_pending() == 0);
    callback(user_data);
    lv_async_finish();
    CHECK(clicked == 0);
    CHECK(pause_for_serial_stop(1000, 10));
    CHECK(resume_after_serial_start(10));
    CHECK(!admission_paused());
}

void test_delete_during_click_has_no_uaf_or_quarantine() {
    reset_target();
    reset_async();
    reset_click();
    CHECK(click_at(10, 10) == result::scheduled);
    lv_obj_add_event_cb(&target, delete_on_click, LV_EVENT_CLICKED, nullptr);
    CHECK(lv_async_run_one());
    CHECK(clicked == 1);
    CHECK(target.deleted);
    CHECK(lv_async_pending() == 0);
    /* delete during the send must not quarantine: a clean pause still resumes. */
    CHECK(pause_for_serial_stop(1000, 11));
    CHECK(resume_after_serial_start(11));
    CHECK(!admission_paused());
}

void test_fence_physical_and_shutdown_sticky() {
    reset_target();
    reset_async();
    reset_click();
    CHECK(click_at(10, 10) == result::scheduled);
    close_admission();
    CHECK(lv_async_run_one());
    CHECK(clicked == 0);
    CHECK(lv_async_pending() == 0);

    reset_target();
    lv_obj_add_event_cb(&target, physical_click, LV_EVENT_CLICKED, nullptr);
    lv_obj_send_event(&target, LV_EVENT_CLICKED, nullptr);
    CHECK(clicked == 1); /* physical events are not globally gated */

    CHECK(click_at(10, 10) == result::fenced);
    CHECK(!resume_after_serial_start(1));
    CHECK(quiesce_for_shutdown(1000));
    CHECK(click_at(10, 10) == result::fenced);
    CHECK(!resume_after_serial_start(1));
}

} // namespace

/* DRAIN (A1): nao destrutivo.  Job enfileirado => timeout retendo (sem
 * cancelar/liberar/tocar alvo); apos o async consumir, novo drain ACK. */
void test_drain_timeout_retains_then_retry_acks() {
    reset_target();
    reset_async();
    reset_click();
    CHECK(drain_pending(0) == drain_result::timeout); /* saldo zero: fail-closed */
    CHECK(drain_pending(50) == drain_result::ack);    /* vazio => ACK imediato */

    CHECK(click_at(10, 10) == result::scheduled);     /* 1 job pendente/enfileirado */
    CHECK(drain_pending(5) == drain_result::timeout); /* retem o job */
    CHECK(lv_async_pending() == 1);                   /* nao cancelou nada */
    CHECK(clicked == 0);
    /* Consome o async (como o loop LVGL faria) e o drain passa a ACK. */
    CHECK(lv_async_run_one());
    CHECK(clicked == 1);
    CHECK(drain_pending(50) == drain_result::ack);
}

int main() {
    test_burst_normal_stop_resume();
    test_generation_mismatch_cannot_resume();
    test_stop_after_getter_rejects_stale_epoch();
    test_lock_timeout_retains_then_drains();
    test_ambiguous_cancel_retains_job();
    test_delete_during_click_has_no_uaf_or_quarantine();
    test_fence_physical_and_shutdown_sticky();
    std::printf("%s: click injector harness (%d checks, %d failures)\n", failures == 0 ? "PASS" : "FAIL", checks,
                failures);
    return failures == 0 ? 0 : 1;
}
