#include "platform/display/cyberdeck_ui.h"
#include "apps/battery/cyberdeck_battery_console_app.h"
#include "apps/bluetooth/cyberdeck_ble_background.h"
#include "apps/bluetooth/cyberdeck_ble_state_machine.h"
#include "apps/bluetooth/cyberdeck_ble_types.h"
#include "apps/bluetooth/cyberdeck_bluetooth_console_app.h"
#include "apps/editor/cyberdeck_editor_app.h"
#include "apps/event_log/cyberdeck_event_log_console_app.h"
#include "apps/image/cyberdeck_image_app.h"
#include "apps/image/cyberdeck_image_list.h"
#include "apps/music/cyberdeck_music_app.h"
#include "apps/music/cyberdeck_music_manager.h"
#include "apps/ota/cyberdeck_ota.h"
#include "apps/portal/cyberdeck_portal_http.h"
#include "apps/portal/cyberdeck_portal_input_fence.h"
#include "apps/portal/cyberdeck_portal_input_fence_ui.h"
#include "apps/portal/cyberdeck_portal_lifecycle.h"
#include "apps/portal/cyberdeck_portal_app.h"
#include "apps/portal/cyberdeck_portal_view_ui.h"
#include "apps/runtime/cyberdeck_app_runtime.h"
#include "apps/screen/cyberdeck_screen_console_app.h"
#include "apps/shell/cyberdeck_cat_worker.h"
#include "apps/shell/cyberdeck_completion_worker.h"
#include "apps/shell/cyberdeck_edit_line.h"
#include "apps/shell/cyberdeck_history.h"
#include "apps/shell/cyberdeck_local_shell.h"
#include "apps/shell/cyberdeck_shell_app.h"
#include "apps/shell/cyberdeck_shell_session.h"
#include "apps/shell/cyberdeck_shell_utils.h"
#include "apps/shell/cyberdeck_ssh_line_composer.h"
#include "apps/shell/cyberdeck_terminal_filter.h"
#include "apps/ssh/cyberdeck_ssh_console_app.h"
#include "apps/system/cyberdeck_service_ports.h"
#include "apps/wifi/cyberdeck_wifi_audit.h"
#include "apps/wifi/cyberdeck_wifi_console_app.h"
#include "apps/wifi/cyberdeck_wifi_menu.h"
#include "apps/wifi/cyberdeck_wifi_state_machine.h"
#include "apps/wifi/cyberdeck_wifi_survey.h"
#include "apps/wifi/cyberdeck_wifi_survey_export_controller.h"
#include "apps/wifi/cyberdeck_wifi_survey_export_lifecycle.h"
#include "bsp/esp-bsp.h"
#include "lvgl.h"
#include "platform/display/cyberdeck_battery_view.h"
#include "platform/display/cyberdeck_clock.h"
#include "platform/display/cyberdeck_editor_view.h"
#include "platform/display/cyberdeck_header_view.h"
#include "platform/display/cyberdeck_image_view.h"
#include "platform/display/cyberdeck_keyboard_token.h"
#include "platform/display/cyberdeck_music_command_input.h"
#include "platform/display/cyberdeck_music_header_visibility.h"
#include "platform/display/cyberdeck_music_view.h"
#include "platform/display/cyberdeck_screen_protection.h"
#include "platform/display/cyberdeck_serial_click_injector.h"
#include "platform/display/cyberdeck_terminal_scrollback.h"
#include "platform/display/cyberdeck_terminal_view.h"
#include "platform/display/cyberdeck_wifi_icon.h"
#include "platform/display/cyberdeck_wifi_indicator.h"
#include "platform/display/cyberdeck_window_manager_adapter.h"
#include "platform/display/screen_off.h"
#include "platform/input/cyberdeck_keyboard_dispatch.h"
#include "platform/input/cyberdeck_keyboard_dispatch_physical.h"
#include "platform/input/tab5_keyboard.h"
#include "platform/power/cyberdeck_poweroff.h"
#include "platform/sensors/battery_protection.h"
#include "platform/storage/cyberdeck_sd_io_coordinator.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <vector>

extern const lv_font_t cyberdeck_font;

