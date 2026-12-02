#include "apps/portal/cyberdeck_portal_lifecycle.h"

#ifdef ESP_PLATFORM

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>

#include "apps/image/cyberdeck_image_app.h"
#include "apps/music/cyberdeck_music_app.h"
#include "apps/ota/cyberdeck_ota.h"
#include "apps/portal/cyberdeck_portal_app.h"
#include "apps/portal/cyberdeck_portal_close_policy.h"
#include "apps/portal/cyberdeck_portal_close_runner.h"
#include "apps/portal/cyberdeck_portal_fault_injection.h"
#include "apps/portal/cyberdeck_portal_handoff.h"
#include "apps/portal/cyberdeck_portal_http.h"
#include "apps/portal/cyberdeck_portal_input_fence_ui.h"
#include "apps/screenshot/screenshot_server.h"
#include "apps/shell/cyberdeck_cat_worker.h"
#include "apps/shell/cyberdeck_completion_worker.h"
#include "apps/system/cyberdeck_service_ports.h"
#include "apps/system/cyberdeck_time_sync.h"
#include "apps/wifi/wifi_mgr.h"
#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "platform/display/cyberdeck_serial_click_injector.h"
#include "platform/display/cyberdeck_ui.h"
#include "platform/logging/event_log.h"
#include "platform/storage/cyberdeck_sd_io_coordinator.h"
#include "sdkconfig.h"

