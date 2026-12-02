#include "apps/ota/cyberdeck_ota.h"
#include "apps/runtime/cyberdeck_app_runtime.h"
#include "apps/runtime/cyberdeck_deinit_coordinator.h"
#include "apps/runtime/cyberdeck_ui_failure_ack.h"
#include "apps/screenshot/screenshot_server.h"
#include "apps/shell/cyberdeck_cat_worker.h"
#include "apps/shell/cyberdeck_completion_worker.h"
#include "apps/shell/cyberdeck_local_shell.h"
#include "apps/system/cyberdeck_recovery.h"
#include "apps/system/cyberdeck_system_apps.h"
#include "apps/wifi/wifi_mgr.h"
#include "bsp/esp-bsp.h"
#include "bsp/m5stack_tab5.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "nvs_flash.h"
#include "platform/display/cyberdeck_display_port.h"
#include "platform/display/cyberdeck_serial_click_injector.h"
#include "platform/display/cyberdeck_ui.h"
#include "platform/display/screen_off.h"
#include "platform/input/cyberdeck_keyboard_physical_input.h"
#include "platform/input/tab5_keyboard.h"
#include "platform/power/cyberdeck_poweroff.h"
#include "platform/sensors/battery_protection.h"
#include "platform/sensors/imu_reader.h"
#include "platform/storage/cyberdeck_sd_io_coordinator.h"

static const char *TAG = "cyberdeck5";

/* A1: estado do ACK de falha de UI e do coordenador C, persistente no boot
 * falho (sem reboot): retry resume pelas provas, sem repetir ACK. */
static cyberdeck_ui_failure::state s_ui_failure_ack;
static cyberdeck_deinit::state s_deinit_state;
constexpr std::uint32_t k_a1_ack_budget_ms = 2000;

namespace {
cyberdeck_ui_failure::step a1_remove_wifi(void *, std::uint32_t timeout_ms) {
    switch (cyberdeck_ui_remove_wifi_listener(timeout_ms)) {
    case cyberdeck_ui_ack_step::ack:
        return cyberdeck_ui_failure::step::ack;
    case cyberdeck_ui_ack_step::timeout:
        return cyberdeck_ui_failure::step::timeout;
    default:
        return cyberdeck_ui_failure::step::invalid;
    }
}
cyberdeck_ui_failure::step a1_stop_keyboard(void *, std::uint32_t timeout_ms) {
    switch (cyberdeck_ui_stop_keyboard_dispatcher(timeout_ms)) {
    case cyberdeck_ui_ack_step::ack:
        return cyberdeck_ui_failure::step::ack;
    case cyberdeck_ui_ack_step::timeout:
        return cyberdeck_ui_failure::step::timeout;
    default:
        return cyberdeck_ui_failure::step::invalid; /* unknown tentado: nunca vira ACK */
    }
}
cyberdeck_ui_failure::step a1_quiesce_workers(void *, std::uint32_t timeout_ms) {
    cyberdeck_deinit::ports c_ports{};
    c_ports.context = nullptr;
    c_ports.now_us = [](void *) -> std::uint64_t { return static_cast<std::uint64_t>(esp_timer_get_time()); };
    c_ports.quiesce_cat = [](void *, std::uint32_t ms) { return cyberdeck_cat_worker_quiesce(ms); };
    c_ports.quiesce_completion = [](void *, std::uint32_t ms) { return cyberdeck_completion_worker::quiesce(ms); };
    switch (cyberdeck_deinit::quiesce(c_ports, s_deinit_state, timeout_ms)) {
    case cyberdeck_deinit::result::ack:
        return cyberdeck_ui_failure::step::ack;
    case cyberdeck_deinit::result::timeout:
        return cyberdeck_ui_failure::step::timeout;
    case cyberdeck_deinit::result::invalid:
    default:
        return cyberdeck_ui_failure::step::invalid;
    }
}
/* A1/D: drain NAO destrutivo dos cliques sinteticos com o MESMO saldo do
 * deadline (nenhum segundo relogio/budget aqui).  Mapa explicito: ack->ack,
 * timeout->timeout, invalid->invalid (invalid NUNCA vira ACK).  Timeout retem
 * jobs/alvos e aceita retry; sem cancel/free/teardown/reset e sem nova tentativa
 * automatica.  Nao e proof de resume (B/portal fora deste caminho). */
cyberdeck_ui_failure::step a1_drain_clicks(void *, std::uint32_t timeout_ms) {
    switch (cyberdeck_display_click::drain_pending(timeout_ms)) {
    case cyberdeck_display_click::drain_result::ack:
        return cyberdeck_ui_failure::step::ack;
    case cyberdeck_display_click::drain_result::timeout:
        return cyberdeck_ui_failure::step::timeout;
    case cyberdeck_display_click::drain_result::invalid:
    default:
        return cyberdeck_ui_failure::step::invalid;
    }
}
} // namespace