namespace {
/* Wi-Fi flow state lives in cyberdeck_shell_session::wifi_ui_state_t so the
 * session controller, the LVGL pump and the renderer share one definition. */

/* The scrollback budget must stay identical to the shell console budget: the
 * textarea renders scrollback plus prompt and line in one buffer, so any drift
 * here would overflow the terminal bound the console enforces. */
constexpr size_t TERMINAL_LIMIT = cyberdeck_shell_console::k_terminal_limit;
constexpr size_t viewport_bytes = 4096;
static_assert(TERMINAL_LIMIT == cyberdeck_edit_line::limit, "the scrollback budget must match the console line budget");
constexpr UBaseType_t CAT_WORK_QUEUE_CAPACITY = 8;
static_assert(CAT_WORK_QUEUE_CAPACITY == 8, "cat handoff capacity is bounded");
constexpr UBaseType_t WIFI_SURVEY_EXPORT_QUEUE_CAPACITY = 1;
const lv_color_t BLACK = lv_color_hex(0x000000);
const lv_color_t SURFACE = lv_color_hex(0x0A0A0A);
const lv_color_t BORDER = lv_color_hex(0x2A2A2A);
const lv_color_t WHITE = lv_color_hex(0xF2F2F2);
const lv_color_t MUTED = lv_color_hex(0x8A8A8A);
/* Elevated grey shared with the music control cells: the theme would paint the
 * button with `bg_color_primary` (blue), which is outside this palette. */
const lv_color_t BUTTON = lv_color_hex(0x303030);
lv_obj_t *s_screen = nullptr;
lv_obj_t *s_menu = nullptr;
lv_obj_t *s_terminal = nullptr;
lv_obj_t *s_keyboard = nullptr;
lv_timer_t *s_clock_timer = nullptr;
lv_timer_t *s_wifi_state_timer = nullptr;
lv_timer_t *s_wifi_scan_timer = nullptr;
lv_timer_t *s_ble_timer = nullptr;
lv_timer_t *s_ssh_timer = nullptr;
lv_timer_t *s_wifi_audit_timer = nullptr;
lv_timer_t *s_wifi_survey_timer = nullptr;
lv_timer_t *s_battery_timer = nullptr;
lv_timer_t *s_terminal_output_timer = nullptr;
lv_timer_t *s_music_status_timer = nullptr;
lv_timer_t *s_image_status_timer = nullptr;
lv_timer_t *s_ota_timer = nullptr;
lv_obj_t *s_ota_modal = nullptr;
lv_obj_t *s_ota_title = nullptr;
lv_obj_t *s_ota_confirm_buttons[2]{};
bool s_ota_visible = false;
lv_obj_t *s_portal_modal = nullptr;
lv_obj_t *s_portal_title = nullptr;
lv_obj_t *s_portal_address = nullptr;
lv_obj_t *s_portal_code = nullptr;
lv_obj_t *s_portal_close_button = nullptr;
bool s_portal_visible = false;
bool s_portal_closing = false;
bool s_portal_failed = false;
cyberdeck_portal::view_ui::request_close_fn s_portal_request_close = nullptr;

void portal_request_close();

/* Politica sticky compartilhada do fence de input do portal.  Inerte ate
 * `arm()`; nenhum chamador arma nesta sub-slice (k_arm_allowed == false). */
cyberdeck_portal::input_fence::policy s_portal_input_fence;

bool portal_physical_confirmation_active() {
    return s_ota_visible || s_portal_visible;
}

bool portal_input_allowed(cyberdeck_portal::input_fence::source origin) {
    return s_portal_input_fence.admit(origin, portal_physical_confirmation_active()) ==
           cyberdeck_portal::input_fence::decision::allow;
}
cyberdeck_terminal_scrollback::model s_scrollback;

cyberdeck_terminal_filter s_ssh_output_filter;
cyberdeck_ssh_line_composer s_ssh_line_composer;
bool s_rendering = false;
bool s_music_ui_active = false;
cyberdeck_music_command_input::controller s_music_command_input;
cyberdeck_music_view::view s_music_view;
cyberdeck_image_view::view s_image_view;
/* Chrome applied to `s_image_view`; it is the `current` of
 * `chrome_after_accept()`, so the pure model decides whether an accepted arrow
 * clears the displayed error or keeps the frame/index pair until the result. */
cyberdeck_image::viewer_chrome s_image_chrome;
cyberdeck_music_manager::manager s_music_manager;
/* All browser snapshots are copied atomically into this BSS buffer and consumed
 * synchronously on the LVGL context. Never keep references across callbacks. */
cyberdeck_music::browser_snapshot s_music_browser_snapshot;
bool s_terminal_output_dirty = false;
bool s_virtual_enter_handled = false;
std::string s_last_clock_text;
cyberdeck_local_shell s_local_shell("/sdcard", "/");
cyberdeck_header_view::view s_header_view;
cyberdeck_terminal_view::view s_terminal_view;
cyberdeck_editor_view::view s_editor_view;
cyberdeck_window_manager::view_context s_shell_view_context;
cyberdeck_window_manager::view_context s_editor_view_context;
bool s_cat_worker_ready = false;
bool s_completion_worker_ready = false;
bool s_ui_ready = false;

/* A0 (NEG-CLICK-DEINIT-A0-01..15): flag STICKY de init falho.  Escrito e lido
 * apenas no contexto do display (init/boot sob o display lock e callbacks
 * LVGL/teclado/click), entao um bool simples basta e nada aqui espera ou aloca. */
bool s_ui_init_failed = false;
/* A0: admissao de clique/touch SINTETICO fechada de forma sticky pelo init
 * falho.  Touch fisico real nao passa pelo injector e segue intacto. */
bool s_ui_click_ingress_closed = false;

/* PRES (A1): tri-state por recurso + `attempted` marcado ANTES do start/
 * registro.  `unknown` = tentou e falhou (pode haver alocacao parcial); nunca
 * `absent` por `*_ready=false`. */
ui_resource_presence s_wifi_listener_presence = ui_resource_presence::absent;
ui_resource_presence s_keyboard_presence = ui_resource_presence::absent;
ui_resource_presence s_cat_presence = ui_resource_presence::absent;
ui_resource_presence s_completion_presence = ui_resource_presence::absent;
bool s_wifi_listener_attempted = false;
bool s_keyboard_attempted = false;
bool s_cat_attempted = false;
bool s_completion_attempted = false;
ui_resource_presence_snapshot s_failure_presence{};

/* Ingresso de UI/click/keyboard: so aberto com init concluido e sem falha
 * sticky.  Depois de uma falha A0, nenhum callback toca a UI parcial. */
bool ui_ingress_open() {
    return s_ui_ready && !s_ui_init_failed;
}

/* A0: falha de cyberdeck_ui_init SOB o display lock ja detido por app_main.
 * NAO chama destroy_ui_resource_handles/stop/join/free, nao cria task e nao
 * aguarda callback: apenas fecha os ingressos de forma sticky, preservando a
 * UI parcial e os alvos ja criados.  O caller (app_main) desbloqueia UMA vez e
 * retorna sem reset. */
esp_err_t ui_init_failed(esp_err_t error) {
    s_ui_init_failed = true;
    s_ui_ready = false;
    /* Snapshot congelado para o binding A1 futuro (somente leitura). */
    s_failure_presence.wifi_listener = s_wifi_listener_presence;
    s_failure_presence.keyboard_dispatcher = s_keyboard_presence;
    s_failure_presence.cat_worker = s_cat_presence;
    s_failure_presence.completion_worker = s_completion_presence;
    s_failure_presence.wifi_listener_attempted = s_wifi_listener_attempted;
    s_failure_presence.keyboard_dispatcher_attempted = s_keyboard_attempted;
    s_failure_presence.cat_worker_attempted = s_cat_attempted;
    s_failure_presence.completion_worker_attempted = s_completion_attempted;
    /* Fecha o clique/touch SINTETICO de forma sticky e SEM espera: `arm(0)`
     * publica o fence e retorna imediatamente (nunca aguarda callback).  O
     * touch fisico real nao usa este caminho, entao o modal normal permanece. */
    cyberdeck_display_click::close_admission_nowait();
    s_ui_click_ingress_closed = true;
    return error;
}
bool s_editor_search_mode = false;
std::string s_editor_search;
cyberdeck_shell_session::wifi_ui_state_t s_wifi_ui_state = cyberdeck_shell_session::wifi_ui_state_t::IDLE;
cyberdeck_wifi_search_menu s_wifi_search_menu;
cyberdeck_wifi_saved_menu s_wifi_saved_menu;
cyberdeck_wifi::state_machine s_wifi_model;
cyberdeck_wifi_audit::audit_controller s_wifi_audit;
std::uint64_t s_wifi_audit_reported_token = 0;
cyberdeck_wifi_audit::state s_wifi_audit_reported_state = cyberdeck_wifi_audit::state::unavailable;
cyberdeck_wifi_survey::session s_wifi_survey;
std::atomic<bool> s_wifi_survey_export_busy{false};
std::atomic<std::uint32_t> s_wifi_survey_export_failed_token{0};
struct survey_export_result {
    std::uint32_t token{0};
    bool ok{false};
    char path[64]{};
};
// These queues and the worker are process-lifetime resources: the worker owns
// no LVGL/UI handles and may finish an accepted SD transaction across UI
// deinit/reinit. Completion remains queued until the next UI pump.
QueueHandle_t s_wifi_survey_export_queue = nullptr;
QueueHandle_t s_wifi_survey_export_results = nullptr;
TaskHandle_t s_wifi_survey_export_task = nullptr;
/* Confirmacao de saida do worker, separada do estado terminal do token. */
SemaphoreHandle_t s_wifi_survey_export_done = nullptr;
/* Fence sticky do boot: um quiesce bem-sucedido impede recriar worker/filas. */
std::atomic<bool> s_wifi_survey_export_stopped{false};
cyberdeck_wifi_survey_export::controller &wifi_survey_export_controller();
struct wifi_state_update {
    wifi_status_t status;
    bool enabled;
};
wifi_status_t s_latest_wifi_status{};
QueueHandle_t s_wifi_state_queue = nullptr;
struct wifi_scan_result {
    std::uint64_t generation;
    int count;
    wifi_ap_record_t aps[WIFI_SCAN_MAX_APS];
};
QueueHandle_t s_wifi_scan_queue = nullptr;
struct wifi_survey_scan_result {
    cyberdeck_wifi_survey::scan_request request;
    std::size_t count{0};
    cyberdeck_wifi_survey::observation items[WIFI_SCAN_MAX_APS]{};
};
QueueHandle_t s_wifi_survey_scan_queue = nullptr;
SemaphoreHandle_t s_wifi_survey_context_mutex = nullptr;
SemaphoreHandle_t s_wifi_survey_callback_done = nullptr;
std::uint64_t s_wifi_survey_next_callback_sequence = 0;
std::atomic<std::uint64_t> s_wifi_survey_active_callback_sequence{0};
std::atomic<std::uint64_t> s_wifi_survey_completed_callback_sequence{0};
struct wifi_survey_scan_context {
    cyberdeck_wifi_survey::scan_request request;
    std::uint64_t callback_sequence;
};
wifi_survey_scan_context *s_wifi_survey_scan_context = nullptr;
SemaphoreHandle_t s_wifi_scan_context_mutex = nullptr;
cyberdeck_keyboard_dispatch::dispatcher s_keyboard_dispatch;
QueueHandle_t s_ble_event_queue = nullptr;
ble_mgr_observer_handle_t s_ble_observer = nullptr;
constexpr std::size_t k_ssh_event_queue_capacity = 8;
/* State messages are short and fully described by the enum plus a small tag.
 * The data slot matches the largest chunk delivered by ssh_client: its 1024
 * byte receive buffer leaves at most 1023 bytes for one callback. The queue
 * element is reclaimed into s_ssh_event_slot, so the LVGL timer does not copy
 * it by value onto its stack. */
constexpr std::size_t k_ssh_event_state_message_limit = 64;
constexpr std::size_t k_ssh_event_data_limit = 1023;
constexpr uint32_t k_ssh_disconnect_timeout_ms = 1000;
enum class ssh_ui_event_kind : uint8_t { data, state };
struct ssh_ui_event {
    ssh_client_generation_t generation = 0;
    uint32_t discard_epoch = 0;
    ssh_ui_event_kind kind = ssh_ui_event_kind::data;
    ssh_client_state_t state = SSH_CLIENT_DISCONNECTED;
    char message[k_ssh_event_state_message_limit]{};
    /* The producer rejects chunks above the transport contract before copying. */
    char data[k_ssh_event_data_limit]{};
    uint16_t length = 0;
};
/* One reusable reclaim buffer keeps the LVGL timer from copying a large element
 * on the stack.  It is only touched from the LVGL task. */
ssh_ui_event s_ssh_event_slot;
ssh_ui_event s_ssh_data_event;
ssh_ui_event s_ssh_state_event;
ssh_ui_event s_ssh_discarded_event;
QueueHandle_t s_ssh_event_queue = nullptr;
ssh_client_generation_t s_ssh_expected_generation = 0;
std::atomic<uint32_t> s_ssh_data_queue_drop_count{0};
std::atomic<uint32_t> s_ssh_state_queue_drop_count{0};
std::atomic<uint32_t> s_ssh_discard_epoch{0};
uint32_t s_ssh_applied_discard_epoch = 0;
cyberdeck_ble::state_machine s_ble_model;
cyberdeck_ble::device_list s_ble_scan_devices;
std::string s_ble_last_notice;
bool s_ble_transient_active = false;
bool s_ble_transient_committed = false;
/* Background discovery observer: restores NVS bonds once at boot, then
 * reconnects only known bonds after spontaneous loss.  Scheduling state
 * lives in cyberdeck_ble_background::scheduler; the UI only routes events
 * and renders. */
cyberdeck_ble_background::scheduler s_ble_background;

/* Shell session controller: owns the editor, history, current line, cursor
 * and pending Wi-Fi password target.  The host below borrows UI-owned output,
 * models, menus and async handles; every method runs on the LVGL task. */
struct shell_session_host final : public cyberdeck_shell_session::host {
    cyberdeck_poweroff::admission_result admit_poweroff() override {
        return cyberdeck_poweroff_request();
    }
    void append_output_line(const std::string &line) override;
    void write_output(const char *data, std::size_t length) override;
    void append_output_text(const std::string &text) override;
    void clear_output() override;
    void render() override;
    cyberdeck_ble::state_machine &ble_model() override;
    cyberdeck_ble::device_list &ble_scan_devices() override;
    void clear_ble_notice() override;
    void mark_ble_transient_uncommitted() override;
    void submit_ble_actions() override;
    void sync_ble_transient() override;
    std::size_t copy_ble_bonds(ble_bond_snapshot_t *out, std::size_t capacity) override;
    cyberdeck_shell_session::wifi_ui_state_t &wifi_state() override;
    cyberdeck_wifi::state_machine &wifi_model() override;
    cyberdeck_wifi_search_menu &wifi_search_menu() override;
    cyberdeck_wifi_saved_menu &wifi_saved_menu() override;
    std::uint64_t &wifi_scan_generation() override;
    bool wifi_begin_scan(std::uint64_t generation) override;
    void wifi_cancel_scan() override;
    std::string build_wifi_audit_save_path() override;
    void wifi_audit_begin() override;
    bool wifi_audit_save(const std::string &path) override;
    bool wifi_survey_active() const override;
    bool wifi_survey_start(std::uint32_t duration_seconds) override;
    bool wifi_survey_cancel() override;
    bool wifi_survey_export(bool confirm, bool masked) override;
    std::string wifi_survey_render() const override;
    esp_err_t wifi_connect(const char *ssid, const char *password) override;
    esp_err_t wifi_cancel_connection() override;
    void wifi_forget(const char *ssid) override;
    bool wifi_enabled() const override;
    std::uint64_t wifi_current_token() const override;
    bool wifi_status(wifi_status_t *out) override;
    bool wifi_storage_ready() override;
    bool wifi_storage_load_all(wifi_saved_list_t *list) override;
    bool wifi_storage_find(const char *ssid, char *out_password, std::size_t max_len) override;
    cyberdeck_session_state ssh_phase() const override;
    esp_err_t ssh_send_data(const char *data, std::size_t length) override;
    esp_err_t ssh_send_password(const char *password) override;
    void ssh_accept_host_key() override;
    void set_ssh_visible(bool visible) override;
    void reset_ssh_filter() override;
    void discard_ssh_composer() override;
    cyberdeck_ssh_line_composer &ssh_composer() override;
    esp_err_t ssh_connect(const char *user, const char *host, int port) override;
    void screen_turn_on() override;
    void screen_turn_off() override;
    esp_err_t screen_set_timeout_minutes(std::uint16_t minutes) override;
    bool battery_protection_set_enabled(bool enabled) override;
    bool battery_protection_started() const override;
    bool battery_protection_snapshot(cyberdeck_battery_protection::snapshot *out) const override;
    bool battery_hardware_diagnostics(cyberdeck_battery_protection::hardware_diagnostics *out) const override;
    void log_event(char level, const char *tag, const char *message) override;
    std::string recent_events(std::size_t count) override;
    bool cat_enqueue(const char *cwd, const char *line) override;
    bool completion_scan_async(const cyberdeck_shell_completion::request &request, std::uint64_t token) override;
    cyberdeck_local_shell &local_shell() override;
    cyberdeck_apps::runtime &app_runtime() override;
};

shell_session_host s_shell_session_host{};
/* The shell application owns the console (history, editing, prompt and the SSH
 * session mode).  The UI is only the view: it lends its session host and
 * applies whatever the application composes. */
cyberdeck_shell_app::application &s_shell_app = cyberdeck_shell_app::global_application();

void append_line(const std::string &line);
void append_output(const char *data, size_t len, bool repaint = true);
void render_terminal();
bool editor_input_active();
void editor_local_key(uint32_t key);
void terminal_geometry_changed(lv_event_t *) {
    render_terminal();
}
void process_terminal_output(lv_timer_t *timer);
void music_view_action(std::string_view action, void *context);
bool music_manager_action(cyberdeck_music_manager::action action, void *context);
bool music_manager_close(void *context);
bool music_command_key(uint32_t key);
void process_music_status(lv_timer_t *timer);
void process_image_status(lv_timer_t *timer);
bool image_viewer_foreground();
bool image_view_active();
bool image_local_key(uint32_t key);
void leave_image_viewer();
bool music_view_browser_action(bool play_selected);
bool music_view_opening();
void editor_view_action(std::string_view action, void *context);
void zero_string(std::string &s);
void refresh_ble_status();

bool ble_list_is_visible() {
    const cyberdeck_ble::screen current = s_ble_model.current_screen();
    return s_ble_model.owns_input() &&
           (current == cyberdeck_ble::screen::results || current == cyberdeck_ble::screen::paired);
}

void sync_ble_transient_block() {
    if (ble_list_is_visible()) {
        s_ble_transient_active = true;
        return;
    }
    if (!s_ble_transient_active)
        return;

    /* Keep the interactive list out of terminal history while it owns the
     * navigation keys. Commit its last model-backed rendering once ownership
     * ends, so later repaints cannot duplicate it. */
    s_ble_transient_active = false;
    if (s_ble_transient_committed)
        return;
    s_ble_transient_committed = true;
    const std::string rendered = s_ble_model.devices().render();
    if (!rendered.empty())
        append_output(rendered.data(), rendered.size());
}

bool ble_address_bytes(const std::string &address, uint8_t out[6]) {
    unsigned int bytes[6]{};
    if (std::sscanf(address.c_str(), "%02X:%02X:%02X:%02X:%02X:%02X", &bytes[0], &bytes[1], &bytes[2], &bytes[3],
                    &bytes[4], &bytes[5]) != 6)
        return false;
    for (int i = 0; i < 6; ++i)
        out[i] = static_cast<uint8_t>(bytes[i]);
    return true;
}

void ble_submit_actions() {
    for (cyberdeck_ble::action &action : s_ble_model.take_actions()) {
        if ((action.kind == cyberdeck_ble::action_kind::start_scan || action.kind == cyberdeck_ble::action_kind::pair ||
             action.kind == cyberdeck_ble::action_kind::connect) &&
            s_ble_background.scan_active()) {
            ble_mgr_cmd_t cancel{};
            cancel.kind = BLE_MGR_CMD_SCAN_CANCEL;
            cancel.token = s_ble_background.scan_token();
            if (cyberdeck_apps::service_ports::ble_enqueue(&cancel, 0) == ESP_OK) {
                s_ble_background.preempt_for_manual();
            }
        }
        ble_mgr_cmd_t cmd{};
        cmd.token = action.token;
        switch (action.kind) {
        case cyberdeck_ble::action_kind::start_scan:
            cmd.kind = BLE_MGR_CMD_SCAN_START;
            break;
        case cyberdeck_ble::action_kind::cancel_scan:
            cmd.kind = BLE_MGR_CMD_SCAN_CANCEL;
            break;
        case cyberdeck_ble::action_kind::pair:
            cmd.kind = BLE_MGR_CMD_PAIR;
            break;
        case cyberdeck_ble::action_kind::submit_auth:
            cmd.kind = BLE_MGR_CMD_PASSKEY_REPLY;
            break;
        case cyberdeck_ble::action_kind::cancel_pair:
            cmd.kind = BLE_MGR_CMD_PAIR_CANCEL;
            break;
        case cyberdeck_ble::action_kind::connect:
            cmd.kind = BLE_MGR_CMD_CONNECT;
            break;
        case cyberdeck_ble::action_kind::disconnect:
            cmd.kind = BLE_MGR_CMD_DISCONNECT;
            break;
        case cyberdeck_ble::action_kind::cancel_connect:
            cmd.kind = BLE_MGR_CMD_DISCONNECT;
            break;
        case cyberdeck_ble::action_kind::reconnect:
            cmd.kind = BLE_MGR_CMD_RECONNECT;
            break;
        }
        uint8_t address[6] = {};
        if (!action.address.empty() && !ble_address_bytes(action.address, address))
            continue;
        if (!action.address.empty() && s_ble_scan_devices.find(action.address, action.addr_type) == nullptr &&
            s_ble_model.devices().find(action.address, action.addr_type) == nullptr &&
            (action.kind == cyberdeck_ble::action_kind::pair || action.kind == cyberdeck_ble::action_kind::connect ||
             action.kind == cyberdeck_ble::action_kind::reconnect))
            continue;
        const uint8_t addr_type = static_cast<uint8_t>(action.addr_type);
        if (action.kind == cyberdeck_ble::action_kind::submit_auth) {
            std::memcpy(cmd.passkey.addr, address, sizeof(cmd.passkey.addr));
            cmd.passkey.addr_type = addr_type;
            cmd.passkey.passkey = action.passkey;
            cmd.passkey.numcmp = action.numcmp;
            cmd.passkey.numcmp_accept = action.numcmp_accept;
            switch (action.auth_action) {
            case cyberdeck_ble::auth_io_action::display:
                cmd.passkey.io_action = BLE_MGR_AUTH_IO_DISP;
                break;
            case cyberdeck_ble::auth_io_action::input:
                cmd.passkey.io_action = BLE_MGR_AUTH_IO_INPUT;
                break;
            case cyberdeck_ble::auth_io_action::numeric_compare:
                cmd.passkey.io_action = BLE_MGR_AUTH_IO_NUMCMP;
                break;
            }
        }
        if (action.kind == cyberdeck_ble::action_kind::pair || action.kind == cyberdeck_ble::action_kind::cancel_pair) {
            std::memcpy(cmd.pair.addr, address, sizeof(cmd.pair.addr));
            cmd.pair.addr_type = addr_type;
        }
        if (action.kind == cyberdeck_ble::action_kind::connect ||
            action.kind == cyberdeck_ble::action_kind::reconnect) {
            std::memcpy(cmd.connect.addr, address, sizeof(cmd.connect.addr));
            cmd.connect.addr_type = addr_type;
            cmd.connect.automatic = action.kind == cyberdeck_ble::action_kind::reconnect;
        }
        (void)cyberdeck_apps::service_ports::ble_enqueue(&cmd, 0);
        /* The command queue owns the transient transport copy; do not retain
         * the passkey in the model action or UI-side vector after submission. */
        action.passkey = 0;
    }
}

void on_ble_event(const ble_mgr_event_t *event, void *) {
    if (event == nullptr || s_ble_event_queue == nullptr)
        return;
    if (xQueueSend(s_ble_event_queue, event, 0) == pdTRUE)
        return;
    /* A bounded scan may produce more reports than the UI can consume.  The
     * terminal outcome is never optional: evict one queued scan report to
     * reserve its slot, while leaving auth/connection completions intact. */
    if (event->kind == BLE_MGR_EVT_SCAN_FINISHED) {
        ble_mgr_event_t retained[9]{};
        std::size_t count = 0;
        bool evicted = false;
        ble_mgr_event_t queued{};
        while (count < 9 && xQueueReceive(s_ble_event_queue, &queued, 0) == pdTRUE) {
            if (!evicted && queued.kind == BLE_MGR_EVT_SCAN_RESULT) {
                evicted = true;
                continue;
            }
            retained[count++] = queued;
        }
        for (std::size_t i = 0; i < count; ++i)
            (void)xQueueSend(s_ble_event_queue, &retained[i], 0);
        if (evicted)
            (void)xQueueSend(s_ble_event_queue, event, 0);
    }
}

void process_ble_events(lv_timer_t *) {
    if (!ui_ingress_open())
        return;
    if (s_ble_observer == nullptr) {
        s_ble_observer = cyberdeck_apps::service_ports::ble_register_observer(on_ble_event, nullptr);
    }
    /* Restore NVS bonds once at boot before any deadline or queue work. */
    s_ble_background.restore_bonds_once(s_ble_model);
    /* Snapshot ownership only for rendering.  Deadline advancement is a
     * model concern and must run on every LVGL tick: shell-triggered scans
     * must not depend on owns_input(), an observer callback, or the event
     * queue being available. */
    bool changed = s_ble_model.owns_input();
    s_ble_model.advance_time(100);
    s_ble_background.tick(100);
    ble_submit_actions();

    /* A missing terminal GAP callback is still bounded by the pure model
     * deadline.  Keep processing the deadline even if queue setup failed. */
    ble_mgr_event_t event{};
    while (s_ble_event_queue != nullptr && xQueueReceive(s_ble_event_queue, &event, 0) == pdTRUE) {
        changed = true;
        if (event.token != 0 && event.token == s_ble_background.abandoned_token() &&
            event.kind != BLE_MGR_EVT_SCAN_FINISHED) {
            continue;
        }
        const bool background_event = s_ble_background.scan_active() && event.token == s_ble_background.scan_token();
        switch (event.kind) {
        case BLE_MGR_EVT_SCAN_RESULT: {
            cyberdeck_ble::device item;
            item.address = event.scan_result.address;
            item.addr_type = static_cast<cyberdeck_ble::address_type>(event.scan_result.addr_type);
            item.name = event.scan_result.name;
            item.rssi = event.scan_result.rssi;
            item.kind = static_cast<cyberdeck_ble::device_kind>(event.scan_result.kind);
            item.connectable = event.scan_result.connectable;
            item.paired = event.scan_result.paired;
            if (!background_event)
                (void)s_ble_scan_devices.add(item);
            /* Background scan reports never enter the interactive list: they
             * only feed the spontaneous-loss reconnect scheduler. */
            s_ble_background.on_scan_result(event, s_ble_model);
            break;
        }
        case BLE_MGR_EVT_SCAN_FINISHED: {
            if (background_event) {
                s_ble_background.on_scan_finished(event, s_ble_model);
                s_ble_scan_devices.clear();
                break;
            }
            const cyberdeck_ble::notice outcome = static_cast<cyberdeck_ble::notice>(event.scan_finished.outcome);
            if (outcome == cyberdeck_ble::notice::failed) {
                s_ble_model.scan_failed(event.token);
            } else if (outcome == cyberdeck_ble::notice::timed_out) {
                s_ble_model.scan_timed_out(event.token);
            } else {
                s_ble_model.scan_finished(event.token, s_ble_scan_devices.snapshot());
            }
            s_ble_scan_devices.clear();
            /* Successful scans have no notice text when they contain devices.
             * Render the terminal result independently from notice deduplication. */
            break;
        }
        case BLE_MGR_EVT_AUTH_REQUEST:
            s_ble_model.auth_requested(
                event.token, static_cast<cyberdeck_ble::auth_request_kind>(event.auth_request.kind),
                event.auth_request.passkey, static_cast<cyberdeck_ble::auth_io_action>(event.auth_request.io_action));
            s_shell_app.clear_ble_auth_input();
            break;
        case BLE_MGR_EVT_PAIR_FINISHED:
            s_ble_model.pairing_finished(event.token,
                                         static_cast<cyberdeck_ble::pair_outcome>(event.pair_finished.outcome));
            break;
        case BLE_MGR_EVT_CONNECTED:
            s_ble_model.connection_finished(event.token, true);
            break;
        case BLE_MGR_EVT_DISCONNECTED:
            s_ble_model.connection_finished(event.token, false);
            if (event.connection.automatic)
                s_ble_background.advance_target(s_ble_model);
            break;
        default:
            break;
        }
    }
    /* When idle with an armed cycle (first boot or spontaneous loss with no
     * pending event), keep the background observer progressing without
     * touching the visible screen or the terminal. */
    s_ble_background.maybe_reconnect(s_ble_model);
    if (s_ble_model.current_screen() != cyberdeck_ble::screen::auth)
        s_shell_app.clear_ble_auth_input();
    refresh_ble_status();
    if (changed) {
        ble_submit_actions();
        sync_ble_transient_block();
        const std::string notice = s_ble_model.notice_text();
        if (!notice.empty() && notice != s_ble_last_notice) {
            append_line(notice + "\n");
        }
        s_ble_last_notice = notice;
        render_terminal();
    }
}

bool cancel_wifi_survey_scan(bool wait_for_callback = false);
void drain_wifi_survey_scan_results();

void on_wifi_state(const wifi_status_t *status, bool enabled, void *context);

bool destroy_ui_resource_handles() {
    if (s_portal_visible)
        return false;
    /* W: FAIL-CLOSED ANTES de qualquer teardown/delecao.  Se o listener Wi-Fi
     * nao puder ser removido com ACK, a UI inteira fica intacta e o caller
     * recebe false (nada de destruicao parcial).  Sem espera: timeout 0 porque
     * o init roda sob o display lock. */
    const esp_err_t wifi_listener_removed =
        cyberdeck_apps::service_ports::wifi_remove_state_callback_bounded(on_wifi_state, nullptr, 0);
    if (wifi_listener_removed != ESP_OK) {
        ESP_LOGW("cyberdeck_ui", "wifi state listener nao removido (%s); cleanup abortado sem destruir UI",
                 esp_err_to_name(wifi_listener_removed));
        return false;
    }
    /* Quiesce producers before deleting their LVGL callback targets. */
    s_keyboard_dispatch.stop();
    cyberdeck_cat_worker_teardown();
    cyberdeck_completion_worker::teardown();
    s_wifi_survey.clear();
    wifi_survey_export_controller().cancel_confirmation();
    const bool survey_scan_quiet = cancel_wifi_survey_scan(true);
    if (s_clock_timer != nullptr) {
        lv_timer_del(s_clock_timer);
        s_clock_timer = nullptr;
    }
    if (s_wifi_state_timer != nullptr) {
        lv_timer_del(s_wifi_state_timer);
        s_wifi_state_timer = nullptr;
    }
    if (s_wifi_scan_timer != nullptr) {
        lv_timer_del(s_wifi_scan_timer);
        s_wifi_scan_timer = nullptr;
    }
    if (s_ble_timer != nullptr) {
        lv_timer_del(s_ble_timer);
        s_ble_timer = nullptr;
    }
    if (s_ssh_timer != nullptr) {
        lv_timer_del(s_ssh_timer);
        s_ssh_timer = nullptr;
    }
    if (s_wifi_audit_timer != nullptr) {
        lv_timer_del(s_wifi_audit_timer);
        s_wifi_audit_timer = nullptr;
    }
    if (s_wifi_survey_timer != nullptr) {
        lv_timer_del(s_wifi_survey_timer);
        s_wifi_survey_timer = nullptr;
    }
    if (s_battery_timer != nullptr) {
        lv_timer_del(s_battery_timer);
        s_battery_timer = nullptr;
    }
    if (s_terminal_output_timer != nullptr) {
        lv_timer_del(s_terminal_output_timer);
        s_terminal_output_timer = nullptr;
    }
    if (s_music_status_timer != nullptr) {
        lv_timer_del(s_music_status_timer);
        s_music_status_timer = nullptr;
    }
    if (s_image_status_timer != nullptr) {
        lv_timer_del(s_image_status_timer);
        s_image_status_timer = nullptr;
    }
    if (s_ota_timer != nullptr) {
        lv_timer_del(s_ota_timer);
        s_ota_timer = nullptr;
    }
    s_ota_modal = nullptr;
    s_ota_title = nullptr;
    s_ota_confirm_buttons[0] = nullptr;
    s_ota_confirm_buttons[1] = nullptr;
    s_ota_visible = false;
    if (s_portal_code != nullptr)
        lv_label_set_text(s_portal_code, ""); /* the six-character code never lingers */
    s_terminal_view.deinit();
    /* A deinit during BLE authentication must not leave the passkey resident.
     * Detaching also drops the console the shell application owns. */
    s_shell_app.detach_console();
    auto &window_manager = cyberdeck_window_manager_adapter::global();
    if (!s_shell_view_context.empty()) {
        (void)window_manager.policy().begin_teardown(s_shell_view_context);
        (void)window_manager.policy().remove(s_shell_view_context);
        s_shell_view_context = {};
    }
    cyberdeck_editor::global_application().unbind_input();
    (void)cyberdeck_editor::global_application().stop();
    if (!s_editor_view_context.empty()) {
        (void)window_manager.policy().begin_teardown(s_editor_view_context);
        (void)window_manager.policy().remove(s_editor_view_context);
        s_editor_view_context = {};
    }
    s_music_manager.deactivate();
    s_music_view.destroy();
    /* The view owns the decoded frame: deleting it here is what makes the
     * later application stop safe. */
    s_image_view.destroy();
    window_manager.deinit();
    s_header_view = {};
    s_terminal_view = {};
    s_editor_view.destroy();
    s_music_ui_active = false;
    s_terminal = nullptr;
    s_keyboard = nullptr;
    s_wifi_audit.teardown();
    if (s_ble_observer != nullptr) {
        cyberdeck_apps::service_ports::ble_unregister_observer(s_ble_observer);
        s_ble_observer = nullptr;
    }
    if (s_ble_event_queue != nullptr) {
        vQueueDelete(s_ble_event_queue);
        s_ble_event_queue = nullptr;
    }
    s_ssh_expected_generation = 0;
    const bool ssh_stopped = cyberdeck_apps::service_ports::ssh_disconnect_and_wait(k_ssh_disconnect_timeout_ms);
    if (s_ssh_event_queue != nullptr) {
        if (ssh_stopped) {
            vQueueDelete(s_ssh_event_queue);
            s_ssh_event_queue = nullptr;
        } else {
            ESP_LOGE("cyberdeck_ui", "Timeout ao encerrar task SSH; fila mantida para evitar use-after-delete");
        }
    }
    if (s_wifi_scan_context_mutex != nullptr) {
        vSemaphoreDelete(s_wifi_scan_context_mutex);
        s_wifi_scan_context_mutex = nullptr;
    }
    if (s_wifi_scan_queue != nullptr) {
        vQueueDelete(s_wifi_scan_queue);
        s_wifi_scan_queue = nullptr;
    }
    if (survey_scan_quiet) {
        drain_wifi_survey_scan_results();
        if (s_wifi_survey_scan_queue != nullptr) {
            vQueueDelete(s_wifi_survey_scan_queue);
            s_wifi_survey_scan_queue = nullptr;
        }
        if (s_wifi_survey_context_mutex != nullptr) {
            vSemaphoreDelete(s_wifi_survey_context_mutex);
            s_wifi_survey_context_mutex = nullptr;
        }
        if (s_wifi_survey_callback_done != nullptr) {
            vSemaphoreDelete(s_wifi_survey_callback_done);
            s_wifi_survey_callback_done = nullptr;
        }
    } else {
        ESP_LOGE("cyberdeck_ui", "Timeout aguardando callback survey; fila e mutex mantidos em quarentena");
    }
    if (s_wifi_state_queue != nullptr) {
        vQueueDelete(s_wifi_state_queue);
        s_wifi_state_queue = nullptr;
    }
    s_ui_ready = false;
    return true;
}

void hidden(lv_obj_t *obj, bool value);
void local_key(uint32_t key);
void music_indicator_action(void *context);

void on_completion_result(cyberdeck_completion_worker::result &completed, void *) {
    /* A0: init falho fecha o ingresso; o resultado continua pertencendo ao
     * worker (nao liberamos nada aqui). */
    if (!ui_ingress_open())
        return;
    /* Callback entregue no contexto LVGL; a sessao valida token e linha. */
    s_shell_app.apply_completion_result(completed.token, completed.items, completed.count, completed.truncated);
    render_terminal();
}

void on_cat_result(const char *output, size_t output_length, bool accepted, void *) {
    /* A0: init falho fecha o ingresso antes de qualquer deref de UI; o buffer
     * `output` continua sendo do worker (nenhum free aqui). */
    if (!ui_ingress_open())
        return;
    auto sanitize_for_lvgl = [](const char *input, size_t input_length) {
        std::string clean;
        if (input == nullptr)
            return clean;
        constexpr size_t limit = TERMINAL_LIMIT;
        const unsigned char *bytes = reinterpret_cast<const unsigned char *>(input);
        const auto replacement = [&clean]() {
            if (clean.size() + 3 <= TERMINAL_LIMIT)
                clean.append("\xEF\xBF\xBD");
        };
        for (size_t i = 0; i < input_length && clean.size() < limit;) {
            const unsigned char first = bytes[i];
            if (first < 0x80) {
                if (first == '\n' || first == '\r' || first == '\t' || (first >= 0x20 && first != 0x7F))
                    clean.push_back(static_cast<char>(first));
                else
                    replacement();
                ++i;
                continue;
            }
            size_t length = first >= 0xF0 ? 4 : first >= 0xE0 ? 3 : first >= 0xC2 ? 2 : 0;
            uint32_t codepoint = first & (length == 4 ? 0x07 : length == 3 ? 0x0F : 0x1F);
            bool valid = length != 0;
            for (size_t j = 1; valid && j < length; ++j) {
                if (i + j >= input_length || (bytes[i + j] & 0xC0) != 0x80)
                    valid = false;
                else
                    codepoint = (codepoint << 6) | (bytes[i + j] & 0x3F);
            }
            if (valid && ((length == 2 && codepoint < 0x80) || (length == 3 && codepoint < 0x800) ||
                          (length == 4 && (codepoint < 0x10000 || codepoint > 0x10FFFF)) ||
                          (codepoint >= 0xD800 && codepoint <= 0xDFFF)))
                valid = false;
            if (!valid) {
                replacement();
                ++i;
                continue;
            }
            if (clean.size() + length > limit)
                break;
            clean.append(reinterpret_cast<const char *>(bytes + i), length);
            i += length;
        }
        return clean;
    };
    const std::string safe_output = sanitize_for_lvgl(output, output_length);
    if (accepted)
        append_line(safe_output);
    else
        append_line(output != nullptr && output_length != 0 ? safe_output : "cat: operation rejected\n");
    render_terminal();
}

void on_keyboard_event(const char *text, size_t length, uint8_t modifier, uint32_t special_key,
                       cyberdeck_keyboard_dispatch::event_origin origin, void *) {
    if (!ui_ingress_open())
        return;
    /* A origem e por evento e chega pelo dispatcher; o fence de input (que vai
     * consumir isto) pertence a uma fatia posterior. */
    (void)origin;
    /* lv_async_call invokes this on the LVGL task.  In particular, do not
     * acquire bsp_display_lock here: this callback is already in that
     * context, and some of the paths below can synchronously render. */
    if (screen_off_is_active()) {
        screen_off_turn_on();
        return;
    }
    /* Fence de input: remote sempre negado quando armado; physical so passa
     * para a confirmacao fisica (modal OTA/portal).  Late callback que estava
     * agendado antes do fence tambem e rechecado aqui, pela origem do evento. */
    const auto fence_source = origin == cyberdeck_keyboard_dispatch::event_origin::physical
                                  ? cyberdeck_portal::input_fence::source::physical
                                  : cyberdeck_portal::input_fence::source::remote;
    if (!portal_input_allowed(fence_source))
        return;
    if (s_portal_visible) {
        if (origin == cyberdeck_keyboard_dispatch::event_origin::physical &&
            (special_key == LV_KEY_ENTER || special_key == LV_KEY_ESC))
            portal_request_close();
        return;
    }
    if (s_ota_visible) {
        if (special_key == LV_KEY_ENTER)
            (void)cyberdeck_ota::decide(true);
        else if (special_key == LV_KEY_ESC)
            (void)cyberdeck_ota::decide(false);
        return;
    }
    lv_display_trigger_activity(lv_disp_get_default());
    if (s_keyboard)
        hidden(s_keyboard, true);
    auto &editor_app = cyberdeck_editor::global_application();
    auto &editor = editor_app;
    if (!s_editor_view_context.empty() && !editor_app.document().path().empty()) {
        const bool ctrl = (modifier & 0x01U) != 0;
        if (ctrl && text != nullptr && length == 1) {
            const char shortcut = static_cast<char>(std::tolower(static_cast<unsigned char>(text[0])));
            if (shortcut == 'f') {
                s_editor_search_mode = true;
                s_editor_search.clear();
                render_terminal();
                return;
            }
            if (shortcut == 's' || shortcut == 'q' || shortcut == 'z' || shortcut == 'y') {
                const bool succeeded = editor.handle_shortcut(shortcut);
                if (!succeeded && !editor.save_diagnostic().empty()) {
                    append_line(std::string(editor.save_diagnostic()) + "\n");
                }
                render_terminal();
                return;
            }
            /* Clipboard shortcuts are unsupported; reject them instead of
             * silently inserting C/V/X into the document. */
            if (shortcut == 'c' || shortcut == 'v' || shortcut == 'x')
                return;
        }
        if (s_editor_search_mode) {
            if (special_key == LV_KEY_ESC) {
                s_editor_search_mode = false;
                s_editor_search.clear();
            } else if (special_key == LV_KEY_ENTER) {
                (void)editor.search(s_editor_search);
                s_editor_search_mode = false;
            } else if (text != nullptr && length != 0 && s_editor_search.size() + length <= 128) {
                s_editor_search.append(text, length);
            }
            render_terminal();
            return;
        }
        if (editor_app.close_requested()) {
            if (special_key == LV_KEY_ESC)
                editor.cancel_close();
            else if (special_key == LV_KEY_ENTER) {
                // clang-format off
                if (editor.save_current()) editor.discard_and_close();
                // clang-format on
                else if (!editor.save_diagnostic().empty()) {
                    append_line(std::string(editor.save_diagnostic()) + "\n");
                }
            } else if (text != nullptr && length == 1 && (text[0] == 'd' || text[0] == 'D')) {
                editor.discard_and_close();
            }
            render_terminal();
            return;
        }
        if (text != nullptr && length != 0) {
            (void)editor.handle_key(cyberdeck_editor::key::character, std::string_view(text, length));
            render_terminal();
            return;
        }
        const auto route = [&](std::uint32_t value, cyberdeck_editor::key pressed) {
            if (special_key == value) {
                (void)editor.handle_key(pressed);
                return true;
            }
            return false;
        };
        if (special_key == LV_KEY_ESC) {
            // clang-format off
            if (editor.document().dirty()) editor.request_close();
            // clang-format on
            else
                editor.discard_and_close();
            render_terminal();
            return;
        }
        if (route(LV_KEY_LEFT, cyberdeck_editor::key::left) || route(LV_KEY_RIGHT, cyberdeck_editor::key::right) ||
            route(LV_KEY_UP, cyberdeck_editor::key::up) || route(LV_KEY_DOWN, cyberdeck_editor::key::down) ||
            route(LV_KEY_BACKSPACE, cyberdeck_editor::key::backspace) ||
            route(LV_KEY_DEL, cyberdeck_editor::key::del) || route(LV_KEY_ENTER, cyberdeck_editor::key::enter)) {
            render_terminal();
            return;
        }
    }
    if (image_view_active()) {
        /* The bitmap owns the screen: typed text must not accumulate in the
         * hidden shell line.  Only the navigation keys have a meaning here. */
        if (special_key)
            local_key(special_key);
        return;
    }
    if (s_music_ui_active) {
        if (s_music_view.command_open()) {
            if (text != nullptr && length > 0) {
                s_music_command_input.insert_text(std::string_view(text, length));
            } else if (special_key != 0) {
                (void)music_command_key(special_key);
            }
            s_music_view.set_command_text(s_music_command_input.text());
            s_music_view.set_command_cursor(s_music_command_input.cursor());
            render_terminal();
            return;
        }
        if (text != nullptr && length == 1 && (text[0] == '+' || text[0] == '-')) {
            (void)s_music_manager.handle(text[0] == '+' ? cyberdeck_music_manager::key::volume_up
                                                        : cyberdeck_music_manager::key::volume_down);
        } else if (text != nullptr && length == 1 && (text[0] == 'p' || text[0] == 'P')) {
            (void)s_music_manager.handle(cyberdeck_music_manager::key::play_selected);
        } else if (text != nullptr && length > 0) {
            (void)s_music_manager.handle(cyberdeck_music_manager::key::other);
        } else if (special_key) {
            local_key(special_key);
        }
        return;
    }
    if (music_view_opening()) {
        (void)s_music_manager.handle(cyberdeck_music_manager::key::other);
        return;
    }
    if (text != nullptr && text[0] != '\0' && length != 0) {
        /* A modified key is an SSH escape sequence, not text.  The session
         * owns that decision; the UI only reports the modifier. */
        if (modifier & 0x01U && length == 1) {
            (void)s_shell_app.insert_modified_key(text[0], modifier);
        } else {
            (void)s_shell_app.insert_physical_text(text, length);
        }
    } else if (special_key) {
        local_key(special_key);
    }
}

struct wifi_scan_context {
    std::uint64_t generation;
};
std::uint64_t s_wifi_scan_generation = 0;
wifi_scan_context *s_wifi_scan_context = nullptr;

struct RenderGuard {
    RenderGuard() {
        s_rendering = true;
    }
    ~RenderGuard() {
        s_rendering = false;
    }
};

void zero_string(std::string &s) {
    if (!s.empty()) {
        memset(&s[0], 0, s.size());
        s.clear();
    }
}

void wipe_wifi_actions(std::vector<cyberdeck_wifi::action> &actions) {
    for (auto &action : actions)
        zero_string(action.password);
    actions.clear();
}

/* Prompt, line fitting and the UTF-8 helpers belong to the shell application
 * (cyberdeck_shell_console); the view only measures the scrollback it renders
 * around them. */
using cyberdeck_shell_console::truncate_left_utf8;
using cyberdeck_shell_console::utf8_char_count;
using cyberdeck_shell_console::utf8_valid_start_offset;

void disable_scrolling(lv_obj_t *obj) {
    lv_obj_set_scroll_dir(obj, LV_DIR_NONE);
    lv_obj_set_scroll_chain(obj, false);
    lv_obj_set_scrollbar_mode(obj, LV_SCROLLBAR_MODE_OFF);
}

void style_base(lv_obj_t *obj, lv_color_t bg, lv_color_t text) {
    lv_obj_set_style_bg_color(obj, bg, 0);
    lv_obj_set_style_text_color(obj, text, 0);
    lv_obj_set_style_text_font(obj, &cyberdeck_font, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
}

/* The default theme runs in light mode, so every `lv_btn` inherits a rounded
 * radius and a grey drop shadow (width 3, opacity 50, offset down 3).  On the
 * dark OTA panel that shadow paints a light band along the bottom edge, which
 * reads as a border.  Overlays flatten the inherited chrome explicitly. */
void flatten_btn_chrome(lv_obj_t *obj) {
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_outline_width(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
    lv_obj_set_style_shadow_opa(obj, LV_OPA_TRANSP, 0);
}
void hidden(lv_obj_t *obj, bool value) {
    if (obj)
        lv_obj_set_hidden(obj, value);
}

void refresh_ble_status() {
    s_header_view.update_ble(s_ble_model.is_connected());
}

bool music_view_opening() {
    if (s_music_ui_active || cyberdeck_apps::global_runtime().active_foreground() != "cyberdeck.music")
        return false;
    if (!s_music_manager.active())
        (void)s_music_manager.open();
    return true;
}

bool refresh_music_browser_snapshot(cyberdeck_music::application &music) {
    return music.get_browser_snapshot(s_music_browser_snapshot);
}

void refresh_battery_status() {
    cyberdeck_battery_protection::snapshot value{};
    if (!battery_protection_started() || !battery_protection_get_policy_snapshot(&value)) {
        s_header_view.update_battery({});
        return;
    }

    /* The pure view owns the state -> visibility/percentage/glyph mapping; the
     * LVGL layer only applies the result to the three labels. */
    const cyberdeck_battery_view::presentation shown =
        cyberdeck_battery_view::resolve(cyberdeck_battery_view::from_snapshot(value));
    s_header_view.update_battery(shown);
}

void process_battery_protection(lv_timer_t *) {
    if (!ui_ingress_open())
        return;
    refresh_battery_status();
}

void process_music_status(lv_timer_t *) {
    if (!ui_ingress_open())
        return;
    auto &music = cyberdeck_music::global_application();
    const bool music_is_foreground = cyberdeck_apps::global_runtime().active_foreground() == "cyberdeck.music";
    cyberdeck_music::snapshot playback{};
    const bool has_playback_snapshot = music.player_snapshot(playback);
    s_header_view.update_music(cyberdeck_music_header_visibility::should_show(
        music_is_foreground, has_playback_snapshot ? playback.state : cyberdeck_music::playback_state::stopped));
    if (s_music_ui_active && !music_is_foreground) {
        (void)s_keyboard_dispatch.invalidate_pending();
        s_music_ui_active = false;
        s_music_manager.deactivate();
        s_music_view.destroy();
    }
    if (music.consume_player_request()) {
        s_music_ui_active = false;
        (void)s_music_manager.open();
        /* Reopening the view must not resurrect feedback from a previous
         * failed close. */
        s_music_command_input.set_feedback(std::string_view{});
        if (!s_music_view.create(s_menu, music_view_action, nullptr)) {
            s_music_manager.deactivate();
            return;
        }
    }
    if (s_music_manager.active() && music.get_browser_scan_state() == cyberdeck_music::browser_scan_state::idle) {
        if (refresh_music_browser_snapshot(music) && s_music_browser_snapshot.count == 0 &&
            std::string_view(s_music_browser_snapshot.directory.data()) == "/musica")
            (void)music.browser_scan("/musica");
    }
    if (s_music_ui_active) {
        const auto status = cyberdeck_music::global_application().player_command("status");
        const auto tracks = cyberdeck_music::global_application().player_command("list");
        std::string text = status.output;
        text += tracks.output;
        text += s_music_command_input.feedback();
        s_music_view.render(text);
        /* The track identity region is fed by the playback snapshot itself, not
         * by the status text or the browser, so it survives render_browser() and
         * never shows a merely selected track. */
        if (has_playback_snapshot)
            s_music_view.render_now_playing(playback.current);
        if (refresh_music_browser_snapshot(music))
            s_music_view.render_browser(s_music_browser_snapshot, music.browser_scan_active());
    } else if (s_music_manager.active() && s_music_view.exists()) {
        const auto status = music.player_command("status");
        const auto tracks = music.player_command("list");
        std::string text = status.output;
        text += tracks.output;
        text += s_music_command_input.feedback();
        s_music_view.render(text);
        if (has_playback_snapshot)
            s_music_view.render_now_playing(playback.current);
        if (refresh_music_browser_snapshot(music))
            s_music_view.render_browser(s_music_browser_snapshot, music.browser_scan_active());
        s_music_view.set_visible(true);
        if (!s_keyboard_dispatch.invalidate_pending()) {
            s_music_view.set_visible(false);
            s_music_manager.deactivate();
            return;
        }
        (void)s_music_manager.activate();
        s_music_ui_active = true;
    }
}

/* The clock timer owns only the header clock; the battery snapshot has its own
 * 1000 ms timer (process_battery_protection).  Sampling the policy from both
 * timers in the same tick made every second observation measure 0 ms of
 * elapsed time and reset the state-of-charge quiet window. */
/* ---------------------------------------------------------------------------
 * Image viewer (cyberdeck.image_viewer)
 *
 * The application decodes on its own worker; this timer is the only place that
 * installs a frame, so the widget never points at memory the worker could
 * retire.  The view takes ownership of the pixels, and it is destroyed before
 * the supervisor stops the application, therefore no buffer can be freed under
 * a live `lv_image_set_src()` pointer.
 * ------------------------------------------------------------------------- */
bool image_viewer_foreground() {
    return cyberdeck_apps::global_runtime().active_foreground() == "cyberdeck.image_viewer";
}

bool image_view_active() {
    return image_viewer_foreground() && s_image_view.exists();
}

void leave_image_viewer() {
    /* The view owns its frame, so it can stay alive during the switch: if the
     * supervisor cannot stop the application (bounded join exhausted) the
     * bitmap is still displayed instead of leaving an empty screen. */
    if (cyberdeck_apps::global_runtime().switch_foreground("cyberdeck.shell"))
        s_image_view.destroy();
    s_image_chrome = cyberdeck_image::viewer_chrome{};
    render_terminal();
}

bool image_navigate(int direction) {
    cyberdeck_image::navigation_target target{};
    if (!cyberdeck_image::global_application().navigate(direction, &target))
        return true; /* consumed: clamped at the edge or no worker to accept it */
    /* D11/C9: an accepted request moves the indicator at once.  From a displayed
     * error the message is cleared here (no bitmap); from a displayed frame the
     * old frame and its index stay together until the result arrives. */
    s_image_chrome = cyberdeck_image::chrome_after_accept(s_image_chrome, target.name.data(), target.index,
                                                          target.count, target.truncated);
    s_image_view.apply_chrome(s_image_chrome);
    return true;
}

bool image_local_key(uint32_t key) {
    if (!image_viewer_foreground())
        return false;
    const cyberdeck_image::image_key mapped = key == LV_KEY_LEFT    ? cyberdeck_image::image_key::previous
                                              : key == LV_KEY_RIGHT ? cyberdeck_image::image_key::next
                                              : key == LV_KEY_ESC   ? cyberdeck_image::image_key::escape
                                                                    : cyberdeck_image::image_key::other;
    /* `exists()` (not `has_image()`): a recoverable error keeps the surface, so
     * the arrows must keep browsing toward a valid image. */
    switch (cyberdeck_image::classify_image_key(true, s_image_view.exists(), mapped)) {
    case cyberdeck_image::key_action::exit:
        leave_image_viewer();
        return true;
    case cyberdeck_image::key_action::previous:
        return image_navigate(-1);
    case cyberdeck_image::key_action::next:
        return image_navigate(1);
    case cyberdeck_image::key_action::pass_through:
        break;
    }
    return false;
}

void abandon_image_view(const char *message) {
    if (message != nullptr && message[0] != '\0') {
        append_output(message, std::strlen(message));
    }
    s_image_view.destroy();
    s_image_chrome = cyberdeck_image::viewer_chrome{};
    (void)cyberdeck_apps::global_runtime().switch_foreground("cyberdeck.shell");
    render_terminal();
}

void process_image_status(lv_timer_t *) {
    if (!ui_ingress_open())
        return;
    auto &app = cyberdeck_image::global_application();
    cyberdeck_image::published_image delivered{};
    if (app.take_published(delivered)) {
        if (!s_image_view.exists() && !s_image_view.create(s_menu)) {
            app.release(delivered);
            abandon_image_view("image: display unavailable\n");
            return;
        }
        if (!s_image_view.set_image(delivered)) {
            app.release(delivered);
            abandon_image_view("image: display unavailable\n");
            return;
        }
        s_image_chrome = cyberdeck_image::chrome_after_publish(delivered.name.data(), delivered.index, delivered.count,
                                                               delivered.truncated);
        s_image_view.apply_chrome(s_image_chrome);
    }
    cyberdeck_image::viewer_chrome recovered{};
    if (app.take_recoverable_error(recovered)) {
        /* AC-IMGF-07/D10: a recoverable navigation failure is chrome of the
         * viewer - the app stays in the foreground and the message never reaches
         * the terminal.  Only a display that cannot host the surface falls back
         * to the baseline abandon (TEST-IMGF-RNAV-13). */
        if (image_viewer_foreground()) {
            if (!s_image_view.exists() && !s_image_view.create(s_menu)) {
                abandon_image_view("image: display unavailable\n");
                return;
            }
            s_image_chrome = recovered;
            s_image_view.apply_chrome(s_image_chrome);
        }
        return;
    }
    std::string notice;
    if (app.take_notice(notice)) {
        abandon_image_view(notice.c_str());
        return;
    }
    const bool foreground = image_viewer_foreground();
    if (!foreground && s_image_view.exists())
        s_image_view.destroy();
    if (!foreground)
        s_image_chrome = cyberdeck_image::viewer_chrome{};
    if (!foreground && app.running() && app.state() == cyberdeck_image::viewer_state::error) {
        /* A rejected load already reported its message through the shell, but
         * the supervisor made this application the foreground before
         * `execute`; hand the console back instead of eating every key. */
        (void)cyberdeck_apps::global_runtime().switch_foreground("cyberdeck.shell");
        render_terminal();
    }
}

void update_clock(lv_timer_t *) {
    if (!ui_ingress_open())
        return;
    std::string text;
    const time_t now = time(nullptr);
    /* An unset RTC commonly reports an early Unix epoch.  Do not expose that
     * value as if it were a usable wall clock. */
    if (now >= static_cast<time_t>(1577836800)) {
        struct tm utc = {};
        if (gmtime_r(&now, &utc) != nullptr) {
            const cyberdeck_clock_time_t utc_time = {
                static_cast<int16_t>(utc.tm_year + 1900), static_cast<uint8_t>(utc.tm_mon + 1),
                static_cast<uint8_t>(utc.tm_mday), static_cast<uint8_t>(utc.tm_hour), static_cast<uint8_t>(utc.tm_min)};
            cyberdeck_clock_time_t local = {};
            char formatted[sizeof("DD/MM/YYYY HH:MM")];
            if (cyberdeck_clock_from_utc(&utc_time, CYBERDECK_CLOCK_GMT_MINUS_3_OFFSET_MIN, &local) != false &&
                cyberdeck_format_clock(formatted, sizeof(formatted), &local) != 0) {
                text = formatted;
            }
        }
    }
    if (text == s_last_clock_text)
        return;
    s_last_clock_text = text;
    s_header_view.update_clock(text.c_str());
}

void process_wifi_state(lv_timer_t *) {
    if (!ui_ingress_open())
        return;
    /* Listener callbacks (including the HTTP screenshot server) are dispatched
     * only here, in the display task; Wi-Fi event tasks handle snapshots only. */
    cyberdeck_apps::service_ports::wifi_process_state_callbacks();
    if (s_wifi_state_queue == nullptr)
        return;
    wifi_state_update update = {};
    if (xQueueReceive(s_wifi_state_queue, &update, 0) != pdTRUE)
        return;

    const wifi_status_t *status = &update.status;
    const bool enabled = update.enabled;
    s_latest_wifi_status = *status;
    if (s_wifi_ui_state == cyberdeck_shell_session::wifi_ui_state_t::CONNECTING &&
        s_wifi_model.active_connection_token() == s_shell_app.wifi_model_connection_token() &&
        status->connection_token == s_shell_app.wifi_connection_token()) {
        if (status->connected && status->has_ip) {
            s_wifi_model.connection_callback(s_shell_app.wifi_model_connection_token(),
                                             cyberdeck_wifi::connection_event::connected);
            s_wifi_model.connection_callback(s_shell_app.wifi_model_connection_token(),
                                             cyberdeck_wifi::connection_event::has_ip);
            auto completed_actions = s_wifi_model.take_actions();
            wipe_wifi_actions(completed_actions);
            s_shell_app.invalidate_wifi_connection();
            append_line("Wi-Fi connected.\n");
            s_wifi_ui_state = cyberdeck_shell_session::wifi_ui_state_t::IDLE;
            s_shell_app.clear_editor();
            render_terminal();
        } else if (!status->connected) {
            s_wifi_model.connection_callback(s_shell_app.wifi_model_connection_token(),
                                             cyberdeck_wifi::connection_event::failed);
            auto failed_actions = s_wifi_model.take_actions();
            wipe_wifi_actions(failed_actions);
            s_shell_app.invalidate_wifi_connection();
            append_line("Wi-Fi connection failed or timed out.\n");
            s_wifi_ui_state = cyberdeck_shell_session::wifi_ui_state_t::IDLE;
            s_shell_app.clear_editor();
            render_terminal();
        }
    }
    const bool lit = cyberdeck_wifi_indicator_is_lit(enabled, status->connected, status->has_ip);
    /* This callback is run by LVGL's timer handler, i.e. the display/UI
     * context.  Do not take bsp_display_lock() here: the display task already
     * owns it, and taking it again would deadlock. */
    s_header_view.update_wifi(lit);
}

void process_wifi_scan(lv_timer_t *) {
    if (!ui_ingress_open())
        return;
    if (s_wifi_scan_queue == nullptr)
        return;

    wifi_scan_result *result = nullptr;
    if (xQueueReceive(s_wifi_scan_queue, &result, 0) != pdTRUE || result == nullptr)
        return;

    const int count = result->count < 0 ? 0 : (result->count > WIFI_SCAN_MAX_APS ? WIFI_SCAN_MAX_APS : result->count);
    if (result->generation == s_wifi_scan_generation &&
        s_wifi_ui_state == cyberdeck_shell_session::wifi_ui_state_t::SCANNING &&
        s_wifi_model.active_scan_token() == result->generation &&
        s_wifi_model.current_screen() == cyberdeck_wifi::screen::search) {
        std::vector<cyberdeck_wifi::access_point> model_aps;
        for (int i = 0; i < count; ++i) {
            model_aps.push_back({reinterpret_cast<const char *>(result->aps[i].ssid), result->aps[i].rssi,
                                 result->aps[i].authmode == WIFI_AUTH_OPEN, false});
        }
        s_wifi_model.scan_complete(result->generation, model_aps);
        if (count == 0) {
            append_line("No Wi-Fi networks found.\n");
            s_wifi_ui_state = cyberdeck_shell_session::wifi_ui_state_t::IDLE;
        } else {
            s_wifi_search_menu.set_aps(result->aps, count);
            if (s_wifi_search_menu.count() == 0) {
                append_line("No Wi-Fi networks found.\n");
                s_wifi_ui_state = cyberdeck_shell_session::wifi_ui_state_t::IDLE;
            } else {
                s_wifi_ui_state = cyberdeck_shell_session::wifi_ui_state_t::SEARCH_SELECT;
            }
        }
        render_terminal();
    }
    delete result;
}

void on_wifi_survey_scan_done(const wifi_ap_record_t *aps, int count, void *ctx) {
    auto *scan = static_cast<wifi_survey_scan_context *>(ctx);
    if (scan == nullptr)
        return;
    s_wifi_survey_active_callback_sequence.store(scan->callback_sequence, std::memory_order_release);
    wifi_survey_scan_result *result = new (std::nothrow) wifi_survey_scan_result{};
    if (result != nullptr) {
        result->request = scan->request;
        const int bounded = aps == nullptr || count <= 0 ? 0 : (count > WIFI_SCAN_MAX_APS ? WIFI_SCAN_MAX_APS : count);
        for (int i = 0; i < bounded; ++i) {
            auto &item = result->items[result->count++];
            std::size_t ssid_size = 0;
            while (ssid_size < sizeof(aps[i].ssid) && aps[i].ssid[ssid_size] != '\0')
                ++ssid_size;
            item.ssid_known = ssid_size != 0;
            for (std::size_t j = 0; j < ssid_size && j + 1 < sizeof(item.ssid); ++j) {
                const unsigned char byte = aps[i].ssid[j];
                item.ssid[j] = byte >= 0x20 && byte <= 0x7e && byte != '|' ? static_cast<char>(byte) : '?';
            }
            item.ssid[std::min(ssid_size, sizeof(item.ssid) - 1)] = '\0';
            std::snprintf(item.bssid, sizeof(item.bssid), "%02x:%02x:%02x:%02x:%02x:%02x",
                          static_cast<unsigned>(aps[i].bssid[0]), static_cast<unsigned>(aps[i].bssid[1]),
                          static_cast<unsigned>(aps[i].bssid[2]), static_cast<unsigned>(aps[i].bssid[3]),
                          static_cast<unsigned>(aps[i].bssid[4]), static_cast<unsigned>(aps[i].bssid[5]));
            item.channel = aps[i].primary;
            item.security = static_cast<std::uint8_t>(aps[i].authmode);
            item.rssi = aps[i].rssi;
        }
        if (s_wifi_survey_scan_queue == nullptr || xQueueSend(s_wifi_survey_scan_queue, &result, 0) != pdTRUE) {
            delete result;
        }
    }
    const std::uint64_t completed_sequence = scan->callback_sequence;
    if (s_wifi_survey_context_mutex != nullptr &&
        xSemaphoreTake(s_wifi_survey_context_mutex, portMAX_DELAY) == pdTRUE) {
        if (s_wifi_survey_scan_context == scan)
            s_wifi_survey_scan_context = nullptr;
        xSemaphoreGive(s_wifi_survey_context_mutex);
    }
    delete scan;
    s_wifi_survey_completed_callback_sequence.store(completed_sequence, std::memory_order_release);
    if (s_wifi_survey_callback_done != nullptr)
        (void)xSemaphoreGive(s_wifi_survey_callback_done);
    s_wifi_survey_active_callback_sequence.store(0, std::memory_order_release);
}

bool wait_wifi_survey_callback(std::uint64_t sequence) {
    if (sequence == 0)
        return true;
    if (s_wifi_survey_callback_done == nullptr)
        return false;
    const TickType_t started = xTaskGetTickCount();
    const TickType_t budget = pdMS_TO_TICKS(1000);
    for (;;) {
        const TickType_t elapsed = xTaskGetTickCount() - started;
        if (elapsed >= budget)
            return false;
        const TickType_t remaining = budget - elapsed;
        if (xSemaphoreTake(s_wifi_survey_callback_done, remaining) != pdTRUE)
            return false;
        if (s_wifi_survey_completed_callback_sequence.load(std::memory_order_acquire) == sequence)
            return true;
    }
}

void drain_wifi_survey_scan_results() {
    if (s_wifi_survey_scan_queue == nullptr)
        return;
    wifi_survey_scan_result *result = nullptr;
    while (xQueueReceive(s_wifi_survey_scan_queue, &result, 0) == pdTRUE) {
        delete result;
        result = nullptr;
    }
}

bool cancel_wifi_survey_scan(bool wait_for_callback) {
    wifi_survey_scan_context *scan = nullptr;
    std::uint64_t sequence = 0;
    if (s_wifi_survey_context_mutex != nullptr &&
        xSemaphoreTake(s_wifi_survey_context_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
        scan = s_wifi_survey_scan_context;
        if (scan != nullptr)
            sequence = scan->callback_sequence;
        xSemaphoreGive(s_wifi_survey_context_mutex);
    } else if (s_wifi_survey_context_mutex != nullptr) {
        return false;
    }

    if (scan == nullptr) {
        const std::uint64_t active_sequence = s_wifi_survey_active_callback_sequence.load(std::memory_order_acquire);
        return active_sequence == 0 || (wait_for_callback && wait_wifi_survey_callback(active_sequence));
    }

    const bool callback_owned = cyberdeck_apps::service_ports::wifi_cancel_scan(on_wifi_survey_scan_done, scan);
    bool caller_owns = false;
    if (xSemaphoreTake(s_wifi_survey_context_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return false;
    if (s_wifi_survey_scan_context == scan && !callback_owned) {
        s_wifi_survey_scan_context = nullptr;
        caller_owns = true;
    }
    xSemaphoreGive(s_wifi_survey_context_mutex);
    if (caller_owns)
        delete scan;
    if (callback_owned)
        return wait_for_callback && wait_wifi_survey_callback(sequence);

    const std::uint64_t active_sequence = s_wifi_survey_active_callback_sequence.load(std::memory_order_acquire);
    return active_sequence == 0 || (wait_for_callback && wait_wifi_survey_callback(active_sequence));
}

struct survey_export_job {
    std::uint64_t token{0};
    char path[64]{};
    std::string payload{};
    SemaphoreHandle_t start_gate{nullptr};
};

void wipe_string(std::string &value) {
    volatile char *bytes = value.empty() ? nullptr : value.data();
    for (std::size_t i = 0; i < value.size(); ++i)
        bytes[i] = '\0';
    value.clear();
}

cyberdeck_wifi_survey_export::lifecycle &wifi_survey_export_lifecycle();

struct string_wiper {
    std::string &value;
    ~string_wiper() {
        wipe_string(value);
    }
};

class survey_export_queue_port final : public cyberdeck_wifi_survey_export::port {
  public:
    std::string path;
    std::string payload;
    survey_export_job *gated_job{nullptr};

    /* Admissao e commit passam pelo dominio unico do lifecycle: o fence, a
     * capacidade e o enqueue/start_gate nunca intercalam com o quiesce. */
    cyberdeck_wifi_survey_export::admission_result admit(std::uint32_t token, bool masked) override {
        (void)masked;
        switch (wifi_survey_export_lifecycle().admit(token)) {
        case cyberdeck_wifi_survey_export::admission::accepted:
            s_wifi_survey_export_busy.store(true, std::memory_order_release);
            return cyberdeck_wifi_survey_export::admission_result::accepted;
        case cyberdeck_wifi_survey_export::admission::denied:
            /* Fence ativo: negado sem enfileirar, sem marcar busy e sem job. */
            return cyberdeck_wifi_survey_export::admission_result::unavailable;
        case cyberdeck_wifi_survey_export::admission::full:
            return cyberdeck_wifi_survey_export::admission_result::full;
        case cyberdeck_wifi_survey_export::admission::unavailable:
        default:
            return cyberdeck_wifi_survey_export::admission_result::unavailable;
        }
    }

    bool commit(std::uint32_t token) override {
        return wifi_survey_export_lifecycle().commit(token);
    }

    /* Enqueue/start_gate: side effects do lifecycle, chamados sob o mutex dele. */
    bool enqueue(std::uint32_t token) {
        if (s_wifi_survey_export_queue == nullptr || s_wifi_survey_export_results == nullptr ||
            s_wifi_survey_export_task == nullptr)
            return false;
        if (uxQueueMessagesWaiting(s_wifi_survey_export_queue) != 0)
            return false;
        auto *job = new (std::nothrow) survey_export_job{};
        if (job == nullptr)
            return false;
        job->token = token;
        std::snprintf(job->path, sizeof(job->path), "%s", path.c_str());
        job->payload = std::move(payload);
        job->start_gate = xSemaphoreCreateBinary();
        if (job->start_gate == nullptr) {
            wipe_string(job->payload);
            std::fill(std::begin(job->path), std::end(job->path), '\0');
            delete job;
            return false;
        }
        if (xQueueSend(s_wifi_survey_export_queue, &job, 0) != pdTRUE) {
            vSemaphoreDelete(job->start_gate);
            wipe_string(job->payload);
            std::fill(std::begin(job->path), std::end(job->path), '\0');
            delete job;
            return false;
        }
        gated_job = job;
        return true;
    }

    bool give_gate(std::uint32_t token, bool cancelled) {
        if (gated_job == nullptr || gated_job->token != token)
            return false;
        survey_export_job *job = gated_job;
        gated_job = nullptr;
        ESP_LOGI("cyberdeck_ui", "%s", cancelled ? "wifi survey export cancelled" : "wifi survey export accepted");
        (void)xSemaphoreGive(job->start_gate);
        return true;
    }

    void clear_staged() {
        wipe_string(path);
        wipe_string(payload);
        gated_job = nullptr;
    }
};

survey_export_queue_port s_wifi_survey_export_port;

bool survey_export_lifecycle_enqueue(void *, std::uint32_t token) {
    return s_wifi_survey_export_port.enqueue(token);
}

bool survey_export_lifecycle_commit_gate(void *, std::uint32_t token) {
    return s_wifi_survey_export_port.give_gate(token, false);
}

bool survey_export_lifecycle_cancel_gate(void *, std::uint32_t token) {
    return s_wifi_survey_export_port.give_gate(token, true);
}

void survey_export_lifecycle_wake(void *) {
    if (s_wifi_survey_export_queue == nullptr)
        return;
    survey_export_job *sentinel = nullptr;
    (void)xQueueSend(s_wifi_survey_export_queue, &sentinel, 0);
}

bool survey_export_lifecycle_wait_exit(void *, std::uint64_t remaining_ms) {
    if (s_wifi_survey_export_done == nullptr)
        return false;
    const std::uint64_t ticks64 = (remaining_ms * configTICK_RATE_HZ + 999) / 1000;
    const TickType_t ticks = ticks64 > static_cast<std::uint64_t>(portMAX_DELAY - 1)
                                 ? static_cast<TickType_t>(portMAX_DELAY - 1)
                                 : static_cast<TickType_t>(ticks64);
    if (xSemaphoreTake(s_wifi_survey_export_done, ticks) != pdTRUE)
        return false;
    s_wifi_survey_export_busy.store(false, std::memory_order_release);
    s_wifi_survey_export_stopped.store(true, std::memory_order_release);
    return true;
}

std::uint64_t survey_export_lifecycle_now_ms(void *) {
    return static_cast<std::uint64_t>(esp_timer_get_time()) / 1000ULL;
}

cyberdeck_wifi_survey_export::lifecycle &wifi_survey_export_lifecycle() {
    static cyberdeck_wifi_survey_export::lifecycle instance(cyberdeck_wifi_survey_export::lifecycle_ops{
        .context = nullptr,
        .enqueue = survey_export_lifecycle_enqueue,
        .commit_gate = survey_export_lifecycle_commit_gate,
        .cancel_gate = survey_export_lifecycle_cancel_gate,
        .wake_worker = survey_export_lifecycle_wake,
        .wait_worker_exit = survey_export_lifecycle_wait_exit,
        .now_ms = survey_export_lifecycle_now_ms,
    });
    return instance;
}

cyberdeck_wifi_survey_export::controller &wifi_survey_export_controller() {
    static cyberdeck_wifi_survey_export::controller instance(s_wifi_survey_export_port);
    return instance;
}

void wifi_survey_export_worker(void *argument) {
    (void)argument;
    auto &lifecycle = wifi_survey_export_lifecycle();
    survey_export_job *job = nullptr;
    for (;;) {
        if (xQueueReceive(s_wifi_survey_export_queue, &job, pdMS_TO_TICKS(20)) != pdTRUE) {
            job = nullptr;
            if (lifecycle.stop_requested())
                break;
            continue;
        }
        if (job == nullptr) {
            /* Sentinela de wake do quiesce: sem job, sem I/O. */
            if (lifecycle.stop_requested())
                break;
            continue;
        }
        std::unique_ptr<survey_export_job> owned_job(job);
        if (owned_job->start_gate != nullptr) {
            (void)xSemaphoreTake(owned_job->start_gate, portMAX_DELAY);
            vSemaphoreDelete(owned_job->start_gate);
            owned_job->start_gate = nullptr;
        }
        const auto token = static_cast<std::uint32_t>(owned_job->token);
        if (lifecycle.take_cancelled(token)) {
            /* Job gated cancelado pelo fence/quiesce: nenhum persist, nenhum
             * lease SD e nenhum arquivo; o token ja esta terminal cancelled. */
            wipe_string(owned_job->payload);
            std::fill(std::begin(owned_job->path), std::end(owned_job->path), '\0');
            if (lifecycle.stop_requested())
                break;
            continue;
        }
        survey_export_result result{};
        result.token = token;
        ESP_LOGI("cyberdeck_ui", "wifi survey export worker: stage=started");
        errno = 0;
        result.ok =
            cyberdeck_wifi_audit::persist_document(owned_job->path, owned_job->token, owned_job->payload,
                                                   cyberdeck_wifi_audit_persistence::destination_policy::survey);
        const int persistence_errno = errno;
        if (result.ok) {
            std::snprintf(result.path, sizeof(result.path), "%s", owned_job->path);
            ESP_LOGI("cyberdeck_ui", "wifi survey export worker: stage=completed outcome=published");
        } else {
            ESP_LOGW("cyberdeck_ui", "wifi survey export worker: stage=persist_document outcome=failed errno=%d",
                     persistence_errno);
        }
        /* I/O ACK independente do pump: sucesso duravel vira terminal aqui. */
        lifecycle.persisted(token, result.ok);
        wipe_string(owned_job->payload);
        std::fill(std::begin(owned_job->path), std::end(owned_job->path), '\0');
        if (xQueueSend(s_wifi_survey_export_results, &result, 0) != pdTRUE) {
            /* Fila de UI cheia nunca converte sucesso duravel em failed. */
            if (result.ok) {
                ESP_LOGW("cyberdeck_ui",
                         "wifi survey export worker: stage=result_queue outcome=unavailable published=durable");
            } else {
                ESP_LOGE("cyberdeck_ui", "wifi survey export worker: stage=result_queue outcome=unavailable");
                s_wifi_survey_export_failed_token.store(owned_job->token, std::memory_order_release);
            }
            std::fill(std::begin(result.path), std::end(result.path), '\0');
        }
        if (lifecycle.stop_requested())
            break;
    }
    if (s_wifi_survey_export_done != nullptr)
        (void)xSemaphoreGive(s_wifi_survey_export_done);
    vTaskDelete(nullptr);
}

void process_wifi_survey(lv_timer_t *) {
    if (!ui_ingress_open())
        return;
    survey_export_result export_result{};
    if (s_wifi_survey_export_results != nullptr &&
        xQueueReceive(s_wifi_survey_export_results, &export_result, 0) == pdTRUE) {
        auto &controller = wifi_survey_export_controller();
        if (controller.started(export_result.token)) {
            // The worker has no controller/UI references; acknowledge its
            // committed generation only when the UI pump consumes completion.
            const auto outcome = controller.complete(export_result.token, export_result.ok);
            if (outcome == cyberdeck_wifi_survey_export::completion_result::published && export_result.ok) {
                append_line(std::string("wifi survey saved: ") + export_result.path + "\n");
            } else if (outcome == cyberdeck_wifi_survey_export::completion_result::failed) {
                append_line("wifi survey export failed\n");
            }
        }
        s_wifi_survey_export_busy.store(wifi_survey_export_lifecycle().busy(), std::memory_order_release);
        std::fill(std::begin(export_result.path), std::end(export_result.path), '\0');
        render_terminal();
    }

    const std::uint32_t failed_token = s_wifi_survey_export_failed_token.exchange(0, std::memory_order_acq_rel);
    if (failed_token != 0 && wifi_survey_export_controller().fail_admitted(failed_token) ==
                                 cyberdeck_wifi_survey_export::completion_result::failed) {
        append_line("wifi survey export failed\n");
        render_terminal();
    }
    if (failed_token != 0)
        s_wifi_survey_export_busy.store(wifi_survey_export_lifecycle().busy(), std::memory_order_release);

    if (s_wifi_survey_scan_queue != nullptr) {
        wifi_survey_scan_result *result = nullptr;
        if (xQueueReceive(s_wifi_survey_scan_queue, &result, 0) == pdTRUE && result != nullptr) {
            if (s_wifi_survey.complete_scan(result->request, result->items, result->count,
                                            static_cast<std::uint64_t>(esp_timer_get_time() / 1000))) {
                render_terminal();
            }
            delete result;
        }
    }

    const std::uint64_t now_ms = static_cast<std::uint64_t>(esp_timer_get_time() / 1000);
    if (s_wifi_survey.expire(now_ms)) {
        cancel_wifi_survey_scan();
        append_line(s_wifi_survey.render());
        render_terminal();
    }
    if (!s_wifi_survey.active())
        return;

    const auto request = s_wifi_survey.due_scan(now_ms);
    if (request.session_token == 0)
        return;
    std::uint64_t callback_sequence = ++s_wifi_survey_next_callback_sequence;
    if (callback_sequence == 0)
        callback_sequence = ++s_wifi_survey_next_callback_sequence;
    auto *context = new (std::nothrow) wifi_survey_scan_context{request, callback_sequence};
    if (context == nullptr || s_wifi_survey_context_mutex == nullptr || s_wifi_survey_scan_queue == nullptr ||
        s_wifi_survey_callback_done == nullptr) {
        delete context;
        s_wifi_survey.fail_scan(request);
        append_line("wifi survey scan unavailable\n");
        return;
    }
    (void)xSemaphoreTake(s_wifi_survey_context_mutex, portMAX_DELAY);
    s_wifi_survey_scan_context = context;
    xSemaphoreGive(s_wifi_survey_context_mutex);
    const esp_err_t error = cyberdeck_apps::service_ports::wifi_scan_passive(on_wifi_survey_scan_done, context);
    if (error != ESP_OK) {
        (void)xSemaphoreTake(s_wifi_survey_context_mutex, portMAX_DELAY);
        if (s_wifi_survey_scan_context == context)
            s_wifi_survey_scan_context = nullptr;
        xSemaphoreGive(s_wifi_survey_context_mutex);
        delete context;
        s_wifi_survey.fail_scan(request);
        append_line("wifi survey scan could not start\n");
    }
}

std::string wifi_audit_save_path() {
    constexpr char kTimeFormat[] = "%H%M%S";
    const time_t now = time(nullptr);
    if (now < static_cast<time_t>(1577836800))
        return {};

    struct tm utc = {};
    if (gmtime_r(&now, &utc) == nullptr)
        return {};
    const cyberdeck_clock_time_t utc_time = {static_cast<int16_t>(utc.tm_year + 1900),
                                             static_cast<uint8_t>(utc.tm_mon + 1), static_cast<uint8_t>(utc.tm_mday),
                                             static_cast<uint8_t>(utc.tm_hour), static_cast<uint8_t>(utc.tm_min)};
    cyberdeck_clock_time_t local = {};
    if (!cyberdeck_clock_from_utc(&utc_time, CYBERDECK_CLOCK_GMT_MINUS_3_OFFSET_MIN, &local)) {
        return {};
    }

    struct tm local_tm = {};
    local_tm.tm_year = local.year - 1900;
    local_tm.tm_mon = local.month - 1;
    local_tm.tm_mday = local.day;
    local_tm.tm_hour = local.hour;
    local_tm.tm_min = local.minute;
    local_tm.tm_sec = utc.tm_sec;
    local_tm.tm_isdst = 0;
    char hhmmss[sizeof("HHMMSS")] = {};
    if (strftime(hhmmss, sizeof(hhmmss), kTimeFormat, &local_tm) != sizeof(hhmmss) - 1) {
        return {};
    }

    char filename[64] = {};
    const int written =
        snprintf(filename, sizeof(filename), "wifi-audit-%04d%02u%02u-%s.txt", static_cast<int>(local.year),
                 static_cast<unsigned>(local.month), static_cast<unsigned>(local.day), hhmmss);
    if (written <= 0 || static_cast<std::size_t>(written) >= sizeof(filename)) {
        return {};
    }
    return std::string("/sdcard/wifi-audit/") + filename;
}

std::string wifi_survey_save_path() {
    const time_t now = time(nullptr);
    if (now < static_cast<time_t>(1577836800))
        return {};
    struct tm utc{};
    if (gmtime_r(&now, &utc) == nullptr)
        return {};
    const cyberdeck_clock_time_t utc_time = {static_cast<int16_t>(utc.tm_year + 1900),
                                             static_cast<uint8_t>(utc.tm_mon + 1), static_cast<uint8_t>(utc.tm_mday),
                                             static_cast<uint8_t>(utc.tm_hour), static_cast<uint8_t>(utc.tm_min)};
    cyberdeck_clock_time_t local{};
    if (!cyberdeck_clock_from_utc(&utc_time, CYBERDECK_CLOCK_GMT_MINUS_3_OFFSET_MIN, &local))
        return {};
    char path[64]{};
    const int written = std::snprintf(
        path, sizeof(path), "/sdcard/wifi-survey/wifi-survey-%04d%02u%02u-%02u%02u%02u.txt",
        static_cast<int>(local.year), static_cast<unsigned>(local.month), static_cast<unsigned>(local.day),
        static_cast<unsigned>(local.hour), static_cast<unsigned>(local.minute), static_cast<unsigned>(utc.tm_sec));
    return written > 0 && static_cast<std::size_t>(written) < sizeof(path) ? std::string(path) : std::string{};
}

void process_wifi_audit(lv_timer_t *) {
    if (!ui_ingress_open())
        return;
    const auto value = s_wifi_audit.snapshot_view();
    if (value.token != 0 &&
        (value.status == cyberdeck_wifi_audit::state::ready || value.status == cyberdeck_wifi_audit::state::error) &&
        (value.token != s_wifi_audit_reported_token || value.status != s_wifi_audit_reported_state)) {
        s_wifi_audit_reported_token = value.token;
        s_wifi_audit_reported_state = value.status;
        append_line(cyberdeck_wifi_audit::render_ui(value));
        render_terminal();
    }

    const auto result = s_wifi_audit.drain_save();
    if (result.ok) {
        std::string line = "wifi audit saved: ";
        line.append(result.path);
        line += '\n';
        append_line(line);
        render_terminal();
    } else if (result.path[0] != '\0') {
        append_line("wifi audit save failed\n");
        render_terminal();
    }
}

void on_wifi_state(const wifi_status_t *status, bool enabled, void *) {
    if (!status || s_wifi_state_queue == nullptr)
        return;
    wifi_state_update update = {*status, enabled};
    /* The Wi-Fi event task may call us directly.  Queue only a value snapshot;
     * all LVGL access and UI state transitions are deferred to the LVGL timer
     * context above. */
    (void)xQueueOverwrite(s_wifi_state_queue, &update);
}

void on_wifi_scan_done(const wifi_ap_record_t *aps, int count, void *ctx) {
    wifi_scan_context *scan = static_cast<wifi_scan_context *>(ctx);
    if (scan == nullptr)
        return;

    /* The manager transfers the callback context to this callback before it
     * can be cancelled.  Serialize that ownership handoff with the UI-side
     * cancellation path, then copy both the generation and AP records into an
     * independently owned queue item.  This callback must not inspect UI or
     * model state and must not touch LVGL. */
    if (s_wifi_scan_context_mutex == nullptr || xSemaphoreTake(s_wifi_scan_context_mutex, portMAX_DELAY) != pdTRUE) {
        delete scan;
        return;
    }
    const std::uint64_t generation = scan->generation;
    xSemaphoreGive(s_wifi_scan_context_mutex);

    wifi_scan_result *result = new (std::nothrow) wifi_scan_result{};
    if (result != nullptr) {
        result->generation = generation;
        result->count = (aps == nullptr || count <= 0) ? 0 : (count > WIFI_SCAN_MAX_APS ? WIFI_SCAN_MAX_APS : count);
        if (result->count > 0) {
            memcpy(result->aps, aps, static_cast<size_t>(result->count) * sizeof(result->aps[0]));
        }
        if (s_wifi_scan_queue == nullptr || xQueueSend(s_wifi_scan_queue, &result, 0) != pdTRUE) {
            delete result;
        }
    }
    /* Remove the shared handle before releasing the callback-owned context.
     * A concurrent canceler can then distinguish an already completed callback
     * from an in-progress scan and will never delete this object twice. */
    if (s_wifi_scan_context_mutex != nullptr && xSemaphoreTake(s_wifi_scan_context_mutex, portMAX_DELAY) == pdTRUE) {
        if (s_wifi_scan_context == scan)
            s_wifi_scan_context = nullptr;
        xSemaphoreGive(s_wifi_scan_context_mutex);
    }
    delete scan;
}

cyberdeck_shell_console::line_view compose_console_line() {
    /* The prompt and the command line belong to the shell application.  The UI
     * only resolves which surface owns the input right now and hands that
     * state over; the application returns the marker, the fitted line and the
     * cursor already clamped to the visible window. */
    const ssh_client_state_t state = cyberdeck_apps::service_ports::ssh_state();
    cyberdeck_shell_console::surface_state surface;
    surface.ssh_connected = state == SSH_CLIENT_CONNECTED;
    surface.password_pending = (state == SSH_CLIENT_NEED_PASSWORD) ||
                               (s_wifi_ui_state == cyberdeck_shell_session::wifi_ui_state_t::SEARCH_PASSWORD);
    surface.input_owned_elsewhere = s_ble_model.owns_input() ||
                                    s_wifi_ui_state == cyberdeck_shell_session::wifi_ui_state_t::SEARCH_SELECT ||
                                    s_wifi_ui_state == cyberdeck_shell_session::wifi_ui_state_t::SAVED_SELECT ||
                                    s_wifi_ui_state == cyberdeck_shell_session::wifi_ui_state_t::SAVED_CONFIRM;
    surface.cwd = s_local_shell.cwd();
    return s_shell_app.compose_line(surface);
}

std::string get_rendered_output(const cyberdeck_shell_console::line_view &view, bool complete = false) {
    const size_t used = view.reserved();
    const size_t available =
        complete
            ? (TERMINAL_LIMIT > used ? TERMINAL_LIMIT - used : 0)
            : (std::min(viewport_bytes, TERMINAL_LIMIT) > used ? std::min(viewport_bytes, TERMINAL_LIMIT) - used : 0);
    const size_t viewport = complete ? TERMINAL_LIMIT : std::min(viewport_bytes, s_terminal_view.viewport_capacity());
    std::string output = complete ? s_scrollback.text() : s_scrollback.viewport(viewport);
    if (s_wifi_ui_state == cyberdeck_shell_session::wifi_ui_state_t::SEARCH_SELECT) {
        output += s_wifi_search_menu.render();
    } else if (s_wifi_ui_state == cyberdeck_shell_session::wifi_ui_state_t::SAVED_SELECT ||
               s_wifi_ui_state == cyberdeck_shell_session::wifi_ui_state_t::SAVED_CONFIRM) {
        output += s_wifi_saved_menu.render();
        if (s_wifi_ui_state == cyberdeck_shell_session::wifi_ui_state_t::SAVED_CONFIRM) {
            output += "Press ENTER again to forget, ESC to keep.\n";
        }
    }
    if (s_wifi_survey.active())
        output += s_wifi_survey.render();
    if (ble_list_is_visible())
        output += s_ble_model.devices().render();
    const cyberdeck_ble::screen ble_screen = s_ble_model.current_screen();
    if (ble_screen == cyberdeck_ble::screen::pairing || ble_screen == cyberdeck_ble::screen::auth ||
        ble_screen == cyberdeck_ble::screen::connecting || ble_screen == cyberdeck_ble::screen::connected) {
        output += s_ble_model.status_line();
        output += "\n";
        if (ble_screen == cyberdeck_ble::screen::auth &&
            s_ble_model.pending_auth_action() == cyberdeck_ble::auth_io_action::input) {
            output += "Passkey input: ";
            output.append(s_shell_app.ble_auth_input_size(), '*');
            output += "\n";
        }
    }
    if (!complete && output.size() > available)
        output = truncate_left_utf8(output, available);
    return output;
}

bool music_manager_action(cyberdeck_music_manager::action action, void *) {
    auto &app = cyberdeck_music::global_application();
    cyberdeck_music::snapshot state{};
    switch (action) {
    case cyberdeck_music_manager::action::toggle:
        return music_view_browser_action(false);
    case cyberdeck_music_manager::action::play_selected:
        return music_view_browser_action(true);
    case cyberdeck_music_manager::action::seek_back:
    case cyberdeck_music_manager::action::seek_forward: {
        if (!app.player_snapshot(state))
            return false;
        const bool forward = action == cyberdeck_music_manager::action::seek_forward;
        const std::uint32_t position = forward ? std::min(state.current.duration_ms, state.position_ms + 10000)
                                               : (state.position_ms > 10000 ? state.position_ms - 10000 : 0);
        return app.player_command("seek " + std::to_string(position / 1000)).status ==
               cyberdeck_apps::result_status::handled;
    }
    case cyberdeck_music_manager::action::volume_up:
    case cyberdeck_music_manager::action::volume_down: {
        if (!app.player_snapshot(state))
            return false;
        const int volume =
            std::clamp<int>(state.volume + (action == cyberdeck_music_manager::action::volume_up ? 1 : -1), 0, 50);
        return app.player_command("volume " + std::to_string(volume)).status == cyberdeck_apps::result_status::handled;
    }
    case cyberdeck_music_manager::action::next:
        return app.player_command("next").status == cyberdeck_apps::result_status::handled;
    case cyberdeck_music_manager::action::previous:
        return app.player_command("prev").status == cyberdeck_apps::result_status::handled;
    case cyberdeck_music_manager::action::select_next:
        return s_music_view.move_browser_selection(1);
    case cyberdeck_music_manager::action::select_previous:
        return s_music_view.move_browser_selection(-1);
    }
    return false;
}

bool music_view_browser_action(bool play_selected) {
    auto &app = cyberdeck_music::global_application();
    if (!refresh_music_browser_snapshot(app) || app.browser_scan_active() ||
        s_music_view.browser_directory() != s_music_browser_snapshot.directory.data())
        return false;
    const std::size_t row = s_music_view.browser_selection();
    const bool parent_visible = std::string_view(s_music_browser_snapshot.directory.data()) != "/musica";
    if (parent_visible && row == 0) {
        const std::string_view directory(s_music_browser_snapshot.directory.data());
        const std::size_t slash = directory.rfind('/');
        const std::string parent =
            slash <= std::string_view("/musica").size() ? "/musica" : std::string(directory.substr(0, slash));
        return app.browser_scan(parent);
    }
    const std::size_t index = row - (parent_visible ? 1U : 0U);
    if (index >= s_music_browser_snapshot.count)
        return false;
    const auto &entry = s_music_browser_snapshot.entries[index];
    if (entry.type == cyberdeck_music::browser_entry_type::directory) {
        std::string child(s_music_browser_snapshot.directory.data());
        child.push_back('/');
        child += entry.name.data();
        return app.browser_scan(child);
    }
    return play_selected ? app.browser_play_selected(index) : app.browser_toggle_selected(index);
}

bool music_manager_close(void *) {
    return cyberdeck_apps::global_runtime().switch_foreground("cyberdeck.shell");
}

std::string music_command_execute(std::string_view command, void *) {
    return cyberdeck_music::global_application().player_command(command).output;
}
void music_command_close_player(void *) {
    if (s_music_manager.close()) {
        s_music_ui_active = false;
        s_music_view.destroy();
        return;
    }
    /* The app stop failed, so the runtime kept this foreground and the view
     * alive; surface the retry hint instead of leaving an empty player. */
    s_music_command_input.set_feedback("music: close failed; press ESC to retry\n");
}
cyberdeck_music_command_input::key music_input_key(uint32_t key) {
    using music_key = cyberdeck_music_command_input::key;
    switch (key) {
    case LV_KEY_ESC:
        return music_key::escape;
    case LV_KEY_ENTER:
        return music_key::enter;
    case LV_KEY_BACKSPACE:
        return music_key::backspace;
    case LV_KEY_DEL:
        return music_key::del;
    case LV_KEY_LEFT:
        return music_key::left;
    case LV_KEY_RIGHT:
        return music_key::right;
    case LV_KEY_HOME:
        return music_key::home;
    case LV_KEY_END:
        return music_key::end;
    default:
        return music_key::other;
    }
}
bool music_command_key(uint32_t raw_key) {
    using cyberdeck_music_command_input::key_result;
    const auto result = s_music_command_input.handle(music_input_key(raw_key), music_command_execute, nullptr,
                                                     music_command_close_player, nullptr);
    s_music_view.set_command_open(s_music_command_input.is_open());
    s_music_view.set_command_text(s_music_command_input.text());
    s_music_view.set_command_cursor(s_music_command_input.cursor());
    if (result == key_result::executed)
        s_music_view.render(s_music_command_input.feedback());
    return result != key_result::ignored;
}

void music_view_action(std::string_view name, void *) {
    if (name == "command_open") {
        s_music_command_input.open();
        s_music_view.set_command_open(true);
        s_music_view.set_command_text(s_music_command_input.text());
        s_music_view.set_command_cursor(s_music_command_input.cursor());
        return;
    }
    if (name == "select") {
        const std::string command = "select " + std::to_string(s_music_view.selected_track() + 1);
        (void)cyberdeck_music::global_application().player_command(command);
        return;
    }
    if (name == "browser_select") {
        auto &app = cyberdeck_music::global_application();
        const std::size_t row = s_music_view.browser_selection();
        if (refresh_music_browser_snapshot(app) &&
            s_music_view.browser_directory() == s_music_browser_snapshot.directory.data()) {
            const bool has_parent = std::string_view(s_music_browser_snapshot.directory.data()) != "/musica";
            if (!has_parent || row != 0)
                (void)app.browser_select(row - (has_parent ? 1U : 0U));
        }
        return;
    }
    if (name == "seek_ratio") {
        cyberdeck_music::snapshot playback{};
        if (cyberdeck_music::global_application().player_snapshot(playback) && playback.current.duration_ms > 0) {
            const std::uint32_t position_ms = static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(playback.current.duration_ms) * s_music_view.progress_value()) / 1000U);
            (void)cyberdeck_music::global_application().player_command("seek " + std::to_string(position_ms / 1000U));
        }
        return;
    }
    if (name == "toggle")
        (void)s_music_manager.handle(cyberdeck_music_manager::key::enter);
    else if (name == "seek_back" || name == "seek_forward")
        (void)music_manager_action(name == "seek_back" ? cyberdeck_music_manager::action::seek_back
                                                       : cyberdeck_music_manager::action::seek_forward,
                                   nullptr);
    else if (name == "volume_up" || name == "volume_down") {
        (void)s_music_manager.handle(name == "volume_up" ? cyberdeck_music_manager::key::volume_up
                                                         : cyberdeck_music_manager::key::volume_down);
    } else if (name == "play_selected")
        (void)s_music_manager.handle(cyberdeck_music_manager::key::play_selected);
    else if (name == "next")
        (void)s_music_manager.handle(cyberdeck_music_manager::key::right);
    else if (name == "prev")
        (void)s_music_manager.handle(cyberdeck_music_manager::key::left);
    else if (name == "select_next")
        (void)s_music_view.move_selection(1);
    else if (name == "select_previous")
        (void)s_music_view.move_selection(-1);
}

void render_terminal() {
    if (!s_terminal)
        return;
    auto &editor_app = cyberdeck_editor::global_application();
    if (!editor_app.document().path().empty() && !s_music_ui_active) {
        if (editor_app.close_requested()) {
            s_editor_search_mode = false;
            s_editor_search.clear();
        }
        lv_obj_set_hidden(s_terminal_view.scrollback(), true);
        lv_obj_set_hidden(s_terminal, true);
        if (s_keyboard != nullptr) {
            lv_keyboard_set_textarea(s_keyboard, s_terminal);
            hidden(s_keyboard, tab5_keyboard_is_connected());
            if (!tab5_keyboard_is_connected()) {
                lv_obj_set_size(s_keyboard, LV_PCT(100), 300);
                lv_obj_align(s_keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
            }
            s_editor_view.set_bottom_inset(tab5_keyboard_is_connected() ? 0 : lv_obj_get_height(s_keyboard));
        }
        s_editor_view.set_visible(true);
        std::string status =
            s_editor_search_mode ? "Buscar: " + s_editor_search : "Ctrl+F Buscar  Ctrl+S Salvar  Ctrl+Q Fechar";
        if (editor_app.close_requested())
            status = "Salvar / Descartar / Cancelar (Enter / D / Esc)";
        switch (editor_app.document().info().codec) {
        case cyberdeck_editor::encoding::utf16_le:
            status += " | UTF-16LE";
            break;
        case cyberdeck_editor::encoding::utf16_be:
            status += " | UTF-16BE";
            break;
        case cyberdeck_editor::encoding::windows_1252:
            status += " | Windows-1252";
            break;
        case cyberdeck_editor::encoding::utf8:
        default:
            status += " | UTF-8";
            break;
        }
        if (!editor_app.save_diagnostic().empty())
            status = std::string(editor_app.save_diagnostic()) + " | " + status;
        s_editor_view.render(editor_app.document().text(), editor_app.document().cursor(),
                             editor_app.document().dirty(), status);
        s_terminal_output_dirty = false;
        return;
    }
    s_editor_search_mode = false;
    s_editor_search.clear();
    s_editor_view.set_visible(false);
    lv_obj_set_hidden(s_terminal_view.scrollback(), false);
    const cyberdeck_shell_console::line_view view = compose_console_line();
    /* The view owns the bounded visual window and its touch offset.  Feed it
     * the complete bounded scrollback so a swipe can expose older lines; the
     * textual dump still reads directly from the model below. */
    std::string output = get_rendered_output(view, true);
    const std::string editor = view.text();
    std::string visual = output + editor;
    std::size_t cursor_byte = 0;
    std::size_t cursor_chars = 0;
    while (cursor_byte < editor.size() && cursor_chars < view.cursor_chars()) {
        ++cursor_byte;
        while (cursor_byte < editor.size() && (static_cast<unsigned char>(editor[cursor_byte]) & 0xC0U) == 0x80U)
            ++cursor_byte;
        ++cursor_chars;
    }
    const std::size_t visual_cursor_byte = output.size() + cursor_byte;

    RenderGuard guard;
    /* The line slots are the only visible surface.  The textarea remains an
     * input target for LVGL's keyboard and never receives visual scrollback. */
    s_terminal_view.render(visual, visual_cursor_byte);
    lv_textarea_set_text(s_terminal, editor.c_str());

    /* The textarea is also the editing surface while SSH is connected.  Do
     * not reset its cursor to the beginning: the model remains authoritative
     * in every session, and the application already clamped it to the fitted
     * UTF-8 window. */
    uint32_t char_pos = static_cast<uint32_t>(view.cursor_chars());
    lv_textarea_set_cursor_pos(s_terminal, char_pos);
    s_terminal_output_dirty = false;
}

void editor_view_action(std::string_view action, void *) {
    if (action == "scroll")
        render_terminal();
}

void append_output(const char *data, size_t len, bool repaint) {
    if (!data || !len)
        return;
    s_scrollback.append(data, len);
    s_terminal_output_dirty = true;
    if (repaint)
        render_terminal();
}

void process_terminal_output(lv_timer_t *) {
    if (!ui_ingress_open())
        return;
    if (s_terminal_output_dirty)
        render_terminal();
}

void reset_ssh_output_filter() {
    s_ssh_output_filter.flush(nullptr, 0);
}

uint32_t mark_ssh_event_discarded(std::atomic<uint32_t> &counter) {
    uint32_t dropped = counter.load(std::memory_order_relaxed);
    while (dropped != std::numeric_limits<uint32_t>::max() &&
           !counter.compare_exchange_weak(dropped, dropped + 1, std::memory_order_relaxed)) {
    }

    uint32_t epoch = s_ssh_discard_epoch.load(std::memory_order_relaxed);
    while (epoch != std::numeric_limits<uint32_t>::max() &&
           !s_ssh_discard_epoch.compare_exchange_weak(epoch, epoch + 1, std::memory_order_relaxed)) {
    }
    return epoch;
}

uint32_t current_ssh_discard_epoch() {
    return s_ssh_discard_epoch.load(std::memory_order_relaxed);
}

void discard_ssh_line_composer() {
    s_ssh_line_composer.flush(nullptr, 0);
}

void append_line(const std::string &line) {
    append_output(line.data(), line.size());
}

void show_ssh(bool ssh) {
    (void)ssh;
    if (s_terminal)
        lv_obj_add_state(s_terminal, LV_STATE_FOCUSED);
    render_terminal();
}

void process_ssh_data(const char *data, size_t length) {
    if (!data || !length)
        return;
    std::string filtered(length + 1, '\0');
    const size_t written = s_ssh_output_filter.feed(data, length, &filtered[0], filtered.size());
    if (!written)
        return;
    std::string displayed(written + cyberdeck_edit_line::limit + 1, '\0');
    const size_t displayed_size = s_ssh_line_composer.feed(filtered.data(), written, &displayed[0], displayed.size());
    append_output(displayed.data(), displayed_size, false);
}

void process_ssh_state(ssh_client_state_t state, const char *message) {
    static const char *names[] = {"OFFLINE", "CONNECTING", "PASSWORD", "AUTH",
                                  "ONLINE",  "CLOSING",    "ERROR",    "HOST KEY"};
    size_t i = static_cast<size_t>(state);
    char status[180];
    snprintf(status, sizeof(status), "[%s] %s", i < sizeof(names) / sizeof(names[0]) ? names[i] : "UNKNOWN",
             message ? message : "");
    /* SSH state is part of the terminal/event log, not the compact header. */
    append_line(status);
    append_line("\n");
    cyberdeck_apps::logger *logger = cyberdeck_apps::global_runtime().app_logger();
    if (logger != nullptr)
        logger->write(state == SSH_CLIENT_ERROR ? 'E' : 'I', "ssh", status);
    if (state == SSH_CLIENT_DISCONNECTED || state == SSH_CLIENT_DISCONNECTING || state == SSH_CLIENT_ERROR) {
        char pending[1];
        const size_t written = s_ssh_output_filter.flush(pending, sizeof(pending));
        if (written) {
            std::string filtered(cyberdeck_edit_line::limit + 2, '\0');
            const size_t displayed = s_ssh_line_composer.feed(pending, written, &filtered[0], filtered.size());
            append_output(filtered.data(), displayed);
        }
        std::string retained(cyberdeck_edit_line::limit + 1, '\0');
        const size_t displayed = s_ssh_line_composer.flush(&retained[0], retained.size());
        append_output(retained.data(), displayed);
    }
    if (state == SSH_CLIENT_NEED_PASSWORD || state == SSH_CLIENT_CONNECTED) {
        s_shell_app.clear_editor();
    }
    render_terminal();
}

void on_ssh_data(ssh_client_generation_t generation, const char *data, size_t length) {
    if (s_ssh_event_queue == nullptr || data == nullptr || length == 0)
        return;
    if (length > k_ssh_event_data_limit) {
        /* Do not partially enqueue an invalid transport chunk: advance the
         * epoch so the ANSI consumer resynchronizes at the next event. */
        mark_ssh_event_discarded(s_ssh_data_queue_drop_count);
        return;
    }
    if (uxQueueMessagesWaiting(s_ssh_event_queue) >= k_ssh_event_queue_capacity - 1) {
        mark_ssh_event_discarded(s_ssh_data_queue_drop_count);
        return;
    }
    ssh_ui_event &event = s_ssh_data_event;
    event = {};
    event.generation = generation;
    event.discard_epoch = current_ssh_discard_epoch();
    event.kind = ssh_ui_event_kind::data;
    event.length = static_cast<uint16_t>(length);
    std::memcpy(event.data, data, event.length);
    if (xQueueSend(s_ssh_event_queue, &event, 0) != pdTRUE) {
        mark_ssh_event_discarded(s_ssh_data_queue_drop_count);
    }
}

void on_ssh_state(ssh_client_generation_t generation, ssh_client_state_t state, const char *message) {
    if (s_ssh_event_queue == nullptr)
        return;
    ssh_ui_event &event = s_ssh_state_event;
    event = {};
    event.generation = generation;
    event.discard_epoch = current_ssh_discard_epoch();
    event.kind = ssh_ui_event_kind::state;
    event.state = state;
    if (message != nullptr) {
        std::snprintf(event.message, sizeof(event.message), "%s", message);
    }
    if (xQueueSend(s_ssh_event_queue, &event, 0) == pdTRUE)
        return;

    /* State transitions have priority over old data, but never silently replace
     * another state: a full state-only queue is an observable, bounded loss. */
    ssh_ui_event &discarded = s_ssh_discarded_event;
    if (xQueueReceive(s_ssh_event_queue, &discarded, 0) == pdTRUE && discarded.kind == ssh_ui_event_kind::data) {
        mark_ssh_event_discarded(s_ssh_data_queue_drop_count);
        event.discard_epoch = current_ssh_discard_epoch();
        if (xQueueSend(s_ssh_event_queue, &event, 0) != pdTRUE) {
            mark_ssh_event_discarded(s_ssh_state_queue_drop_count);
        }
        return;
    }
    mark_ssh_event_discarded(s_ssh_state_queue_drop_count);
}

void process_ssh_events(lv_timer_t *) {
    if (!ui_ingress_open())
        return;
    if (s_ssh_event_queue == nullptr)
        return;
    /* Reclaim into the shared slot instead of a local copy: the queue element
     * must not be materialized on the LVGL task stack. */
    while (xQueueReceive(s_ssh_event_queue, &s_ssh_event_slot, 0) == pdTRUE) {
        if (s_ssh_event_slot.generation != s_ssh_expected_generation)
            continue;
        if (s_ssh_event_slot.discard_epoch > s_ssh_applied_discard_epoch) {
            /* A queue gap can leave an ANSI sequence half-consumed.  Drop only
             * that uncertain parser tail; never synthesize or replay bytes. */
            reset_ssh_output_filter();
            s_ssh_output_filter.resync_after_gap();
            s_ssh_applied_discard_epoch = s_ssh_event_slot.discard_epoch;
        }
        if (s_ssh_event_slot.kind == ssh_ui_event_kind::data) {
            process_ssh_data(s_ssh_event_slot.data, s_ssh_event_slot.length);
        } else {
            process_ssh_state(s_ssh_event_slot.state, s_ssh_event_slot.message);
        }
    }
}

void focused(lv_event_t *event) {
    /* A0: init falho fecha o ingresso antes de qualquer acesso a UI parcial;
     * no boot normal (ready) o modal/touch fisico seguem intactos. */
    if (!ui_ingress_open())
        return;
    (void)event;
    if (s_keyboard && !tab5_keyboard_is_connected()) {
        lv_keyboard_set_textarea(s_keyboard, s_terminal);
        hidden(s_keyboard, false);
        lv_obj_set_size(s_keyboard, LV_PCT(100), 300);
        lv_obj_align(s_keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
        s_editor_view.set_bottom_inset(lv_obj_get_height(s_keyboard));
    } else {
        s_editor_view.set_bottom_inset(0);
    }
}

void virtual_keyboard_changed(lv_event_t *event) {
    /* A0: init falho fecha o ingresso antes de qualquer acesso a UI parcial;
     * no boot normal (ready) o modal/touch fisico seguem intactos. */
    if (!ui_ingress_open())
        return;
    if (!event || lv_event_get_target(event) != s_keyboard || !s_keyboard)
        return;
    const uint32_t button = lv_keyboard_get_selected_button(s_keyboard);
    const char *text = lv_keyboard_get_button_text(s_keyboard, button);
    if (!text)
        return;

    // LVGL handles these two buttons directly on the textarea, so no
    // LV_EVENT_KEY reaches terminal_key.  Mirror the movement in the model
    // and render once more to keep the widget and s_cursor in lockstep.
    if (strcmp(text, LV_SYMBOL_LEFT) == 0)
        editor_input_active() ? editor_local_key(LV_KEY_LEFT) : local_key(LV_KEY_LEFT);
    else if (strcmp(text, LV_SYMBOL_RIGHT) == 0)
        editor_input_active() ? editor_local_key(LV_KEY_RIGHT) : local_key(LV_KEY_RIGHT);
}

void terminal_insert(lv_event_t *event) {
    /* A0: init falho fecha o ingresso antes de qualquer acesso a UI parcial;
     * no boot normal (ready) o modal/touch fisico seguem intactos. */
    if (!ui_ingress_open())
        return;
    if (!portal_input_allowed(cyberdeck_portal::input_fence::source::remote))
        return;
    if (s_ota_visible)
        return;
    if (cyberdeck_poweroff_pending())
        return;
    if (!event || s_rendering || !s_terminal)
        return;
    if (image_view_active())
        return;
    const char *inserted = static_cast<const char *>(lv_event_get_param(event));
    if (!inserted || !*inserted)
        return;

    if (s_music_ui_active && s_music_view.command_open()) {
        if (inserted[0] == '\x7f' && inserted[1] == '\0') {
            (void)music_command_key(LV_KEY_BACKSPACE);
        } else {
            s_music_command_input.insert_text(inserted);
        }
        s_music_view.set_command_text(s_music_command_input.text());
        s_music_view.set_command_cursor(s_music_command_input.cursor());
        render_terminal();
        return;
    }

    if (editor_input_active()) {
        if (inserted[1] == '\0' && static_cast<unsigned char>(inserted[0]) == 0x7F)
            (void)cyberdeck_editor::global_application().handle_key(cyberdeck_editor::key::backspace);
        else
            (void)cyberdeck_editor::global_application().handle_key(cyberdeck_editor::key::character, inserted);
        render_terminal();
        return;
    }

    if (s_music_ui_active) {
        if (inserted[1] == '\0' && (inserted[0] == 'p' || inserted[0] == 'P')) {
            (void)s_music_manager.handle(cyberdeck_music_manager::key::play_selected);
            return;
        }
        if (inserted[1] == '\0' && (inserted[0] == '+' || inserted[0] == '-'))
            (void)s_music_manager.handle(inserted[0] == '+' ? cyberdeck_music_manager::key::volume_up
                                                            : cyberdeck_music_manager::key::volume_down);
        return;
    }

    if (music_view_opening()) {
        (void)s_music_manager.handle(cyberdeck_music_manager::key::other);
        return;
    }

    /* Editing keys, passkey digits and multi-newline pastes are all session
     * decisions.  LVGL edits the textarea as part of this event, so the
     * session re-renders and the widget is restored afterwards. */
    bool virtual_enter_handled = false;
    (void)s_shell_app.insert_virtual_text(inserted, &virtual_enter_handled);
    s_virtual_enter_handled = virtual_enter_handled;
    render_terminal();
}

void terminal_changed(lv_event_t *) {
    /* A0: init falho fecha o ingresso antes de qualquer acesso a UI parcial;
     * no boot normal (ready) o modal/touch fisico seguem intactos. */
    if (!ui_ingress_open())
        return;
    if (!portal_input_allowed(cyberdeck_portal::input_fence::source::remote))
        return;
    if (s_ota_visible)
        return;
    if (cyberdeck_poweroff_pending())
        return;
    if (s_rendering || !s_terminal)
        return;
    const char *text = lv_textarea_get_text(s_terminal);
    if (!text)
        return;
    // VALUE_CHANGED is retained only for the virtual keyboard's Enter.  Do
    // not reimport the textarea contents: it is a rendering surface, while
    // the session line/cursor are the single source of truth for editing.
    const size_t length = strlen(text);
    if (length > 0 && text[length - 1] == '\n') {
        if (s_music_ui_active || music_view_opening()) {
            s_virtual_enter_handled = false;
            local_key(LV_KEY_ENTER);
            render_terminal();
            return;
        }
        if (editor_input_active()) {
            (void)cyberdeck_editor::global_application().handle_key(cyberdeck_editor::key::enter);
            render_terminal();
            return;
        }
        if (s_virtual_enter_handled)
            s_virtual_enter_handled = false;
        else
            local_key(LV_KEY_ENTER);
    }
    render_terminal();
}

void terminal_key(lv_event_t *event) {
    /* A0: init falho fecha o ingresso antes de qualquer acesso a UI parcial;
     * no boot normal (ready) o modal/touch fisico seguem intactos. */
    if (!ui_ingress_open())
        return;
    if (!portal_input_allowed(cyberdeck_portal::input_fence::source::remote))
        return;
    if (s_ota_visible) {
        if (event != nullptr) {
            const uint32_t key = lv_event_get_key(event);
            if (key == LV_KEY_ENTER || key == LV_KEY_ESC)
                (void)cyberdeck_ota::decide(key == LV_KEY_ENTER);
            lv_event_stop_processing(event);
            lv_event_stop_bubbling(event);
        }
        return;
    }
    if (cyberdeck_poweroff_pending())
        return;
    if (!event || s_rendering)
        return;
    uint32_t key = lv_event_get_key(event);
    if (editor_input_active()) {
        editor_local_key(key);
        lv_event_stop_processing(event);
        lv_event_stop_bubbling(event);
        return;
    }
    if (image_view_active()) {
        if (key == LV_KEY_ESC || key == LV_KEY_LEFT || key == LV_KEY_RIGHT)
            local_key(key);
        lv_event_stop_processing(event);
        lv_event_stop_bubbling(event);
        return;
    }
    if (key == LV_KEY_BACKSPACE || key == LV_KEY_DEL || key == LV_KEY_LEFT || key == LV_KEY_RIGHT || key == LV_KEY_UP ||
        key == LV_KEY_DOWN || key == LV_KEY_HOME || key == LV_KEY_END || key == LV_KEY_NEXT || key == LV_KEY_ESC) {
        local_key(key);
        // Do not let the textarea apply the navigation/editing key a second
        // time after the model-backed handler above.  In particular this
        // keeps virtual left/right arrows synchronized with the session cursor.
        lv_event_stop_processing(event);
        lv_event_stop_bubbling(event);
    }
}
} // namespace

void cyberdeck_ui_bind_sd_io(cyberdeck_sd_io::coordinator &coordinator) {
    s_local_shell.bind_sd_io(coordinator);
    cyberdeck_cat_worker_bind_sd_io(coordinator);
    cyberdeck_completion_worker::bind_sd_io(coordinator);
}

namespace {
/* Shell session host: borrows UI-owned output, models, menus and async
 * handles.  Defined after every UI service so the overrides stay one-liners. */
void shell_session_host::append_output_line(const std::string &line) {
    append_line(line);
}
void shell_session_host::write_output(const char *data, std::size_t length) {
    append_output(data, length);
}
void shell_session_host::append_output_text(const std::string &text) {
    s_scrollback.append(text.data(), text.size());
}
void shell_session_host::clear_output() {
    s_scrollback.clear();
}
void shell_session_host::render() {
    render_terminal();
}
cyberdeck_ble::state_machine &shell_session_host::ble_model() {
    return s_ble_model;
}
cyberdeck_ble::device_list &shell_session_host::ble_scan_devices() {
    return s_ble_scan_devices;
}
std::size_t shell_session_host::copy_ble_bonds(ble_bond_snapshot_t *out, std::size_t capacity) {
    return ble_bonds_copy(out, capacity);
}
void shell_session_host::clear_ble_notice() {
    s_ble_last_notice.clear();
}
void shell_session_host::mark_ble_transient_uncommitted() {
    s_ble_transient_committed = false;
}
void shell_session_host::submit_ble_actions() {
    ble_submit_actions();
}
void shell_session_host::sync_ble_transient() {
    sync_ble_transient_block();
}
cyberdeck_shell_session::wifi_ui_state_t &shell_session_host::wifi_state() {
    return s_wifi_ui_state;
}
cyberdeck_wifi::state_machine &shell_session_host::wifi_model() {
    return s_wifi_model;
}
cyberdeck_wifi_search_menu &shell_session_host::wifi_search_menu() {
    return s_wifi_search_menu;
}
cyberdeck_wifi_saved_menu &shell_session_host::wifi_saved_menu() {
    return s_wifi_saved_menu;
}
std::uint64_t &shell_session_host::wifi_scan_generation() {
    return s_wifi_scan_generation;
}
esp_err_t shell_session_host::wifi_connect(const char *ssid, const char *password) {
    return cyberdeck_apps::service_ports::wifi_connect(ssid, password);
}
esp_err_t shell_session_host::wifi_cancel_connection() {
    return cyberdeck_apps::service_ports::wifi_cancel_connection();
}
void shell_session_host::wifi_forget(const char *ssid) {
    cyberdeck_apps::service_ports::wifi_forget(ssid);
}
bool shell_session_host::wifi_enabled() const {
    return cyberdeck_apps::service_ports::wifi_enabled();
}
std::uint64_t shell_session_host::wifi_current_token() const {
    return cyberdeck_apps::service_ports::wifi_current_token();
}
bool shell_session_host::wifi_status(wifi_status_t *out) {
    return cyberdeck_apps::service_ports::wifi_status(out);
}
bool shell_session_host::wifi_storage_ready() {
    return wifi_storage_mount() == ESP_OK;
}
bool shell_session_host::wifi_storage_load_all(wifi_saved_list_t *list) {
    return ::wifi_storage_load_all(list) == ESP_OK;
}
bool shell_session_host::wifi_storage_find(const char *ssid, char *out_password, std::size_t max_len) {
    return ::wifi_storage_find(ssid, out_password, max_len);
}
bool shell_session_host::wifi_begin_scan(std::uint64_t generation) {
    wifi_scan_context *scan = new (std::nothrow) wifi_scan_context{generation};
    if (s_wifi_scan_context_mutex != nullptr) {
        xSemaphoreTake(s_wifi_scan_context_mutex, portMAX_DELAY);
        s_wifi_scan_context = scan;
        xSemaphoreGive(s_wifi_scan_context_mutex);
    }
    const esp_err_t err =
        scan == nullptr ? ESP_ERR_NO_MEM : cyberdeck_apps::service_ports::wifi_scan(on_wifi_scan_done, scan);
    if (err != ESP_OK) {
        if (s_wifi_scan_context_mutex != nullptr) {
            xSemaphoreTake(s_wifi_scan_context_mutex, portMAX_DELAY);
            if (s_wifi_scan_context == scan)
                s_wifi_scan_context = nullptr;
            xSemaphoreGive(s_wifi_scan_context_mutex);
        }
        delete scan;
        return false;
    }
    return true;
}
void shell_session_host::wifi_cancel_scan() {
    /* Do not hold the UI ownership lock while the manager arbitrates
     * callback ownership.  The manager returns true only when the callback
     * owns ctx and will release it. */
    if (s_wifi_scan_context_mutex == nullptr)
        return;
    xSemaphoreTake(s_wifi_scan_context_mutex, portMAX_DELAY);
    wifi_scan_context *scan = s_wifi_scan_context;
    xSemaphoreGive(s_wifi_scan_context_mutex);
    const bool callback_owned =
        scan != nullptr && cyberdeck_apps::service_ports::wifi_cancel_scan(on_wifi_scan_done, scan);
    xSemaphoreTake(s_wifi_scan_context_mutex, portMAX_DELAY);
    const bool still_current = s_wifi_scan_context == scan;
    if (still_current)
        s_wifi_scan_context = nullptr;
    if (scan != nullptr && still_current && !callback_owned)
        delete scan;
    xSemaphoreGive(s_wifi_scan_context_mutex);
}
std::string shell_session_host::build_wifi_audit_save_path() {
    return wifi_audit_save_path();
}
void shell_session_host::wifi_audit_begin() {
    if (!s_wifi_audit.initialized())
        s_wifi_audit.initialize();
    (void)s_wifi_audit.begin({false, {}, {}, {}});
}
bool shell_session_host::wifi_audit_save(const std::string &path) {
    return s_wifi_audit.enqueue_save(s_wifi_audit.snapshot_view().token, path);
}
bool shell_session_host::wifi_survey_active() const {
    return s_wifi_survey.active();
}
bool shell_session_host::wifi_survey_start(std::uint32_t duration_seconds) {
    if (!wifi_enabled() || s_wifi_survey.active() ||
        s_wifi_ui_state != cyberdeck_shell_session::wifi_ui_state_t::IDLE || s_wifi_survey_scan_queue == nullptr ||
        s_wifi_survey_context_mutex == nullptr || s_wifi_survey_callback_done == nullptr)
        return false;
    (void)xSemaphoreTake(s_wifi_survey_context_mutex, portMAX_DELAY);
    bool scan_busy = s_wifi_survey_scan_context != nullptr;
    xSemaphoreGive(s_wifi_survey_context_mutex);
    if (s_wifi_scan_context_mutex != nullptr && xSemaphoreTake(s_wifi_scan_context_mutex, portMAX_DELAY) == pdTRUE) {
        scan_busy = scan_busy || s_wifi_scan_context != nullptr;
        xSemaphoreGive(s_wifi_scan_context_mutex);
    }
    if (scan_busy || !s_wifi_survey.start(duration_seconds, static_cast<std::uint64_t>(esp_timer_get_time() / 1000)))
        return false;
    wifi_survey_export_controller().cancel_confirmation();
    render_terminal();
    return true;
}
bool shell_session_host::wifi_survey_cancel() {
    if (!s_wifi_survey.cancel())
        return false;
    wifi_survey_export_controller().cancel_confirmation();
    cancel_wifi_survey_scan();
    append_line(s_wifi_survey.render());
    render_terminal();
    return true;
}
bool shell_session_host::wifi_survey_export(bool confirm, bool masked) {
    const std::uint64_t now = static_cast<std::uint64_t>(esp_timer_get_time() / 1000);
    auto &controller = wifi_survey_export_controller();
    if (!confirm) {
        if (s_wifi_survey.active() || !s_wifi_survey.finished()) {
            ESP_LOGW("cyberdeck_ui", "wifi survey export rejected: reason=survey_active_or_unfinished");
            return false;
        }
        if (!controller.request_confirmation(masked, now + 30000)) {
            append_line("wifi survey export already in progress; no new confirmation was armed\n");
            return false;
        }
        return true;
    }
    if (!controller.confirmation_pending()) {
        ESP_LOGW("cyberdeck_ui", "wifi survey export rejected: reason=pending_absent");
        return false;
    }
    if (s_wifi_survey.active()) {
        ESP_LOGW("cyberdeck_ui", "wifi survey export rejected: reason=survey_active");
        controller.cancel_confirmation();
        append_line("wifi survey is active; request export confirmation again when finished\n");
        return false;
    }
    std::string payload = s_wifi_survey.export_text(masked);
    string_wiper payload_wiper{payload};
    std::string path = wifi_survey_save_path();
    string_wiper path_wiper{path};
    if (payload.empty() || path.empty()) {
        ESP_LOGW("cyberdeck_ui", "wifi survey export rejected: reason=%s",
                 payload.empty() ? "payload_empty" : "path_empty");
        append_line("wifi survey export could not be prepared; confirmation remains available\n");
        return false;
    }
    s_wifi_survey_export_port.payload = payload;
    s_wifi_survey_export_port.path = path;
    const auto admission = controller.confirm(masked, now);
    s_wifi_survey_export_port.clear_staged();
    if (admission == cyberdeck_wifi_survey_export::admission_result::expired) {
        append_line("wifi survey export confirmation expired; request confirmation again\n");
        return false;
    }
    if (admission == cyberdeck_wifi_survey_export::admission_result::missing_confirmation) {
        append_line("wifi survey export confirmation mode mismatch; request confirmation again\n");
        return false;
    }
    if (admission != cyberdeck_wifi_survey_export::admission_result::accepted) {
        const char *reason = admission == cyberdeck_wifi_survey_export::admission_result::full        ? "queue_full"
                             : admission == cyberdeck_wifi_survey_export::admission_result::cancelled ? "fence_active"
                             : admission == cyberdeck_wifi_survey_export::admission_result::unavailable
                                 ? "worker_unavailable"
                             : admission == cyberdeck_wifi_survey_export::admission_result::expired ? "pending_expired"
                                                                                                    : "rejected";
        ESP_LOGW("cyberdeck_ui", "wifi survey export rejected: reason=%s", reason);
        append_line(admission == cyberdeck_wifi_survey_export::admission_result::full
                        ? "wifi survey export busy; confirmation remains available for retry\n"
                    : admission == cyberdeck_wifi_survey_export::admission_result::cancelled
                        ? "wifi survey export cancelled; system is shutting down\n"
                        : "wifi survey export admission failed; confirmation remains available\n");
        return false;
    }
    return true;
}
std::string shell_session_host::wifi_survey_render() const {
    return s_wifi_survey.active() ? s_wifi_survey.render() : std::string{};
}
void shell_session_host::set_ssh_visible(bool visible) {
    show_ssh(visible);
}
void shell_session_host::reset_ssh_filter() {
    reset_ssh_output_filter();
}
void shell_session_host::discard_ssh_composer() {
    discard_ssh_line_composer();
}
cyberdeck_ssh_line_composer &shell_session_host::ssh_composer() {
    return s_ssh_line_composer;
}
esp_err_t shell_session_host::ssh_connect(const char *user, const char *host, int port) {
    const esp_err_t result = cyberdeck_apps::service_ports::ssh_connect(user, host, port, on_ssh_data, on_ssh_state);
    if (result == ESP_OK) {
        s_ssh_expected_generation = cyberdeck_apps::service_ports::ssh_generation();
        s_ssh_applied_discard_epoch = current_ssh_discard_epoch();
    }
    return result;
}
cyberdeck_session_state shell_session_host::ssh_phase() const {
    switch (cyberdeck_apps::service_ports::ssh_state()) {
    case SSH_CLIENT_NEED_PASSWORD:
        return cyberdeck_session_state::PASSWORD;
    case SSH_CLIENT_NEED_HOST_KEY:
        return cyberdeck_session_state::HOST_KEY;
    case SSH_CLIENT_CONNECTED:
        return cyberdeck_session_state::CONNECTED;
    default:
        return cyberdeck_session_state::MENU;
    }
}
esp_err_t shell_session_host::ssh_send_data(const char *data, std::size_t length) {
    return cyberdeck_apps::service_ports::ssh_send_data(data, length);
}
esp_err_t shell_session_host::ssh_send_password(const char *password) {
    return cyberdeck_apps::service_ports::ssh_send_password(password);
}
void shell_session_host::ssh_accept_host_key() {
    cyberdeck_apps::service_ports::ssh_accept_host_key();
}
void shell_session_host::screen_turn_on() {
    screen_off_turn_on();
}
void shell_session_host::screen_turn_off() {
    screen_off_turn_off();
}
esp_err_t shell_session_host::screen_set_timeout_minutes(std::uint16_t minutes) {
    return screen_off_set_timeout_minutes(minutes);
}
bool shell_session_host::battery_protection_set_enabled(bool enabled) {
    return ::battery_protection_set_enabled(enabled);
}
bool shell_session_host::battery_protection_started() const {
    return ::battery_protection_started();
}
bool shell_session_host::battery_protection_snapshot(cyberdeck_battery_protection::snapshot *out) const {
    return ::battery_protection_get_cached_policy_snapshot(out);
}
bool shell_session_host::battery_hardware_diagnostics(cyberdeck_battery_protection::hardware_diagnostics *out) const {
    return ::battery_protection_get_hardware_diagnostics(out);
}
void shell_session_host::log_event(char level, const char *tag, const char *message) {
    cyberdeck_apps::logger *logger = cyberdeck_apps::global_runtime().app_logger();
    if (logger != nullptr)
        logger->write(level, tag, message);
}
std::string shell_session_host::recent_events(std::size_t count) {
    std::string logged;
    cyberdeck_apps::logger *logger = cyberdeck_apps::global_runtime().app_logger();
    if (logger == nullptr)
        return logged;
    logger->latest(
        count,
        [](const char *event, void *ctx) {
            if (event == nullptr || ctx == nullptr)
                return;
            auto *out = static_cast<std::string *>(ctx);
            out->append(event);
            out->append("\n");
        },
        &logged);
    return logged;
}
bool shell_session_host::cat_enqueue(const char *cwd, const char *line) {
    return s_cat_worker_ready && cyberdeck_cat_worker_enqueue(cwd, line);
}
bool shell_session_host::completion_scan_async(const cyberdeck_shell_completion::request &request,
                                               std::uint64_t token) {
    /* Enumeracao fora da task LVGL: a sessao so enfileira e espera o callback. */
    return s_completion_worker_ready && cyberdeck_completion_worker::enqueue(request, token);
}
cyberdeck_local_shell &shell_session_host::local_shell() {
    return s_local_shell;
}
cyberdeck_apps::runtime &shell_session_host::app_runtime() {
    return cyberdeck_apps::global_runtime();
}

/* LVGL key codes never cross into the session: translate here so the
 * controller depends only on its own key vocabulary. */
cyberdeck_shell_session::key translate_session_key(uint32_t key) {
    using session_key = cyberdeck_shell_session::key;
    switch (key) {
    case LV_KEY_UP:
        return session_key::up;
    case LV_KEY_DOWN:
        return session_key::down;
    case LV_KEY_LEFT:
        return session_key::left;
    case LV_KEY_RIGHT:
        return session_key::right;
    case LV_KEY_HOME:
        return session_key::home;
    case LV_KEY_END:
        return session_key::end;
    case LV_KEY_NEXT:
        return session_key::next_tab;
    case LV_KEY_ENTER:
        return session_key::enter;
    case LV_KEY_BACKSPACE:
        return session_key::backspace;
    case LV_KEY_DEL:
        return session_key::del;
    case LV_KEY_ESC:
        return session_key::esc;
    default:
        return session_key::unknown;
    }
}

bool editor_input_active() {
    return !s_music_ui_active && !s_editor_view_context.empty() &&
           !cyberdeck_editor::global_application().document().path().empty();
}
void editor_local_key(uint32_t key) {
    auto &editor_app = cyberdeck_editor::global_application();
    const auto route = [&](uint32_t value, cyberdeck_editor::key pressed) {
        if (key != value)
            return false;
        (void)editor_app.handle_key(pressed);
        render_terminal();
        return true;
    };
    route(LV_KEY_LEFT, cyberdeck_editor::key::left) || route(LV_KEY_RIGHT, cyberdeck_editor::key::right) ||
        route(LV_KEY_UP, cyberdeck_editor::key::up) || route(LV_KEY_DOWN, cyberdeck_editor::key::down) ||
        route(LV_KEY_BACKSPACE, cyberdeck_editor::key::backspace) || route(LV_KEY_DEL, cyberdeck_editor::key::del) ||
        route(LV_KEY_ENTER, cyberdeck_editor::key::enter);
}
void local_key(uint32_t key) {
    if (s_portal_visible)
        return;
    if (s_ota_visible) {
        if (key == LV_KEY_ENTER || key == LV_KEY_ESC)
            (void)cyberdeck_ota::decide(key == LV_KEY_ENTER);
        return;
    }
    if (image_local_key(key))
        return;
    if (music_view_opening()) {
        const auto mapped = key == LV_KEY_ENTER   ? cyberdeck_music_manager::key::enter
                            : key == LV_KEY_LEFT  ? cyberdeck_music_manager::key::left
                            : key == LV_KEY_RIGHT ? cyberdeck_music_manager::key::right
                            : key == LV_KEY_UP    ? cyberdeck_music_manager::key::up
                            : key == LV_KEY_DOWN  ? cyberdeck_music_manager::key::down
                                                  : cyberdeck_music_manager::key::other;
        (void)s_music_manager.handle(mapped);
        return;
    }
    if (s_music_ui_active && (s_music_view.command_open() || key == LV_KEY_ESC)) {
        (void)music_command_key(key);
        render_terminal();
        return;
    }
    if (s_music_ui_active) {
        const auto mapped = key == LV_KEY_ENTER   ? cyberdeck_music_manager::key::enter
                            : key == LV_KEY_LEFT  ? cyberdeck_music_manager::key::left
                            : key == LV_KEY_RIGHT ? cyberdeck_music_manager::key::right
                            : key == LV_KEY_UP    ? cyberdeck_music_manager::key::up
                            : key == LV_KEY_DOWN  ? cyberdeck_music_manager::key::down
                                                  : cyberdeck_music_manager::key::other;
        (void)s_music_manager.handle(mapped);
        return;
    }
    s_shell_app.handle_key(translate_session_key(key));
}

void music_indicator_action(void *) {
    /* A0: init falho fecha o ingresso antes de qualquer acesso/execucao; o
     * toque fisico normal no indicador (boot ok) segue funcionando. */
    if (!ui_ingress_open())
        return;
    /* Inicio de app por caminho de UI: negado quando o fence esta armado. */
    if (!portal_input_allowed(cyberdeck_portal::input_fence::source::remote))
        return;
    (void)cyberdeck_apps::global_runtime().execute_line("music");
}

void ota_decision_button(lv_event_t *event) {
    if (!ui_ingress_open())
        return;
    if (lv_event_get_code(event) == LV_EVENT_CLICKED)
        (void)cyberdeck_ota::decide(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)) != 0);
}

void portal_request_close() {
    if (!s_portal_visible || s_portal_closing || s_portal_request_close == nullptr ||
        !s_portal_request_close())
        return;
    s_portal_closing = true;
    lv_label_set_text(s_portal_title, "Encerrando portal...");
    lv_label_set_text(s_portal_address, "");
    lv_label_set_text(s_portal_code, "");
    lv_obj_set_hidden(s_portal_close_button, true);
}

void portal_close_button(lv_event_t *event) {
    lv_indev_t *indev = lv_indev_get_act();
    if (lv_event_get_code(event) == LV_EVENT_CLICKED && indev != nullptr &&
        lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER)
        portal_request_close();
}

void process_ota_confirmation(lv_timer_t *) {
    if (!ui_ingress_open())
        return;
    const int64_t refresh_started_us = esp_timer_get_time();
    const auto current = cyberdeck_ota::status();
    if (current.silent || current.state == cyberdeck_ota::phase::idle ||
        current.state == cyberdeck_ota::phase::failed) {
        if (s_ota_modal)
            lv_obj_set_hidden(s_ota_modal, true);
        s_ota_visible = false;
        return;
    }
    if (s_menu == nullptr)
        return;
    screen_off_turn_on();
    if (s_ota_modal == nullptr) {
        // The window manager owns s_menu and deletes its children during teardown.
        s_ota_modal = lv_btn_create(s_menu);
        lv_obj_set_ignore_layout(s_ota_modal, true);
        lv_obj_set_size(s_ota_modal, lv_pct(90), 190);
        lv_obj_center(s_ota_modal);
        lv_obj_set_style_bg_color(s_ota_modal, SURFACE, 0);
        flatten_btn_chrome(s_ota_modal);
        s_ota_title = lv_label_create(s_ota_modal);
        lv_obj_set_style_text_color(s_ota_title, WHITE, 0);
        lv_obj_align(s_ota_title, LV_ALIGN_TOP_MID, 0, 14);
        for (int index = 0; index < 2; ++index) {
            auto *button = lv_btn_create(s_ota_modal);
            s_ota_confirm_buttons[index] = button;
            lv_obj_set_size(button, 120, 48);
            lv_obj_align(button, LV_ALIGN_BOTTOM_MID, index == 0 ? -75 : 75, -12);
            lv_obj_set_style_bg_color(button, BUTTON, 0);
            flatten_btn_chrome(button);
            lv_obj_add_event_cb(button, ota_decision_button, LV_EVENT_CLICKED,
                                reinterpret_cast<void *>(static_cast<uintptr_t>(index == 0)));
            auto *label = lv_label_create(button);
            lv_label_set_text(label, index == 0 ? "Confirmar" : "Cancelar");
            lv_obj_center(label);
        }
    }
    const bool awaiting_confirmation = current.state == cyberdeck_ota::phase::awaiting_confirmation;
    for (auto *button : s_ota_confirm_buttons)
        if (button)
            lv_obj_set_hidden(button, !awaiting_confirmation);

    char message[144]{};
    if (awaiting_confirmation) {
        std::snprintf(message, sizeof(message),
                      "Autorizar firmware %s?\n%lu bytes  SHA256 %.8s\nEnter: enviar   Esc: cancelar", current.version,
                      static_cast<unsigned long>(current.total), current.sha256);
    } else if (current.state == cyberdeck_ota::phase::approved_upload) {
        std::snprintf(message, sizeof(message), "Firmware %s autorizado.\nAguardando envio...\nPrazo: %u s",
                      current.version, current.remaining_seconds);
    } else if (current.state == cyberdeck_ota::phase::receiving) {
        const unsigned percent =
            current.total == 0 ? 0 : static_cast<unsigned>((current.received * 100) / current.total);
        std::snprintf(message, sizeof(message), "Enviando firmware %s\n%u%% (%lu/%lu bytes)", current.version, percent,
                      static_cast<unsigned long>(current.received), static_cast<unsigned long>(current.total));
    } else {
        std::snprintf(message, sizeof(message), "Firmware %s validado.\nReiniciando...", current.version);
    }
    lv_label_set_text(s_ota_title, message);
    lv_obj_set_hidden(s_ota_modal, false);
    lv_obj_move_foreground(s_ota_modal);
    s_ota_visible = true;
    cyberdeck_ota::note_ui_refresh(static_cast<unsigned>(esp_timer_get_time() - refresh_started_us));
}

} // namespace

namespace cyberdeck_portal::view_ui {

bool bind_close(request_close_fn request) {
    if (s_portal_visible || request == nullptr)
        return false;
    s_portal_request_close = request;
    return true;
}

bool show_preparing() {
    if (!ui_ingress_open() || s_screen == nullptr || s_portal_request_close == nullptr ||
        s_portal_visible || s_ota_visible)
        return false;
    if (s_portal_modal == nullptr) {
        /* Child of the content root (like the OTA modal): the window manager
         * owns `s_menu` and deletes its children on teardown, and the overlay
         * stays visible to `ui.dump`/`screen.dump` for on-device validation. */
        if (s_menu == nullptr)
            return false;
        s_portal_modal = lv_btn_create(s_menu);
        lv_obj_set_ignore_layout(s_portal_modal, true);
        lv_obj_set_size(s_portal_modal, lv_pct(100), lv_pct(100));
        lv_obj_set_pos(s_portal_modal, 0, 0);
        lv_obj_set_style_bg_color(s_portal_modal, BLACK, 0);
        lv_obj_set_style_border_width(s_portal_modal, 0, 0);
        lv_obj_set_style_radius(s_portal_modal, 0, 0);
        lv_obj_set_style_shadow_width(s_portal_modal, 0, 0);
        s_portal_title = lv_label_create(s_portal_modal);
        lv_obj_set_style_text_color(s_portal_title, WHITE, 0);
        lv_obj_align(s_portal_title, LV_ALIGN_CENTER, 0, -100);
        s_portal_address = lv_label_create(s_portal_modal);
        lv_obj_set_style_text_color(s_portal_address, WHITE, 0);
        lv_obj_align(s_portal_address, LV_ALIGN_CENTER, 0, -35);
        s_portal_code = lv_label_create(s_portal_modal);
        lv_obj_set_style_text_color(s_portal_code, WHITE, 0);
        lv_obj_align(s_portal_code, LV_ALIGN_CENTER, 0, 20);
        s_portal_close_button = lv_btn_create(s_portal_modal);
        lv_obj_set_size(s_portal_close_button, 180, 56);
        lv_obj_align(s_portal_close_button, LV_ALIGN_CENTER, 0, 110);
        lv_obj_set_style_bg_color(s_portal_close_button, BUTTON, 0);
        flatten_btn_chrome(s_portal_close_button);
        lv_obj_add_event_cb(s_portal_close_button, portal_close_button, LV_EVENT_CLICKED, nullptr);
        auto *caption = lv_label_create(s_portal_close_button);
        lv_label_set_text(caption, "Fechar");
        lv_obj_center(caption);
    }
    lv_label_set_text(s_portal_title, "Portal SD - Preparando acesso exclusivo");
    lv_label_set_text(s_portal_address, "");
    lv_label_set_text(s_portal_code, "");
    lv_obj_set_hidden(s_portal_close_button, false);
    lv_obj_set_hidden(s_portal_modal, false);
    lv_obj_move_foreground(s_portal_modal);
    s_portal_closing = false;
    s_portal_failed = false;
    s_portal_visible = true;
    screen_off_turn_on();
    return true;
}

bool show_active(const char *address, const char *code) {
    if (!s_portal_visible || s_portal_closing || !cyberdeck_portal::http::active() ||
        address == nullptr || code == nullptr ||
        strnlen(address, 65) == 0 || strnlen(address, 65) > 64 || strnlen(code, 7) != 6)
        return false;
    for (std::size_t index = 0; index < 6; ++index)
        if (!std::isalnum(static_cast<unsigned char>(code[index])) ||
            static_cast<unsigned char>(code[index]) > 0x7f)
            return false;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(address); *p != 0; ++p)
        if (*p < 0x21 || *p > 0x7e)
            return false;
    lv_label_set_text(s_portal_title, "Portal SD - Acesso pela LAN");
    lv_label_set_text(s_portal_address, address);
    char display_code[16]{};
    std::snprintf(display_code, sizeof(display_code), "Codigo: %.6s", code);
    lv_label_set_text(s_portal_code, display_code);
    std::memset(display_code, 0, sizeof(display_code));
    return true;
}

void show_failed() {
    if (!s_portal_visible)
        return;
    lv_label_set_text(s_portal_title, "Portal pendente - toque em Fechar para tentar de novo");
    lv_label_set_text(s_portal_address, "");
    lv_label_set_text(s_portal_code, "");
    /* A failed close or rollback keeps the surface: reopening `closing` and the
     * button is what turns the same physical key into a retry. */
    s_portal_failed = true;
    s_portal_closing = false;
    if (s_portal_close_button != nullptr)
        lv_obj_set_hidden(s_portal_close_button, false);
}

bool finish_close() {
    if (!s_portal_visible || (!s_portal_closing && !s_portal_failed) ||
        !cyberdeck_sd_io::global_normal_access_ready())
        return false;
    lv_label_set_text(s_portal_address, "");
    lv_label_set_text(s_portal_code, "");
    lv_obj_set_hidden(s_portal_modal, true);
    s_portal_closing = false;
    s_portal_failed = false;
    s_portal_visible = false;
    return true;
}

bool visible() {
    return s_portal_visible;
}

} // namespace cyberdeck_portal::view_ui

namespace {

/* Platform ports for the portal lifecycle. Every LVGL touch happens under the
 * display lock here, so the lifecycle worker never owns UI details; the close
 * request only enqueues and never stops HTTP or the SD by itself. */
bool portal_show_preparing(void *) {
    if (!bsp_display_lock(pdMS_TO_TICKS(1000)))
        return false;
    const bool ok = cyberdeck_portal::view_ui::show_preparing();
    bsp_display_unlock();
    return ok;
}

bool portal_show_active(void *, const char *address, const char *code) {
    if (!bsp_display_lock(pdMS_TO_TICKS(1000)))
        return false;
    const bool ok = cyberdeck_portal::view_ui::show_active(address, code);
    bsp_display_unlock();
    return ok;
}

bool portal_show_failed(void *) {
    if (!bsp_display_lock(pdMS_TO_TICKS(1000)))
        return false;
    cyberdeck_portal::view_ui::show_failed();
    bsp_display_unlock();
    return true;
}

bool portal_finish_close(void *) {
    if (!bsp_display_lock(pdMS_TO_TICKS(1000)))
        return false;
    const bool ok = cyberdeck_portal::view_ui::finish_close();
    bsp_display_unlock();
    return ok;
}

bool portal_local_address(void *, char *out, std::size_t capacity) {
    if (out == nullptr || capacity == 0)
        return false;
    wifi_status_t snapshot = {};
    if (!s_shell_session_host.wifi_status(&snapshot) || !snapshot.connected || snapshot.ip[0] == '\0')
        return false;
    std::strncpy(out, snapshot.ip, capacity - 1);
    out[capacity - 1] = '\0';
    return true;
}

bool portal_open_allowed(void *) {
    return ui_ingress_open() && !s_ota_visible && !s_portal_visible && s_menu != nullptr;
}

void portal_report(void *, const char *line) {
    if (line == nullptr || !bsp_display_lock(pdMS_TO_TICKS(1000)))
        return;
    /* The terminal helpers take a complete line; the caller passes no newline. */
    std::string text(line);
    text.push_back('\n');
    append_line(text);
    bsp_display_unlock();
}

bool portal_restore_normal(void *) {
    s_cat_attempted = true;
    s_cat_worker_ready = cyberdeck_cat_worker_start("/sdcard", on_cat_result, nullptr);
    s_cat_presence = s_cat_worker_ready ? ui_resource_presence::present : ui_resource_presence::unknown;
    s_completion_attempted = true;
    s_completion_worker_ready = cyberdeck_completion_worker::start("/sdcard", on_completion_result, nullptr);
    s_completion_presence = s_completion_worker_ready ? ui_resource_presence::present : ui_resource_presence::unknown;
    /* Only after both workers are back does the fence release the keyboard. */
    (void)s_portal_input_fence.resume_after_restore(s_cat_worker_ready && s_completion_worker_ready);
    return s_cat_worker_ready && s_completion_worker_ready;
}

const cyberdeck_portal::lifecycle::ui_ports s_portal_lifecycle_ports{
    nullptr,
    portal_show_preparing,
    portal_show_active,
    portal_show_failed,
    portal_finish_close,
    portal_local_address,
    portal_open_allowed,
    portal_report,
    portal_restore_normal,
};

} // namespace


extern "C" esp_err_t cyberdeck_ui_term_dump(char *buffer, size_t capacity, size_t *out_bytes, int *out_truncated) {
    if (out_bytes == nullptr || out_truncated == nullptr || (capacity > 0 && buffer == nullptr)) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_bytes = 0;
    *out_truncated = 0;
    if (!bsp_display_lock(pdMS_TO_TICKS(1000))) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_terminal == nullptr) {
        bsp_display_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    const cyberdeck_shell_console::line_view view = compose_console_line();
    std::string rendered = get_rendered_output(view, true);
    rendered += view.text();
    const std::string snapshot = rendered.size() > capacity ? truncate_left_utf8(rendered, capacity) : rendered;
    if (!snapshot.empty()) {
        std::memcpy(buffer, snapshot.data(), snapshot.size());
    }
    *out_bytes = snapshot.size();
    *out_truncated = rendered.size() > snapshot.size() ? 1 : 0;
    bsp_display_unlock();
    return ESP_OK;
}

/* ---------------------------------------------------------------------- */
/* Console command adapters                                                */
/*                                                                         */
/* Each migrated shell command owns a manifest and reaches the platform    */
/* through one narrow port.  These adapters are the only place that knows  */
/* both sides: they keep the exact UI-side mutation the legacy switch used */
/* to perform, while the application owns parsing and the reply text.      */
/* ---------------------------------------------------------------------- */

namespace {

void wipe_saved_passwords(wifi_saved_list_t &list) {
    for (int index = 0; index < list.count; ++index) {
        volatile char *bytes = list.items[index].password;
        for (std::size_t offset = 0; offset < sizeof(list.items[index].password); ++offset)
            bytes[offset] = 0;
    }
}

struct wifi_console_adapter final : cyberdeck_wifi_console::port {
    status current_status() override {
        status result{};
        wifi_status_t snapshot = {};
        if (!s_shell_session_host.wifi_status(&snapshot))
            return result;
        result.available = true;
        result.enabled = s_shell_session_host.wifi_enabled();
        result.connected = snapshot.connected;
        if (snapshot.connected) {
            std::strncpy(result.ip, snapshot.ip, sizeof(result.ip) - 1);
            result.ip[sizeof(result.ip) - 1] = '\0';
        }
        return result;
    }

    search_outcome begin_search() override {
        if (s_wifi_survey.active())
            return search_outcome::survey_active;
        if (!s_shell_session_host.wifi_enabled())
            return search_outcome::disabled;
        s_wifi_ui_state = cyberdeck_shell_session::wifi_ui_state_t::SCANNING;
        s_wifi_model.begin_search();
        s_wifi_scan_generation = s_wifi_model.active_scan_token();
        if (!s_shell_session_host.wifi_begin_scan(s_wifi_scan_generation)) {
            s_wifi_ui_state = cyberdeck_shell_session::wifi_ui_state_t::IDLE;
            return search_outcome::scan_failed;
        }
        return search_outcome::started;
    }

    saved_outcome open_saved() override {
        s_wifi_model.begin_saved();
        wifi_saved_list_t list;
        if (!s_shell_session_host.wifi_storage_ready() || !s_shell_session_host.wifi_storage_load_all(&list) ||
            list.count == 0) {
            wipe_saved_passwords(list);
            return saved_outcome::empty;
        }
        s_wifi_saved_menu.set_list(list);
        wipe_saved_passwords(list);
        s_wifi_ui_state = cyberdeck_shell_session::wifi_ui_state_t::SAVED_SELECT;
        return saved_outcome::opened;
    }

    void audit_begin() override {
        s_shell_session_host.wifi_audit_begin();
    }

    save_outcome audit_save() override {
        const std::string path = s_shell_session_host.build_wifi_audit_save_path();
        if (path.empty() || !s_shell_session_host.wifi_audit_save(path))
            return save_outcome::unavailable;
        return save_outcome::requested;
    }

    survey_start_outcome survey_start(std::uint32_t duration_seconds) override {
        if (!s_shell_session_host.wifi_enabled())
            return survey_start_outcome::disabled;
        return s_shell_session_host.wifi_survey_start(duration_seconds) ? survey_start_outcome::started
                                                                        : survey_start_outcome::refused;
    }

    survey_action_outcome survey_cancel() override {
        return s_shell_session_host.wifi_survey_cancel() ? survey_action_outcome::applied
                                                         : survey_action_outcome::unavailable;
    }

    survey_action_outcome survey_export(bool confirm, bool masked) override {
        return s_shell_session_host.wifi_survey_export(confirm, masked) ? survey_action_outcome::applied
                                                                        : survey_action_outcome::unavailable;
    }
};

struct ssh_console_adapter final : cyberdeck_ssh_console::port {
    bool begin_session(const char *user, const char *host, int port) override {
        s_shell_session_host.reset_ssh_filter();
        s_shell_session_host.discard_ssh_composer();
        s_shell_session_host.set_ssh_visible(true);
        return s_shell_session_host.ssh_connect(user, host, port) == ESP_OK;
    }
    void log_error(const char *message) override {
        s_shell_session_host.log_event('E', "ssh", message);
    }
};

struct bluetooth_console_adapter final : cyberdeck_bluetooth_console::port {
    void start_search() override {
        s_shell_session_host.clear_ble_notice();
        s_shell_session_host.ble_scan_devices().clear();
        s_shell_session_host.mark_ble_transient_uncommitted();
        s_shell_session_host.ble_model().begin_search();
        s_shell_session_host.submit_ble_actions();
    }

    void open_paired() override {
        s_shell_session_host.clear_ble_notice();
        s_shell_session_host.mark_ble_transient_uncommitted();
        /* Explicit action: re-arm the restored bond list and keep the
         * background cycle unblocked, so Enter on a listed bond reconnects. */
        ble_bond_snapshot_t paired_snapshots[16]{};
        const std::size_t paired_count = s_shell_session_host.copy_ble_bonds(paired_snapshots, 16);
        if (paired_count != 0) {
            std::vector<cyberdeck_ble::device> paired;
            paired.reserve(paired_count);
            for (std::size_t index = 0; index < paired_count; ++index) {
                cyberdeck_ble::device item;
                item.address = paired_snapshots[index].address;
                item.addr_type = static_cast<cyberdeck_ble::address_type>(paired_snapshots[index].addr_type);
                item.name = paired_snapshots[index].name;
                item.rssi = cyberdeck_ble::k_min_rssi;
                item.kind = static_cast<cyberdeck_ble::device_kind>(paired_snapshots[index].kind);
                item.paired = true;
                item.connectable = true;
                paired.push_back(item);
            }
            s_shell_session_host.ble_model().set_paired_devices(paired);
        }
        s_shell_session_host.ble_model().begin_paired();
        s_shell_session_host.sync_ble_transient();
    }
};

struct battery_console_adapter final : cyberdeck_battery_console::port {
    bool protection_started() override {
        return s_shell_session_host.battery_protection_started();
    }
    bool set_protection(bool enabled) override {
        return s_shell_session_host.battery_protection_set_enabled(enabled);
    }
    bool snapshot(cyberdeck_battery_protection::snapshot &out) override {
        return s_shell_session_host.battery_protection_snapshot(&out);
    }
    bool hardware_diagnostics(cyberdeck_battery_protection::hardware_diagnostics &out) override {
        return s_shell_session_host.battery_hardware_diagnostics(&out);
    }
};

struct screen_console_adapter final : cyberdeck_screen_console::port {
    void turn_on() override {
        s_shell_session_host.screen_turn_on();
    }
    void turn_off() override {
        s_shell_session_host.screen_turn_off();
    }
    bool set_timeout_minutes(std::uint16_t minutes) override {
        return s_shell_session_host.screen_set_timeout_minutes(minutes) == ESP_OK;
    }
};

struct event_log_console_adapter final : cyberdeck_event_log_console::port {
    std::string recent_events(std::size_t count) override {
        return s_shell_session_host.recent_events(count);
    }
};

wifi_console_adapter s_wifi_console_adapter;
ssh_console_adapter s_ssh_console_adapter;
bluetooth_console_adapter s_bluetooth_console_adapter;
battery_console_adapter s_battery_console_adapter;
screen_console_adapter s_screen_console_adapter;
event_log_console_adapter s_event_log_console_adapter;

} // namespace

extern "C" esp_err_t cyberdeck_ui_init(void) {
    if (s_ui_ready)
        return ESP_OK;
    /* Lend the session host to the shell application before anything can
     * compose a prompt or dispatch a key.  The console itself is created by
     * the supervisor's start hook, so the shell owns its own lifecycle. */
    s_shell_app.attach_console(s_shell_session_host);
    /* Console command applications borrow the same UI-owned services through
     * their own narrow ports; nothing else about their lifecycle is shared. */
    cyberdeck_wifi_console_app::global_application().attach(s_wifi_console_adapter);
    cyberdeck_ssh_console_app::global_application().attach(s_ssh_console_adapter);
    cyberdeck_bluetooth_console_app::global_application().attach(s_bluetooth_console_adapter);
    cyberdeck_battery_console_app::global_application().attach(s_battery_console_adapter);
    cyberdeck_screen_console_app::global_application().attach(s_screen_console_adapter);
    cyberdeck_event_log_console_app::global_application().attach(s_event_log_console_adapter);
    s_keyboard_attempted = true; /* ANTES do start */
    if (!s_keyboard_dispatch.start(on_keyboard_event, nullptr)) {
        /* start falso: pode ter alocado parcialmente => unknown (nunca absent). */
        s_keyboard_presence = ui_resource_presence::unknown;
        return ui_init_failed(ESP_ERR_NO_MEM);
    }
    s_keyboard_presence = ui_resource_presence::present;
    s_wifi_state_queue = xQueueCreate(1, sizeof(wifi_state_update));
    if (s_wifi_state_queue == nullptr) {
        return ui_init_failed(ESP_ERR_NO_MEM);
    }
    if (s_wifi_survey_export_queue == nullptr)
        s_wifi_survey_export_queue = xQueueCreate(WIFI_SURVEY_EXPORT_QUEUE_CAPACITY, sizeof(survey_export_job *));
    if (s_wifi_survey_export_results == nullptr)
        s_wifi_survey_export_results = xQueueCreate(WIFI_SURVEY_EXPORT_QUEUE_CAPACITY, sizeof(survey_export_result));
    /* App-lifetime e criado ANTES de qualquer guarda fail-closed que o le. */
    if (s_wifi_survey_export_done == nullptr)
        s_wifi_survey_export_done = xSemaphoreCreateBinary();
    if (s_wifi_survey_export_queue == nullptr || s_wifi_survey_export_results == nullptr ||
        s_wifi_survey_export_done == nullptr) {
        return ui_init_failed(ESP_ERR_NO_MEM);
    }
    /* Depois de um quiesce bem-sucedido o worker nao e recriado e a admissao
     * continua fechada (fence sticky por boot). */
    if (!s_wifi_survey_export_stopped.load(std::memory_order_acquire)) {
        if (s_wifi_survey_export_task == nullptr && xTaskCreate(wifi_survey_export_worker, "wifi_survey_io", 8192,
                                                                nullptr, 4, &s_wifi_survey_export_task) != pdPASS) {
            s_wifi_survey_export_task = nullptr;
            return ui_init_failed(ESP_ERR_NO_MEM);
        }
    }
    /* Keep one late result alongside the current scan.  Generation checks
     * discard it without allowing it to starve the newer result. */
    s_wifi_scan_queue = xQueueCreate(2, sizeof(wifi_scan_result *));
    s_wifi_scan_context_mutex = xSemaphoreCreateMutex();
    if (s_wifi_survey_scan_queue == nullptr)
        s_wifi_survey_scan_queue = xQueueCreate(2, sizeof(wifi_survey_scan_result *));
    if (s_wifi_survey_context_mutex == nullptr)
        s_wifi_survey_context_mutex = xSemaphoreCreateMutex();
    if (s_wifi_survey_callback_done == nullptr)
        s_wifi_survey_callback_done = xSemaphoreCreateBinary();
    if (s_wifi_scan_queue == nullptr || s_wifi_scan_context_mutex == nullptr || s_wifi_survey_scan_queue == nullptr ||
        s_wifi_survey_context_mutex == nullptr || s_wifi_survey_callback_done == nullptr) {
        return ui_init_failed(ESP_ERR_NO_MEM);
    }
    s_ble_event_queue = xQueueCreate(9, sizeof(ble_mgr_event_t));
    if (s_ble_event_queue == nullptr) {
        return ui_init_failed(ESP_ERR_NO_MEM);
    }
    s_ssh_event_queue = xQueueCreate(k_ssh_event_queue_capacity, sizeof(ssh_ui_event));
    if (s_ssh_event_queue == nullptr) {
        return ui_init_failed(ESP_ERR_NO_MEM);
    }
    s_ble_observer = cyberdeck_apps::service_ports::ble_register_observer(on_ble_event, nullptr);
    s_cat_attempted = true;
    s_cat_worker_ready = cyberdeck_cat_worker_start("/sdcard", on_cat_result, nullptr);
    s_cat_presence = s_cat_worker_ready ? ui_resource_presence::present : ui_resource_presence::unknown;
    s_completion_attempted = true;
    s_completion_worker_ready = cyberdeck_completion_worker::start("/sdcard", on_completion_result, nullptr);
    s_completion_presence = s_completion_worker_ready ? ui_resource_presence::present : ui_resource_presence::unknown;
    cyberdeck_portal::global_application().bind_open(&cyberdeck_portal::lifecycle::request_open);
    (void)cyberdeck_portal::view_ui::bind_close(&cyberdeck_portal::lifecycle::request_close);
    if (!cyberdeck_portal::lifecycle::start(s_portal_lifecycle_ports)) {
        ESP_LOGW("cyberdeck_ui", "portal lifecycle unavailable; `portal` stays closed");
    }
    auto &window_manager = cyberdeck_window_manager_adapter::global();
    if (!window_manager.init()) {
        return ui_init_failed(ESP_ERR_NO_MEM);
    }
    if (window_manager.policy().create(1, s_shell_view_context) != cyberdeck_window_manager::view_status::ok) {
        return ui_init_failed(ESP_ERR_NO_MEM);
    }
    if (window_manager.policy().create(2, s_editor_view_context) != cyberdeck_window_manager::view_status::ok) {
        return ui_init_failed(ESP_ERR_NO_MEM);
    }
    cyberdeck_editor::global_application().bind_input(
        cyberdeck_apps::input_facade(cyberdeck_apps::global_runtime().app_grant("cyberdeck.editor"),
                                     window_manager.policy()),
        s_editor_view_context);
    s_screen = window_manager.screen();
    s_menu = window_manager.content();
    s_music_manager.bind(music_manager_action, music_manager_close, nullptr);
    if (!s_music_view.create(s_menu, music_view_action, nullptr)) {
        return ui_init_failed(ESP_ERR_NO_MEM);
    }
    style_base(s_menu, BLACK, WHITE);
    lv_obj_set_style_pad_all(s_menu, 0, 0);
    disable_scrolling(s_menu);
    if (!s_header_view.create(window_manager.system_bar())) {
        return ui_init_failed(ESP_ERR_NO_MEM);
    }
    s_header_view.set_music_action(music_indicator_action, nullptr);
    s_wifi_listener_attempted = true; /* ANTES do registro */
    {
        /* PRES: o resultado e observado para presenca, mas o tratamento de boot
         * continua o mesmo (nao cria novo exit de init). */
        const esp_err_t wifi_register = cyberdeck_apps::service_ports::wifi_set_state_callback(on_wifi_state, nullptr);
        s_wifi_listener_presence =
            wifi_register == ESP_OK ? ui_resource_presence::present : ui_resource_presence::unknown;
    }
    s_last_clock_text.clear();
    update_clock(nullptr);
    /* Prime the header once.  cyberdeck_ui_init runs before
     * battery_protection_start(), so this call returns early today and the
     * header is populated by the first 1 s tick; it is kept for the case where
     * the startup order changes.  Only the dedicated battery timer samples the
     * policy, so each observation carries a real interval. */
    refresh_battery_status();
    s_clock_timer = lv_timer_create(update_clock, 1000, nullptr);
    s_wifi_state_timer = lv_timer_create(process_wifi_state, 100, nullptr);
    s_wifi_scan_timer = lv_timer_create(process_wifi_scan, 100, nullptr);
    s_ble_timer = lv_timer_create(process_ble_events, 100, nullptr);
    s_ssh_timer = lv_timer_create(process_ssh_events, 100, nullptr);
    s_wifi_audit_timer = lv_timer_create(process_wifi_audit, 100, nullptr);
    s_wifi_survey_timer = lv_timer_create(process_wifi_survey, 100, nullptr);
    s_battery_timer = lv_timer_create(process_battery_protection, 1000, nullptr);
    s_terminal_output_timer = lv_timer_create(process_terminal_output, 100, nullptr);
    s_music_status_timer = lv_timer_create(process_music_status, 250, nullptr);
    s_image_status_timer = lv_timer_create(process_image_status, 100, nullptr);
    s_ota_timer = lv_timer_create(process_ota_confirmation, 250, nullptr);
    if (s_clock_timer == nullptr || s_wifi_state_timer == nullptr || s_wifi_scan_timer == nullptr ||
        s_ble_timer == nullptr || s_ssh_timer == nullptr || s_wifi_audit_timer == nullptr ||
        s_wifi_survey_timer == nullptr || s_battery_timer == nullptr || s_terminal_output_timer == nullptr ||
        s_music_status_timer == nullptr || s_image_status_timer == nullptr || s_ota_timer == nullptr) {
        return ui_init_failed(ESP_ERR_NO_MEM);
    }
    const cyberdeck_terminal_view::callbacks terminal_callbacks{
        focused, terminal_insert, terminal_changed, terminal_key, virtual_keyboard_changed, terminal_geometry_changed};
    if (!s_terminal_view.create(s_screen, s_menu, TERMINAL_LIMIT, terminal_callbacks) ||
        !s_editor_view.create(s_menu, editor_view_action, nullptr)) {
        return ui_init_failed(ESP_ERR_NO_MEM);
    }
    s_terminal = s_terminal_view.textarea();
    reset_ssh_output_filter();
    discard_ssh_line_composer();
    s_ble_transient_active = false;
    s_ble_transient_committed = false;
    s_scrollback.clear();
    render_terminal();
    /* The shell supervisor starts after this function returns and may run
     * on the boot task.  Let the existing LVGL timer perform the first
     * prompt render in the authorized context. */
    s_terminal_output_dirty = true;

    s_keyboard = s_terminal_view.keyboard();
    s_ui_init_failed = false;
    s_ui_ready = true;
    return ESP_OK;
}

extern "C" void cyberdeck_serial_click_teardown(void) __attribute__((weak));

extern "C" cyberdeck_ui_ack_step cyberdeck_ui_remove_wifi_listener(std::uint32_t timeout_ms) {
    /* A1/W: ESP_OK (inclui absent idempotente do bounded) => ack. */
    const esp_err_t removed = wifi_mgr_remove_state_callback_bounded(on_wifi_state, nullptr, timeout_ms);
    if (removed == ESP_OK)
        return cyberdeck_ui_ack_step::ack;
    if (removed == ESP_ERR_TIMEOUT)
        return cyberdeck_ui_ack_step::timeout;
    return cyberdeck_ui_ack_step::invalid;
}

extern "C" cyberdeck_ui_ack_step cyberdeck_ui_stop_keyboard_dispatcher(std::uint32_t timeout_ms) {
    /* A1/K: somente o stop TIPADO (nunca o void/legacy). */
    switch (s_keyboard_dispatch.stop(timeout_ms)) {
    case cyberdeck_keyboard_dispatch::stop_result::ack:
        return cyberdeck_ui_ack_step::ack;
    case cyberdeck_keyboard_dispatch::stop_result::timeout:
        return cyberdeck_ui_ack_step::timeout;
    case cyberdeck_keyboard_dispatch::stop_result::invalid:
    default:
        return cyberdeck_ui_ack_step::invalid;
    }
}

extern "C" bool cyberdeck_ui_resource_presence(ui_resource_presence_snapshot *out) {
    /* Fail-closed: nada copiado antes da falha e nunca cross-task (contrato no
     * header — mesma task do init, depois de ela retornar erro). */
    if (out == nullptr)
        return false;
    if (!s_ui_init_failed)
        return false; /* fail-closed: nada copiado antes da falha */
    *out = s_failure_presence;
    return true;
}

extern "C" void cyberdeck_ui_deinit(void) {
    /* The portal lifecycle owns the SD while the screen is visible; refuse the
     * teardown instead of leaving the volume granted to a dead UI. */
    cyberdeck_portal::lifecycle::stop();

    if (s_portal_visible)
        return;
    /* Antes de destruir qualquer widget: cancela jobs de clique pendentes sob a
     * POSSE do LVGL (lock do display), pois lv_async_call_cancel e a remocao de
     * event callbacks exigem esse ownership.  No host o simbolo e fraco. */
    if (cyberdeck_serial_click_teardown != nullptr && bsp_display_lock(pdMS_TO_TICKS(1000))) {
        cyberdeck_serial_click_teardown();
        bsp_display_unlock();
    }
    if (s_ota_timer != nullptr) {
        lv_timer_del(s_ota_timer);
        s_ota_timer = nullptr;
    }
    s_ota_modal = nullptr;
    s_ota_title = nullptr;
    s_ota_confirm_buttons[0] = nullptr;
    s_ota_confirm_buttons[1] = nullptr;
    s_ota_visible = false;
    s_cat_worker_ready = false;
    s_completion_worker_ready = false;
    if (!destroy_ui_resource_handles()) {
        ESP_LOGW("cyberdeck_ui", "cleanup fail-closed: UI preservada");
        return;
    }
}

extern "C" void cyberdeck_keyboard_input(const char *text, size_t length, uint8_t modifier, uint32_t special_key) {
    if (cyberdeck_poweroff_pending())
        return;
    /* Wrapper fisico e unico chamador de submit_physical (header privado). */
    (void)cyberdeck_keyboard_dispatch::submit_physical(text, length, modifier, special_key);
}

extern "C" bool cyberdeck_keyboard_wait_delivered(uint32_t timeout_ms) {
    return s_keyboard_dispatch.wait_delivered(timeout_ms);
}

extern "C" bool cyberdeck_keyboard_submit_token(const char *text, size_t length, uint8_t modifier, uint32_t special_key,
                                                uint32_t *token_out) {
    cyberdeck_keyboard_dispatch::submission submission{};
    const auto result = s_keyboard_dispatch.submit_reporting(text, length, modifier, special_key, true, &submission);
    if (result != cyberdeck_keyboard_dispatch::submit_result::queued)
        return false;
    if (token_out != nullptr)
        *token_out = submission.token;
    return true;
}

extern "C" int cyberdeck_keyboard_submit_token_ex(const char *text, size_t length, uint8_t modifier,
                                                  uint32_t special_key, uint32_t *token_out) {
    cyberdeck_keyboard_dispatch::submission submission{};
    const auto result = s_keyboard_dispatch.submit_reporting(text, length, modifier, special_key, true, &submission);
    if (token_out != nullptr)
        *token_out = submission.token;
    switch (result) {
    case cyberdeck_keyboard_dispatch::submit_result::queued:
        return 0;
    case cyberdeck_keyboard_dispatch::submit_result::rejected_fenced:
        return 1;
    case cyberdeck_keyboard_dispatch::submit_result::rejected_invalid:
        return 2;
    case cyberdeck_keyboard_dispatch::submit_result::unavailable:
    default:
        return 3;
    }
}

extern "C" int cyberdeck_keyboard_wait_token(uint32_t token, uint32_t timeout_ms) {
    switch (s_keyboard_dispatch.wait_delivered(token, timeout_ms)) {
    case cyberdeck_keyboard_dispatch::delivery_result::delivered:
        return 0;
    case cyberdeck_keyboard_dispatch::delivery_result::cancelled:
        return 1;
    case cyberdeck_keyboard_dispatch::delivery_result::denied_fenced:
        return 2;
    case cyberdeck_keyboard_dispatch::delivery_result::timeout:
        return 3;
    case cyberdeck_keyboard_dispatch::delivery_result::invalid:
    case cyberdeck_keyboard_dispatch::delivery_result::busy:
    case cyberdeck_keyboard_dispatch::delivery_result::pending:
    default:
        return 4;
    }
}

extern "C" bool cyberdeck_keyboard_release_token(uint32_t token) {
    return s_keyboard_dispatch.release(token);
}

extern "C" bool cyberdeck_keyboard_submit_reporting(const char *text, size_t length, uint8_t modifier,
                                                    uint32_t special_key) {
    if (cyberdeck_poweroff_pending())
        return false;
    /* Um evento anterior pode ter expirado na espera e ainda sinalizar depois;
     * descartar o residuo evita que a espera do proximo retorne cedo. */
    (void)s_keyboard_dispatch.wait_delivered(0);
    return s_keyboard_dispatch.submit_reporting(text, length, modifier, special_key, true);
}

extern "C" bool cyberdeck_ui_poweroff_freeze(uint32_t timeout_ms) {
    if (!bsp_display_lock(pdMS_TO_TICKS(timeout_ms)))
        return false;
    for (auto *timer :
         {s_clock_timer, s_wifi_state_timer, s_wifi_scan_timer, s_ble_timer, s_ssh_timer, s_wifi_audit_timer,
          s_wifi_survey_timer, s_battery_timer, s_terminal_output_timer, s_music_status_timer, s_ota_timer}) {
        if (timer != nullptr)
            lv_timer_pause(timer);
    }
    s_keyboard_dispatch.stop();
    bsp_display_unlock();
    return true;
}

extern "C" bool cyberdeck_ui_audit_quiesce(uint32_t timeout_ms) {
    return s_wifi_audit.quiesce(timeout_ms);
}

extern "C" bool cyberdeck_ui_audit_save_drain(uint32_t timeout_ms) {
    /* The controller publishes/retains the pending save ACK inside the call;
     * `timeout_ms` documents the handoff window and keeps the seam explicit. */
    (void)timeout_ms;
    (void)s_wifi_audit.drain_save();
    return true;
}

/* Quiesce do survey export: NAO usa LVGL/bsp_display_lock, nao para o radio,
 * nao fecha o SD e nao deleta a task. Chamar de task fora da LVGL. */
namespace cyberdeck_portal::input_fence {
policy &cyberdeck_ui_portal_input_policy() {
    return s_portal_input_fence;
}
} // namespace cyberdeck_portal::input_fence

extern "C" bool cyberdeck_ui_portal_input_fence(uint32_t timeout_ms) {
    if (!cyberdeck_portal::input_fence::k_arm_allowed) {
        /* Nao chamavel nesta sub-slice: clique sintetico do serial ainda chega
         * direto ao LVGL.  Recusa armar em vez de dar falsa seguranca. */
        return false;
    }
    /* O worker nao possui o display lock. A pausa dos cliques toma esse lock
     * apenas com o saldo restante e emite uma prova reversivel de drain. */
    const std::uint64_t started = static_cast<std::uint64_t>(esp_timer_get_time()) / 1000ULL;
    s_portal_input_fence.arm();
    cyberdeck_display_click::pause_admission();
    (void)s_keyboard_dispatch.drain_remote_pending();
    const auto queued = s_keyboard_dispatch.pending();
    const std::uint64_t elapsed = static_cast<std::uint64_t>(esp_timer_get_time()) / 1000ULL - started;
    const bool click_drained =
        queued.remote == 0 && elapsed < static_cast<std::uint64_t>(timeout_ms) &&
        cyberdeck_display_click::pause_for_serial_stop(timeout_ms - static_cast<std::uint32_t>(elapsed));
    const std::uint64_t total_elapsed = static_cast<std::uint64_t>(esp_timer_get_time()) / 1000ULL - started;
    if (!click_drained || total_elapsed >= static_cast<std::uint64_t>(timeout_ms)) {
        /* Sem ACK de ambos os canais, entrada e clique ficam pausados.
         * Somente o dono do lifecycle pode tentar a restauracao. */
        s_portal_input_fence.mark_timeout();
        return false;
    }
    return true;
}

extern "C" bool cyberdeck_ui_survey_export_quiesce(uint32_t timeout_ms) {
    return wifi_survey_export_lifecycle().quiesce(timeout_ms) ==
           cyberdeck_wifi_survey_export::quiesce_result::completed;
}

extern "C" void cyberdeck_ui_poweroff_message(const char *message) {
    if (message == nullptr || !bsp_display_lock(pdMS_TO_TICKS(1000)))
        return;
    append_output(message, strlen(message), false);
    render_terminal();
    bsp_display_unlock();
}