namespace cyberdeck_portal::lifecycle {
namespace {

constexpr const char *k_tag = "portal_lifecycle";
/* One global window for the whole sequence: every port receives what is left,
 * never a fresh budget. */
constexpr std::uint64_t k_open_budget_us = 15'000'000ULL;
constexpr std::uint32_t k_restore_timeout_ms = 2000;
/* Reopening the persistent log on the SD is slower than the other owners and
 * the FIRST resume call after a portal timed out on this card. Only this call
 * can turn the logger back to OPEN (its writer task just retries the file), so
 * one slow attempt would drop every later record: retry the call itself with a
 * bounded window instead of tolerating a paused logger. */
constexpr std::uint32_t k_log_resume_timeout_ms = 3000;
constexpr int k_log_resume_attempts = 3;
constexpr std::uint32_t k_log_resume_gap_ms = 1200;
/* Display-lock retries for the two surface transitions of a close. */
constexpr std::uint32_t k_surface_retry_gap_ms = 250;
/* Idle-tick retry period of a pending close (the worker polls every 200 ms). */
constexpr std::uint32_t k_pending_retry_ms = 1000;
constexpr std::uint32_t k_close_timeout_ms = 8000;
constexpr std::uint32_t k_worker_stack_bytes = 8192;
constexpr UBaseType_t k_worker_priority = 4;
/* The fence owner and the portal owner are opaque tokens of the coordinator. */
constexpr std::uint64_t k_portal_owner_token = 1;

enum class command : std::uint8_t { open, close };

ui_ports s_ports{};
QueueHandle_t s_queue = nullptr;
TaskHandle_t s_task = nullptr;
SemaphoreHandle_t s_sequence_done = nullptr;
TaskHandle_t s_sequence_task = nullptr;
handoff::orchestrator s_orchestrator{};
std::uint64_t s_fence_owner = 0;
/* Owners this activation actually stopped. Restoration acts only on these, so
 * a failure before a step never demands the resume of a service that was never
 * paused. A bit is cleared only when its resume is confirmed. */
enum : std::uint32_t {
    k_quiesced_input = 1u << 0,
    k_quiesced_http = 1u << 1,
    k_quiesced_ota = 1u << 2,
    k_quiesced_image = 1u << 3,
    k_quiesced_music = 1u << 4,
    k_quiesced_cat = 1u << 5,
    k_quiesced_completion = 1u << 6,
    k_quiesced_audit = 1u << 7,
    k_quiesced_ssh = 1u << 8,
    k_quiesced_time_sync = 1u << 9,
    k_quiesced_wifi = 1u << 10,
    k_quiesced_log = 1u << 11,
};
std::atomic<std::uint32_t> s_quiesced{0};
/* Owners whose resume failed in the last attempt: named on the terminal so a
 * pending close is diagnosable without a serial monitor. */
std::atomic<std::uint32_t> s_restore_failed{0};
/* A close that did not complete stays armed: the worker retries it on idle
 * ticks, independent of the UI, until every gate confirms. The runner owns both
 * decisions (release vs. pending, and when a retry is due) and is only touched
 * under s_finalize_mutex. */
close_runner::runner s_close_runner{};

std::uint32_t now_ms() {
    return static_cast<std::uint32_t>(pdTICKS_TO_MS(xTaskGetTickCount()));
}

#if CONFIG_CYBERDECK_PORTAL_FAULT_INJECTION
/* Diagnostics only: an explicitly armed fault, never a random one. The worker
 * takes one failure per close attempt, so `count` failures are consumed by
 * `count` attempts and the injection disarms itself. */
std::mutex s_fault_mutex;
fault_injection::state s_fault{};

bool fault_take(fault_injection::gate target) {
    std::lock_guard<std::mutex> lock(s_fault_mutex);
    return fault_injection::take(s_fault, target);
}
#endif

const char *owner_name(std::uint32_t bit) {
    switch (bit) {
    case k_quiesced_input:
        return "input";
    case k_quiesced_http:
        return "http";
    case k_quiesced_ota:
        return "ota";
    case k_quiesced_cat:
        return "cat";
    case k_quiesced_completion:
        return "completion";
    case k_quiesced_wifi:
        return "wifi";
    case k_quiesced_log:
        return "log";
    default:
        return "other";
    }
}

void note_quiesced(std::uint32_t bit) {
    s_quiesced.fetch_or(bit, std::memory_order_acq_rel);
}

bool resume_confirmed(std::uint32_t bit, bool ok) {
    if (ok)
        s_quiesced.fetch_and(~bit, std::memory_order_acq_rel);
    return ok;
}
std::atomic<bool> s_open_in_flight{false};
std::atomic<bool> s_portal_active{false};
std::atomic<bool> s_stopping{false};
std::mutex s_finalize_mutex;

struct sequence_start {
    handoff::worker_entry entry = nullptr;
    void *arg = nullptr;
};
sequence_start s_sequence_start{};

std::uint32_t remaining_ms(std::uint64_t remaining_us) {
    const std::uint64_t ms = remaining_us / 1000ULL;
    if (ms == 0)
        return 1; /* the orchestrator already rejected a zero budget */
    return ms > std::numeric_limits<std::uint32_t>::max() ? std::numeric_limits<std::uint32_t>::max()
                                                          : static_cast<std::uint32_t>(ms);
}

TickType_t ticks_for(std::uint32_t timeout_ms) {
    return pdMS_TO_TICKS(timeout_ms == 0 ? 1 : timeout_ms);
}

handoff::step_result verdict(bool ok) {
    return ok ? handoff::step_result::ok : handoff::step_result::failed;
}

/* ---- injected ports -------------------------------------------------- */

handoff::step_result port_input_fence(void *, std::uint64_t remaining_us) {
    const bool ok = cyberdeck_ui_portal_input_fence(remaining_ms(remaining_us));
    if (ok)
        note_quiesced(k_quiesced_input);
    return verdict(ok);
}

handoff::step_result port_serial_stop(void *, std::uint64_t) {
    /* The USB bridge keeps running. Its SD paths already take coordinator
     * leases (refused while the gate is CLOSED) and its input is fenced by the
     * click gate + input policy, so the only irreversible part was the driver
     * stop/restart itself. Closing it would cost the out-of-band recovery
     * channel without adding protection. */
    return verdict(cyberdeck_display_click::admission_paused());
}

handoff::step_result port_http_fence(void *, std::uint64_t) {
    const bool ok = screenshot_server_close_normal_admission() == ESP_OK;
    if (ok)
        note_quiesced(k_quiesced_http);
    return verdict(ok);
}

handoff::step_result port_http_stop(void *, std::uint64_t remaining_us) {
    return verdict(screenshot_server_stop(remaining_ms(remaining_us)) == ESP_OK);
}

handoff::step_result port_ota_quiesce(void *, std::uint64_t remaining_us) {
    const bool ok = cyberdeck_ota::quiesce_for_portal(remaining_ms(remaining_us)) == ESP_OK;
    if (ok)
        note_quiesced(k_quiesced_ota);
    return verdict(ok);
}

handoff::step_result port_image_quiesce(void *, std::uint64_t) {
    const bool ok = cyberdeck_image::global_application().quiesce();
    if (ok)
        note_quiesced(k_quiesced_image);
    return verdict(ok);
}

handoff::step_result port_music_quiesce(void *, std::uint64_t remaining_us) {
    const bool ok = cyberdeck_music::global_application().poweroff_quiesce(remaining_ms(remaining_us));
    if (ok)
        note_quiesced(k_quiesced_music);
    return verdict(ok);
}

handoff::step_result port_cat_quiesce(void *, std::uint64_t remaining_us) {
    const bool ok = cyberdeck_cat_worker_pause_for_portal(remaining_ms(remaining_us));
    if (ok)
        note_quiesced(k_quiesced_cat);
    return verdict(ok);
}

handoff::step_result port_completion_quiesce(void *, std::uint64_t remaining_us) {
    const bool ok = cyberdeck_completion_worker::pause_for_portal(remaining_ms(remaining_us));
    if (ok)
        note_quiesced(k_quiesced_completion);
    return verdict(ok);
}

handoff::step_result port_survey_export_quiesce(void *, std::uint64_t remaining_us) {
    return verdict(cyberdeck_ui_survey_export_quiesce(remaining_ms(remaining_us)));
}

handoff::step_result port_audit_save_drain(void *, std::uint64_t remaining_us) {
    return verdict(cyberdeck_ui_audit_save_drain(remaining_ms(remaining_us)));
}

handoff::step_result port_audit_quiesce(void *, std::uint64_t remaining_us) {
    const bool ok = cyberdeck_ui_audit_quiesce(remaining_ms(remaining_us));
    if (ok)
        note_quiesced(k_quiesced_audit);
    return verdict(ok);
}

handoff::step_result port_ssh_disconnect(void *, std::uint64_t remaining_us) {
    const bool ok = cyberdeck_apps::service_ports::ssh_disconnect_and_wait(remaining_ms(remaining_us));
    if (ok)
        note_quiesced(k_quiesced_ssh);
    return verdict(ok);
}

handoff::step_result port_time_sync_stop(void *, std::uint64_t remaining_us) {
    const bool ok = cyberdeck_time_sync_stop(remaining_ms(remaining_us)) == ESP_OK;
    if (ok)
        note_quiesced(k_quiesced_time_sync);
    return verdict(ok);
}

handoff::step_result port_wifi_predrain(void *, std::uint64_t remaining_us) {
    const bool ok = wifi_mgr_quiesce_sd_for_portal(remaining_ms(remaining_us)) == ESP_OK;
    if (ok)
        note_quiesced(k_quiesced_wifi);
    return verdict(ok);
}

handoff::step_result port_event_log_quiesce(void *, std::uint64_t remaining_us) {
    const bool ok = event_log_portal_pause(remaining_ms(remaining_us)) == ESP_OK;
    if (ok)
        note_quiesced(k_quiesced_log);
    return verdict(ok);
}

std::uint64_t port_begin_close(void *) {
    s_fence_owner = cyberdeck_sd_io::begin_close_global();
    return s_fence_owner;
}

handoff::step_result port_drain(void *, std::uint64_t owner, std::uint64_t remaining_us) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(remaining_ms(remaining_us));
    return verdict(cyberdeck_sd_io::drain_global(owner, deadline) == cyberdeck_sd_io::drain_result::drained);
}

handoff::step_result port_recheck(void *, std::uint64_t) {
    const bool ok = bsp_sdcard_get_handle() != nullptr && !cyberdeck_sd_io::persistence_failed_global();
    return verdict(ok);
}

std::uint64_t port_now_us(void *) {
    return static_cast<std::uint64_t>(esp_timer_get_time());
}

void sequence_task(void *) {
    const auto start = s_sequence_start;
    if (start.entry != nullptr)
        start.entry(start.arg);
    if (s_sequence_done != nullptr)
        xSemaphoreGive(s_sequence_done);
    vTaskDelete(nullptr);
}

handoff::launch_result port_launch(void *, handoff::worker_entry entry, void *arg) {
    if (entry == nullptr || s_sequence_task != nullptr)
        return handoff::launch_result::failed;
    s_sequence_start = {entry, arg};
    if (xTaskCreate(sequence_task, "portal_seq", k_worker_stack_bytes, nullptr, k_worker_priority, &s_sequence_task) !=
        pdPASS) {
        s_sequence_start = {};
        return handoff::launch_result::failed;
    }
    return handoff::launch_result::scheduled;
}

handoff::ports build_ports() {
    handoff::ports ports{};
    ports.context = &s_ports;
    ports.input_fence = port_input_fence;
    ports.serial_stop = port_serial_stop;
    ports.http_phase1_fence = port_http_fence;
    ports.http_phase2_stop = port_http_stop;
    ports.ota_quiesce = port_ota_quiesce;
    ports.image_quiesce = port_image_quiesce;
    ports.music_quiesce = port_music_quiesce;
    ports.cat_quiesce = port_cat_quiesce;
    ports.completion_quiesce = port_completion_quiesce;
    ports.survey_export_quiesce = port_survey_export_quiesce;
    ports.audit_save_drain = port_audit_save_drain;
    ports.audit_quiesce = port_audit_quiesce;
    ports.ssh_disconnect = port_ssh_disconnect;
    ports.time_sync_stop = port_time_sync_stop;
    ports.wifi_predrain = port_wifi_predrain;
    ports.event_log_quiesce = port_event_log_quiesce;
    ports.begin_close = port_begin_close;
    ports.drain = port_drain;
    ports.recheck = port_recheck;
    ports.now_us = port_now_us;
    ports.launch = port_launch;
    return ports;
}

/* ---- restoration ------------------------------------------------------ */

bool restore_owners() {
    /* Order matters: the SD gate must be OPEN before any owner touches it. */
    if (!cyberdeck_sd_io::global_normal_access_ready()) {
        ESP_LOGE(k_tag, "restore refused: normal SD access not reopened");
        return false;
    }
    bool complete = true;
    std::uint32_t failed = 0;
    const auto resume = [&complete, &failed](std::uint32_t bit, bool ok, const char *what) {
        if (!resume_confirmed(bit, ok)) {
            ESP_LOGW(k_tag, "%s", what);
            failed |= bit;
            complete = false;
        }
    };
    if ((s_quiesced.load() & k_quiesced_log) != 0) {
        bool logged = false;
        esp_err_t last = ESP_FAIL;
        for (int attempt = 0; attempt < k_log_resume_attempts && !logged; ++attempt) {
            if (attempt != 0)
                vTaskDelay(pdMS_TO_TICKS(k_log_resume_gap_ms));
            last = event_log_portal_resume(k_log_resume_timeout_ms);
            logged = last == ESP_OK;
        }
        if (!logged)
            ESP_LOGW(k_tag, "event log resume failed (%s) after %d attempts", esp_err_to_name(last),
                     k_log_resume_attempts);
        resume(k_quiesced_log, logged, "event log resume failed");
    }
    if ((s_quiesced.load() & k_quiesced_wifi) != 0)
        resume(k_quiesced_wifi, wifi_mgr_resume_sd_after_portal(k_restore_timeout_ms) == ESP_OK, "wifi resume failed");
    if ((s_quiesced.load() & k_quiesced_ota) != 0)
        resume(k_quiesced_ota, cyberdeck_ota::resume_after_portal() == ESP_OK && cyberdeck_ota::start() == ESP_OK,
               "ota resume failed");
    if ((s_quiesced.load() & k_quiesced_http) != 0) {
        /* Admission is required; the listener itself is best effort because it
         * only exists while the station has an IP (the Wi-Fi state callback
         * opens it again when connectivity returns). */
        const bool admitted = screenshot_server_reopen_normal_admission() == ESP_OK;
        if (admitted && screenshot_server_start() != ESP_OK)
            ESP_LOGW(k_tag, "http listener resume deferred: no LAN address yet");
        resume(k_quiesced_http, admitted, "http admission resume failed");
    }
    if ((s_quiesced.load() & k_quiesced_cat) != 0)
        resume(k_quiesced_cat, cyberdeck_cat_worker_resume_after_portal(), "cat worker resume failed");
    if ((s_quiesced.load() & k_quiesced_completion) != 0)
        resume(k_quiesced_completion, cyberdeck_completion_worker::resume_after_portal(),
               "completion worker resume failed");
    if ((s_quiesced.load() & k_quiesced_input) != 0) {
        /* `resume_after_serial_start()` consumes its proof even when it fails,
         * so a retry must mint a fresh one before trying again. */
        if (cyberdeck_display_click::admission_paused())
            (void)cyberdeck_display_click::pause_for_serial_stop(k_restore_timeout_ms);
        const bool ui_ok = s_ports.restore_normal != nullptr && s_ports.restore_normal(s_ports.context);
        const bool clicks_ok = cyberdeck_display_click::resume_after_serial_start();
        resume(k_quiesced_input, ui_ok && clicks_ok, "UI/input resume failed");
    }
    /* audit/ssh/time sync/image/music restart on demand: their quiesce is not
     * a permanent stop, so there is nothing to await here. */
    s_restore_failed.store(failed, std::memory_order_release);
    if (complete)
        s_quiesced.store(0, std::memory_order_release);
    return complete;
}

/* The surface calls can time out on the display lock. Retrying bounded keeps a
 * transient timeout from leaving the portal without its retry button (pending)
 * or visually open after the app was released (complete). */
bool show_failed_bounded() {
    if (s_ports.show_failed == nullptr)
        return false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt != 0)
            vTaskDelay(pdMS_TO_TICKS(k_surface_retry_gap_ms));
        if (s_ports.show_failed(s_ports.context))
            return true;
    }
    /* The terminal is the last channel: the user must still learn that Fechar
     * is the retry even if the screen could not be updated. */
    ESP_LOGE(k_tag, "portal pending surface could not be shown");
    return false;
}