/* A0: fase 2 do IMU roda FORA do display lock (pode aguardar iot_sensor_delete)
 * e nao faz nenhuma chamada LVGL. */
static void stop_sensor_after_ui_failure(void) {
    imu_reader_stop_sensor();
}

extern "C" void app_main(void) {
    cyberdeck_apps::runtime &app_runtime = cyberdeck_apps::global_runtime();
    app_runtime.set_command_dispatch_ready(false);

    static cyberdeck_sd_io::coordinator sd_io_coordinator;
    cyberdeck_sd_io::bind_global(sd_io_coordinator);
    cyberdeck_poweroff_init(sd_io_coordinator);

    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS unavailable: %s (not erasing)", esp_err_to_name(err));
    }
    /* Recovery is NVS-backed, so establish safe mode before deciding whether
     * normal boot should power and initialize the C6 before the SD card. */
    const esp_err_t recovery_err = cyberdeck_recovery::init();
    if (recovery_err != ESP_OK) {
        ESP_LOGE(TAG, "recovery state unavailable: %s", esp_err_to_name(recovery_err));
    }

    bool hosted_transport_ready = false;
    if (!cyberdeck_recovery::safe_mode()) {
        ESP_LOGI(TAG, "HOSTED_DIAG boot stage=hosted_prepare begin t_us=%lld",
                 static_cast<long long>(esp_timer_get_time()));
        const esp_err_t hosted_err = wifi_mgr_hosted_transport_prepare();
        ESP_LOGI(TAG, "HOSTED_DIAG boot stage=hosted_prepare end result=%s t_us=%lld", esp_err_to_name(hosted_err),
                 static_cast<long long>(esp_timer_get_time()));
        if (hosted_err == ESP_OK) {
            hosted_transport_ready = true;
        } else {
            ESP_LOGW(TAG, "ESP-Hosted pre-init failed: %s; trying normal SD mount", esp_err_to_name(hosted_err));
        }
    }

    /* The terminal exposes its virtual root / only after the physical /sdcard
     * mount has completed and its BSP handle has been verified. On IDF 6,
     * ESP-Hosted and SD share the SDMMC controller (C6 slot 1, SD slot 0), so
     * Hosted must claim it first and the SD VFS must not re-init/deinit it. */
    const int64_t sd_mount_started_us = esp_timer_get_time();
    ESP_LOGI(TAG, "HOSTED_DIAG boot stage=sd_mount begin hosted_ready=%d t_us=%lld", hosted_transport_ready,
             static_cast<long long>(sd_mount_started_us));
    const esp_err_t sd_mount_err = hosted_transport_ready ? bsp_sdcard_mount_hosted() : bsp_sdcard_mount();
    ESP_LOGI(TAG, "HOSTED_DIAG boot stage=sd_mount end result=%s duration_ms=%lld t_us=%lld",
             esp_err_to_name(sd_mount_err), static_cast<long long>((esp_timer_get_time() - sd_mount_started_us) / 1000),
             static_cast<long long>(esp_timer_get_time()));
    ESP_ERROR_CHECK(sd_mount_err);
    if (bsp_sdcard_get_handle() == nullptr)
        return;
    {
        auto recovery_lease = sd_io_coordinator.acquire(cyberdeck_sd_io::access::write);
        if (!recovery_lease) {
            ESP_LOGW(TAG, "storage recovery skipped: SD storage unavailable");
        } else {
            const cyberdeck_recovery_report storage_recovery = recover_save_sidecars("/sdcard");
            for (const auto &entry : storage_recovery.entries) {
                ESP_LOGW(TAG, "storage recovery sidecar=%s action=%u stage=%u errno=%d", entry.sidecar.c_str(),
                         static_cast<unsigned>(entry.action), static_cast<unsigned>(entry.stage), entry.error);
            }
        }
    }

    /* Recovery state is persisted before registering or starting services.
     * Corrupt/unavailable NVS is reported, never erased automatically. */
    ESP_ERROR_CHECK(cyberdeck_system_apps_register());
    cyberdeck_apps::global_runtime().set_sd_io(&sd_io_coordinator);
    cyberdeck_ui_bind_sd_io(sd_io_coordinator);
    /* Event-log startup is diagnostic infrastructure, not a boot prerequisite.
     * In particular, do not turn an unavailable NVS/log backend into a reboot
     * loop before the recovery latch can select safe mode. */
    const esp_err_t logging_err = cyberdeck_system_apps_start_logging();
    if (logging_err != ESP_OK) {
        ESP_LOGE(TAG, "event log unavailable during boot: %s (continuing)", esp_err_to_name(logging_err));
    }

    lv_display_t *display = bsp_display_start();
    if (display == nullptr) {
        ESP_LOGE(TAG, "Falha ao iniciar o display");
        return;
    }

    /* A zero-timeout probe is not an ownership guarantee.  Do not let IMU
     * startup mutate LVGL concurrently with lvgl_port_task. */
    if (!bsp_display_lock(pdMS_TO_TICKS(1000))) {
        ESP_LOGE(TAG, "Falha ao adquirir o lock do display durante o boot");
        return;
    }
    err = imu_reader_start(display);
    if (err != ESP_OK) {
        /* A0: a fase LVGL ja foi feita dentro de imu_reader_start.  Desbloqueia
         * UMA vez e para/desregistra/apaga o sensor FORA do display lock (pode
         * esperar iot_sensor_delete).  O reset deste caminho NAO muda nesta
         * fatia: ampliar a excecao sem-reset para falha de IMU exige decisao
         * humana (developer). */
        bsp_display_unlock();
        imu_reader_stop_sensor();
        ESP_ERROR_CHECK(err);
    }
    err = cyberdeck_ui_init();
    if (err != ESP_OK) {
        /* A0 (NEG-CLICK-DEINIT-A0-13): a UI ja fechou os ingressos de forma
         * sticky sob o display lock detido aqui.  Sem cleanup destrutivo, join,
         * retry ou reset.  Fase 1 do IMU apaga SO o timer LVGL sob o lock
         * detido; depois do UNICO unlock a fase 2 para/apaga o sensor (pode
         * esperar iot_sensor_delete) sem nenhuma chamada LVGL. */
        imu_reader_stop_lvgl();
        bsp_display_unlock();
        imu_reader_stop_sensor();
        /* A1 (mesma app_main task, fora do display lock, SOMENTE apos o erro):
         * le o snapshot congelado, roda W->K->C->D com UM deadline e NAO destroi
         * nada (B separado).  Sem retry automatico e sem reset. */
        ui_resource_presence_snapshot presence{};
        if (!cyberdeck_ui_resource_presence(&presence)) {
            /* A1-32b: snapshot INCERTO (getter falhou) nunca pode pular W/K/C.
             * Trata TODOS os recursos como presentes, sem ler o default
             * attempted=false (que geraria ACK falso sem coordenar nada). */
            s_ui_failure_ack.wifi_present = true;
            s_ui_failure_ack.keyboard_present = true;
            s_ui_failure_ack.workers_present = true;
        } else {
            /* PRES: `absent` so quando provado (nao tentou); `unknown` (tentou e
             * falhou) entra como presente/fail-closed. */
            s_ui_failure_ack.wifi_present = presence.wifi_listener != ui_resource_presence::absent;
            s_ui_failure_ack.keyboard_present = presence.keyboard_dispatcher != ui_resource_presence::absent;
            s_ui_failure_ack.workers_present = presence.cat_worker != ui_resource_presence::absent ||
                                               presence.completion_worker != ui_resource_presence::absent;
        }
        cyberdeck_ui_failure::ports ack_ports{};
        ack_ports.context = nullptr;
        ack_ports.now_us = [](void *) -> std::uint64_t { return static_cast<std::uint64_t>(esp_timer_get_time()); };
        ack_ports.remove_wifi_listener = a1_remove_wifi;
        ack_ports.stop_keyboard = a1_stop_keyboard;
        ack_ports.quiesce_workers = a1_quiesce_workers;
        ack_ports.drain_clicks = a1_drain_clicks;
        const cyberdeck_ui_failure::result_info ack =
            cyberdeck_ui_failure::run(ack_ports, s_ui_failure_ack, k_a1_ack_budget_ms);
        ESP_LOGE(
            TAG, "cyberdeck_ui_init falhou (%s); A1 outcome=%d stage=%d cause=%d; UI parcial preservada, sem reset",
            esp_err_to_name(err), static_cast<int>(ack.outcome), static_cast<int>(ack.at), static_cast<int>(ack.cause));
        return;
    }
    ESP_ERROR_CHECK(screenshot_server_set_display_port(cyberdeck_display_capture, cyberdeck_display_release, nullptr));
    ESP_ERROR_CHECK(screen_off_init(display, 20));
    bsp_display_unlock();

    ESP_LOGI(TAG, "HOSTED_DIAG boot stage=battery_protection begin t_us=%lld",
             static_cast<long long>(esp_timer_get_time()));
    const esp_err_t battery_err = battery_protection_start();
    ESP_LOGI(TAG, "HOSTED_DIAG boot stage=battery_protection end result=%s t_us=%lld", esp_err_to_name(battery_err),
             static_cast<long long>(esp_timer_get_time()));
    if (battery_err != ESP_OK) {
        ESP_LOGW(TAG, "Battery protection unavailable: %s", esp_err_to_name(battery_err));
    }

    tab5_keyboard_set_callback(cyberdeck_keyboard_input);
    ESP_ERROR_CHECK(tab5_keyboard_init());
    ESP_ERROR_CHECK(bsp_display_brightness_set(20));

    /* The checkpoint is deliberately after display, input and services are
     * ready; an interrupted boot remains pending across the next reset. */
    bool boot_ready = true;
    if (cyberdeck_recovery::safe_mode()) {
        ESP_LOGW(TAG, "safe mode latched: starting recovery surface only");
        const esp_err_t safe_mode_err = cyberdeck_system_apps_start_safe_mode();
        if (safe_mode_err != ESP_OK) {
            boot_ready = false;
            ESP_LOGE(TAG, "safe mode surface incomplete: %s (latch preserved)", esp_err_to_name(safe_mode_err));
        }
    } else {
        const esp_err_t services_err = cyberdeck_system_apps_start();
        if (services_err != ESP_OK) {
            boot_ready = false;
            ESP_LOGE(TAG, "normal startup incomplete: %s (latch preserved)", esp_err_to_name(services_err));
        }
    }
    if (boot_ready) {
        const esp_err_t checkpoint_err = cyberdeck_system_apps_commit_ready();
        if (checkpoint_err != ESP_OK) {
            ESP_LOGW(TAG, "recovery checkpoint unavailable: %s", esp_err_to_name(checkpoint_err));
        }
        const esp_err_t ota_err = checkpoint_err == ESP_OK && !cyberdeck_recovery::safe_mode() &&
                                          app_runtime.state("cyberdeck.ota") == cyberdeck_apps::app_state::running
                                      ? cyberdeck_ota::confirm_boot()
                                      : cyberdeck_ota::reject_pending_boot();
        if (ota_err != ESP_OK)
            ESP_LOGE(TAG, "OTA boot verification failed: %s", esp_err_to_name(ota_err));
    } else {
        ESP_LOGW(TAG, "recovery checkpoint deferred after startup failure");
        const esp_err_t ota_err = cyberdeck_ota::reject_pending_boot();
        if (ota_err != ESP_OK)
            ESP_LOGE(TAG, "OTA rollback unavailable: %s", esp_err_to_name(ota_err));
    }
    app_runtime.set_command_dispatch_ready(true);
    ESP_LOGI(TAG, "HOSTED_DIAG boot stage=app_main_complete boot_ready=%d t_us=%lld", boot_ready,
             static_cast<long long>(esp_timer_get_time()));
    ESP_LOGI(TAG, "CYBERDECK5 iniciado");
}