bool finish_surface_bounded() {
    if (s_ports.finish_close == nullptr)
        return false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt != 0)
            vTaskDelay(pdMS_TO_TICKS(k_surface_retry_gap_ms));
        if (s_ports.finish_close(s_ports.context))
            return true;
    }
    return false;
}

void fail_and_close();

/* Grant, start the listener and only then show address + code. The code lives
 * in one local buffer that is wiped before returning. */
bool finalize_open() {
    if (s_fence_owner == 0)
        return false;
    cyberdeck_sd_io::portal_grant grant;
    const auto status = cyberdeck_sd_io::issue_portal_grant_global(s_fence_owner, k_portal_owner_token,
                                                                   bsp_sdcard_get_handle() != nullptr, grant);
    if (status != cyberdeck_sd_io::portal_grant_status::ok) {
        ESP_LOGE(k_tag, "portal grant refused (%d)", static_cast<int>(status));
        return false;
    }
    char code[16] = {};
    const esp_err_t started = http::start(std::move(grant), code, sizeof(code));
    if (started != ESP_OK) {
        std::memset(code, 0, sizeof(code));
        ESP_LOGE(k_tag, "portal listener start failed (%s)", esp_err_to_name(started));
        return false;
    }
    char address[64] = {};
    const bool have_address =
        s_ports.local_address != nullptr && s_ports.local_address(s_ports.context, address, sizeof(address));
    const bool shown =
        have_address && s_ports.show_active != nullptr && s_ports.show_active(s_ports.context, address, code);
    std::memset(code, 0, sizeof(code));
    if (!shown) {
        ESP_LOGE(k_tag, "portal screen refused the active state");
        return false;
    }
    s_portal_active.store(true);
    s_open_in_flight.store(false);
    /* A new session starts clean: no close is pending for this portal. */
    s_close_runner.clear(now_ms());
    return true;
}

/* Gate the handoff on the input fence, run the whole owner sequence with one
 * deadline and only then grant the SD and show the address/code. */
void open_portal() {
    if (s_ports.show_preparing == nullptr || !s_ports.show_preparing(s_ports.context)) {
        ESP_LOGE(k_tag, "portal screen unavailable");
        if (s_ports.report != nullptr)
            s_ports.report(s_ports.context, "portal: feche o dialogo aberto na tela para abrir o portal");
        s_open_in_flight.store(false);
        cyberdeck_portal::global_application().mark_closed();
        return;
    }
    /* Drop a stale completion token from a previous sequence before launching. */
    while (xSemaphoreTake(s_sequence_done, 0) == pdTRUE) {
    }
    s_quiesced.store(0, std::memory_order_release);
    const handoff::request_result requested = s_orchestrator.request(build_ports(), k_open_budget_us);
    if (requested != handoff::request_result::started) {
        ESP_LOGE(k_tag, "handoff refused (%d)", static_cast<int>(requested));
        fail_and_close();
        return;
    }
    const TickType_t ticks = ticks_for(static_cast<std::uint32_t>(k_open_budget_us / 1000ULL) + 2000U);
    const bool joined = xSemaphoreTake(s_sequence_done, ticks) == pdTRUE;
    s_sequence_task = nullptr;
    if (!joined || s_orchestrator.current_state() != handoff::state::ready_to_grant) {
        ESP_LOGE(k_tag, "handoff failed step=%s",
                 s_orchestrator.failed_step() != nullptr ? s_orchestrator.failed_step() : "timeout");
        fail_and_close();
        return;
    }
    if (!finalize_open())
        fail_and_close();
}

/* A second portal is allowed only after the previous sequence is terminal,
 * everything restored and the SD healthy. The orchestrator refuses to reset
 * while a worker could still be running. */
void rearm_sequence() {
    s_fence_owner = 0;
    if (!s_orchestrator.reset() || !cyberdeck_sd_io::global_normal_access_ready())
        ESP_LOGW(k_tag, "portal sequence not rearmed; reopen after a reboot");
}

/* Revoke the grant (if any) and reopen the SD gate. Idempotent. */
bool reopen_gate() {
    if (cyberdeck_sd_io::global_normal_access_ready())
        return true;
    if (s_fence_owner == 0)
        return false;
    if (cyberdeck_sd_io::reopen_after_portal_global(s_fence_owner))
        return true;
    return cyberdeck_sd_io::abort_portal_close_global(s_fence_owner);
}

/* One close attempt shared by the success and the rollback paths. Returns the
 * policy outcome: anything but `complete` leaves the portal pending and the app
 * service unreleased, so the SD is never handed back with owners stopped. */
close_policy::outcome attempt_close(bool rollback, bool announce = true) {
    if (rollback && s_ports.show_failed != nullptr)
        s_ports.show_failed(s_ports.context);
    bool stopped = http::stop() == ESP_OK;
    bool reopened = stopped && reopen_gate();
    bool restored = reopened && restore_owners();
    /* The surface is the last gate: releasing the app while the portal is still
     * on screen would leave a visible portal with no owner. */
    bool surface = stopped && reopened && restored && finish_surface_bounded();
#if CONFIG_CYBERDECK_PORTAL_FAULT_INJECTION
    /* Diagnostics: the gates really ran above; only the reported result is
     * overridden, so the pending path is exercised with the same side effects
     * the hardware would produce. */
    if (fault_take(fault_injection::gate::listener))
        stopped = false;
    if (fault_take(fault_injection::gate::gate))
        reopened = false;
    if (fault_take(fault_injection::gate::restore))
        restored = false;
    if (fault_take(fault_injection::gate::surface))
        surface = false;
#endif
    const auto outcome = close_policy::evaluate(stopped, reopened, restored, surface);
    if (outcome == close_policy::outcome::retry_restore) {
        char detail[96] = "portal: falhou:";
        for (std::uint32_t bit = 0; bit < 12; ++bit) {
            if ((s_restore_failed.load() & (1u << bit)) == 0)
                continue;
            std::strncat(detail, " ", sizeof(detail) - std::strlen(detail) - 1);
            std::strncat(detail, owner_name(1u << bit), sizeof(detail) - std::strlen(detail) - 1);
        }
        if (announce && s_ports.report != nullptr)
            s_ports.report(s_ports.context, detail);
        std::memset(detail, 0, sizeof(detail));
    }
    if (!stopped)
        ESP_LOGE(k_tag, "portal listener stop failed; grant may still be held");
    else if (!reopened)
        ESP_LOGE(k_tag, "SD gate reopen refused; volume stays fenced");
    else if (!restored)
        ESP_LOGE(k_tag, "owner restoration incomplete");
    else if (!surface)
        ESP_LOGE(k_tag, "portal surface refused to close");
    return outcome;
}

/* Runs only after the surface already closed: this is what releases the app. */
void release_portal() {
    s_portal_active.store(false);
    cyberdeck_portal::global_application().mark_closed();
}

void fail_and_close() {
    const auto outcome = attempt_close(true);
    const auto action = s_close_runner.publish(outcome, true, now_ms());
    if (action != close_runner::action::release) {
        /* Keep the screen (with a retry) and the app service: the SD may still
         * be held, so nothing is released and nothing is rearmed. */
        (void)show_failed_bounded();
        if (s_ports.report != nullptr)
            s_ports.report(s_ports.context, close_policy::retry_message(outcome));
        return;
    }
    s_open_in_flight.store(false);
    release_portal();
    rearm_sequence();
}

/* `announce` separates an explicit close (physical button, rollback) from the
 * worker's automatic retry: a persistent fault would otherwise write one line
 * per second into the terminal. The surface is still refreshed on every try so
 * Fechar comes back as soon as the display lock answers. */
void close_portal(bool announce = true) {
    const auto outcome = attempt_close(false, announce);
    /* Publishing is the single point that decides release vs. pending: a close
     * that finally confirms clears the pending state, so the worker stops and
     * the next portal opened in this boot is never closed by a stale retry. */
    const auto action = s_close_runner.publish(outcome, announce, now_ms());
    if (action == close_runner::action::release) {
        s_open_in_flight.store(false);
        release_portal();
        rearm_sequence();
        return;
    }
    /* Pending: the portal keeps the SD, a new Fechar retries the same steps and
     * the worker keeps retrying on idle ticks (the button may not be visible if
     * the surface could not be updated). */
    (void)show_failed_bounded();
    if (action == close_runner::action::pending_announce && s_ports.report != nullptr)
        s_ports.report(s_ports.context, close_policy::retry_message(outcome));
}

void lifecycle_task(void *) {
    command incoming = command::open;
    for (;;) {
        if (xQueueReceive(s_queue, &incoming, pdMS_TO_TICKS(200)) != pdTRUE) {
            if (s_stopping.load(std::memory_order_acquire))
                break;
            std::lock_guard<std::mutex> lock(s_finalize_mutex);
            if (s_stopping.load(std::memory_order_acquire))
                break;
            /* Automatic recovery: a pending close is retried here, not only on
             * the physical button (the surface may have failed to update). */
            if (s_close_runner.due(now_ms()))
                close_portal(false);
            continue;
        }
        std::lock_guard<std::mutex> lock(s_finalize_mutex);
        if (s_stopping.load(std::memory_order_acquire))
            break;
        if (incoming == command::open) {
            if (!s_portal_active.load(std::memory_order_acquire))
                open_portal();
            else
                s_open_in_flight.store(false);
        } else {
            close_portal();
        }
    }
    s_task = nullptr;
    vTaskDelete(nullptr);
}

} // namespace

bool start(const ui_ports &ports) {
    if (ports.show_preparing == nullptr || ports.show_active == nullptr || ports.show_failed == nullptr ||
        ports.finish_close == nullptr || ports.local_address == nullptr || ports.restore_normal == nullptr ||
        ports.open_allowed == nullptr || ports.report == nullptr)
        return false;
    if (s_queue != nullptr)
        return true;
    s_ports = ports;
    s_sequence_done = xSemaphoreCreateBinary();
    s_queue = xQueueCreate(4, sizeof(command));
    if (s_sequence_done == nullptr || s_queue == nullptr ||
        xTaskCreate(lifecycle_task, "portal_life", k_worker_stack_bytes, nullptr, k_worker_priority, &s_task) !=
            pdPASS) {
        if (s_queue != nullptr) {
            vQueueDelete(s_queue);
            s_queue = nullptr;
        }
        if (s_sequence_done != nullptr) {
            vSemaphoreDelete(s_sequence_done);
            s_sequence_done = nullptr;
        }
        return false;
    }
    return true;
}

void stop() {
    if (s_queue == nullptr || s_task == nullptr)
        return;
    /* A visible portal owns the SD: the lifecycle must finish the physical
     * close first, never the deinit path. */
    if (s_portal_active.load(std::memory_order_acquire) || s_open_in_flight.load(std::memory_order_acquire))
        return;
    s_stopping.store(true, std::memory_order_release);
    const command pending = command::close;
    (void)xQueueSend(s_queue, &pending, 0);
    /* The worker polls the flag every 200 ms; the join stays bounded. */
    const TickType_t started = xTaskGetTickCount();
    while (s_task != nullptr) {
        if ((xTaskGetTickCount() - started) >= ticks_for(3000))
            return;
        vTaskDelay(1);
    }
    vQueueDelete(s_queue);
    s_queue = nullptr;
    vSemaphoreDelete(s_sequence_done);
    s_sequence_done = nullptr;
}

bool request_open() {
    if (s_queue == nullptr || s_stopping.load(std::memory_order_acquire))
        return false;
    /* A new sequence is allowed once the previous one is terminal, the worker
     * was joined and the SD is back to the normal owners. */
    if (s_orchestrator.current_state() == handoff::state::running)
        return false;
    if (s_portal_active.load(std::memory_order_acquire))
        return false;
    if (s_ports.open_allowed != nullptr && !s_ports.open_allowed(s_ports.context))
        return false;
    bool expected = false;
    if (!s_open_in_flight.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return false;
    const command value = command::open;
    if (xQueueSend(s_queue, &value, 0) != pdTRUE) {
        s_open_in_flight.store(false);
        return false;
    }
    return true;
}

bool request_close() {
    if (s_queue == nullptr)
        return false;
    const command value = command::close;
    return xQueueSend(s_queue, &value, 0) == pdTRUE;
}

bool active() {
    return s_portal_active.load(std::memory_order_acquire);
}

#if CONFIG_CYBERDECK_PORTAL_FAULT_INJECTION
bool debug_arm_close_fault(const char *gate, std::uint32_t count, char *json, std::size_t capacity) {
    fault_injection::gate target = fault_injection::gate::none;
    if (json == nullptr || capacity == 0 || !fault_injection::parse_gate(gate, target))
        return false;
    {
        std::lock_guard<std::mutex> lock(s_fault_mutex);
        fault_injection::arm(s_fault, target, count);
    }
    std::snprintf(json, capacity, "{\"gate\":\"%s\",\"remaining\":%lu}",
                  fault_injection::gate_name(count == 0 ? fault_injection::gate::none : target),
                  static_cast<unsigned long>(count));
    return true;
}
#endif

} // namespace cyberdeck_portal::lifecycle

#endif // ESP_PLATFORM
