#!/usr/bin/env python3
"""Structural contract for UI resource cleanup and partial initialization."""

from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[3]
UI = ROOT / "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp"


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening + 1:index]
    raise AssertionError(f"unclosed function: {signature}")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def require_before(source: str, first: str, second: str, message: str) -> None:
    require(first in source and second in source and source.index(first) < source.index(second),
            message)


def if_branch(source: str, *fragments: str) -> tuple[int, str] | None:
    """Return (offset, balanced body) of the first `if` whose condition holds
    every fragment, so both braced and single-statement branches are covered."""
    for match in re.finditer(r"\bif\s*\(", source):
        opening = source.index("(", match.end() - 1)
        depth = 0
        closing = -1
        for index in range(opening, len(source)):
            if source[index] == "(":
                depth += 1
            elif source[index] == ")":
                depth -= 1
                if depth == 0:
                    closing = index
                    break
        if closing < 0:
            return None
        condition = source[opening + 1:closing]
        if not all(re.search(fragment, condition, re.S) for fragment in fragments):
            continue
        cursor = closing + 1
        while cursor < len(source) and source[cursor].isspace():
            cursor += 1
        if cursor < len(source) and source[cursor] == "{":
            depth = 0
            for index in range(cursor, len(source)):
                if source[index] == "{":
                    depth += 1
                elif source[index] == "}":
                    depth -= 1
                    if depth == 0:
                        return match.start(), source[cursor + 1:index]
            return None
        return match.start(), source[closing + 1:source.index(";", closing) + 1]
    return None


# One named entry per acquisition phase of cyberdeck_ui_init(), in acquisition
# order: (phase name, condition fragments, must unwind what was already built).
# The last two entries are the Fase 8 fail-closed phases of the composed root.
# The first phase is exempt because it runs before any resource is owned.
FAIL_CLOSED_PHASES = (
    ("keyboard dispatch start",
     (r"!\s*s_keyboard_dispatch\s*\.\s*start\s*\(\s*on_keyboard_event",), False),
    ("wifi state queue",
     (r"s_wifi_state_queue\s*==\s*nullptr",), True),
    ("survey export queues",
     (r"s_wifi_survey_export_queue\s*==\s*nullptr",
      r"s_wifi_survey_export_results\s*==\s*nullptr"), True),
    ("survey export worker",
     (r"s_wifi_survey_export_task\s*==\s*nullptr",
      r"xTaskCreate\s*\(\s*wifi_survey_export_worker"), True),
    ("wifi scan queue and scan context mutex",
     (r"s_wifi_scan_queue\s*==\s*nullptr",
      r"s_wifi_scan_context_mutex\s*==\s*nullptr"), True),
    ("ble event queue",
     (r"s_ble_event_queue\s*==\s*nullptr",), True),
    ("ssh event queue",
     (r"s_ssh_event_queue\s*==\s*nullptr",), True),
    ("window manager composed root",
     (r"!\s*window_manager\s*\.\s*init\s*\(\s*\)",), True),
    ("shell surface registration",
     (r"window_manager\s*\.\s*policy\s*\(\s*\)\s*\.\s*create\s*\(",
       r"view_status\s*::\s*ok"), True),
    ("editor surface registration",
     (r"window_manager\s*\.\s*policy\s*\(\s*\)\s*\.\s*create\s*\(\s*2\s*,\s*s_editor_view_context",
      r"view_status\s*::\s*ok"), True),
    ("music view",
     (r"!\s*s_music_view\.create\s*\(",), True),
    ("header view",
     (r"!\s*s_header_view\.create\s*\(",), True),
    ("LVGL timers",
     (r"s_clock_timer\s*==\s*nullptr",
      r"s_terminal_output_timer\s*==\s*nullptr"), True),
    ("terminal view",
     (r"!\s*s_terminal_view\.create\s*\(",), True),
)


def main() -> int:
    source = UI.read_text(encoding="utf-8")
    init = function_body(source, "extern \"C\" esp_err_t cyberdeck_ui_init(")
    cleanup = function_body(source, "bool destroy_ui_resource_handles(")
    music_create_calls = re.findall(r"s_music_view\.create\(([^,]+),", source)
    require(music_create_calls == ["s_menu", "s_menu"],
            "music view must be layered inside the shell content area")
    require("disable_scrolling(s_menu);" in init,
            "the shared content parent must not scroll or chain events into the global root")
    require("s_menu = window_manager.content();" in init and
            "s_header_view.create(window_manager.system_bar())" in init,
            "music content and fixed system bar must remain distinct root regions")
    require("ssh_stopped = cyberdeck_apps::service_ports::ssh_disconnect_and_wait(k_ssh_disconnect_timeout_ms)" in cleanup,
            "cleanup must join SSH before deleting its event queue")
    require(cleanup.index("ssh_disconnect_and_wait") < cleanup.index("vQueueDelete(s_ssh_event_queue)"),
            "SSH task must stop before its event queue is deleted")
    for handle, deleter in (
        ("s_wifi_scan_context_mutex", "vSemaphoreDelete"),
        ("s_wifi_scan_queue", "vQueueDelete"),
        ("s_wifi_state_queue", "vQueueDelete"),
        ("s_ble_event_queue", "vQueueDelete"),
        ("s_ssh_event_queue", "vQueueDelete"),
    ):
        block = re.search(rf"if\s*\(\s*{handle}\s*!=\s*nullptr\s*\)\s*\{{(?P<body>.*?)\}}",
                          cleanup, re.S)
        require(block is not None, f"cleanup must guard {handle}")
        if block is not None:
            body = block.group("body")
            require(deleter in body, f"cleanup must delete {handle}")
            require(re.search(rf"{handle}\s*=\s*nullptr\s*;", body) is not None,
                    f"cleanup must zero {handle}")
    require("s_keyboard_dispatch.stop();" in cleanup,
            "cleanup must stop the keyboard dispatcher")
    require("cyberdeck_editor::global_application().unbind_input();" in cleanup,
            "cleanup must unbind the editor input facade")
    require(cleanup.index("s_shell_view_context = {}") <
            cleanup.index("cyberdeck_editor::global_application().unbind_input()"),
            "shell surface must be quiesced before editor teardown")
    require(cleanup.count("begin_teardown(s_editor_view_context)") == 1 and
            cleanup.count("remove(s_editor_view_context)") == 1 and
            cleanup.count("s_editor_view_context = {}") == 1,
            "editor surface must be torn down and cleared exactly once")

    # TEST-HOST-BOOT-01: repeated init/deinit must be a no-op after the first
    # successful cycle, and cleanup must remain safe when called twice.
    require(re.search(r"if\s*\(\s*s_ui_ready\s*\)\s*return\s+ESP_OK\s*;", init)
            is not None,
            "a repeated UI init must return success without acquiring resources")
    require("s_ui_ready = true;" in init,
            "UI readiness must be published only by the successful init path")
    require("s_ui_ready = false;" in cleanup,
            "UI cleanup must clear readiness for a later init cycle")
    require(cleanup.count("window_manager.deinit();") == 1,
            "duplicate teardown must have one centralized, idempotent root release")
    for timer in ("s_clock_timer", "s_wifi_state_timer", "s_wifi_scan_timer",
                  "s_ble_timer", "s_ssh_timer", "s_wifi_audit_timer", "s_wifi_survey_timer",
                  "s_battery_timer", "s_terminal_output_timer"):
        require(re.search(rf"if\s*\(\s*{timer}\s*!=\s*nullptr\s*\)", cleanup)
                is not None and re.search(rf"{timer}\s*=\s*nullptr\s*;", cleanup)
                is not None,
                f"teardown must delete and clear {timer} exactly through a guarded path")

    # TEST-HOST-LVGL-02: quiesce producers and unregister callbacks before
    # deleting LVGL timers/queues, so late work cannot target freed objects.
    # W: fail-closed PRIMEIRO — sem ACK do listener Wi-Fi, nada e destruido.
    removal = "cyberdeck_apps::service_ports::wifi_remove_state_callback_bounded(on_wifi_state, nullptr, 0)"
    require_before(cleanup, removal, "s_keyboard_dispatch.stop();",
                   "bounded Wi-Fi removal must precede every producer teardown")
    require_before(cleanup, removal, "cyberdeck_cat_worker_teardown();",
                   "bounded Wi-Fi removal must precede worker teardown")
    require_before(cleanup, removal, "lv_timer_del(s_clock_timer)",
                   "Wi-Fi callbacks must be unregistered before any timer deletion")
    require_before(cleanup, "return false;", "s_keyboard_dispatch.stop();",
                   "a missing ACK must return false before any teardown")
    require_before(cleanup, "return false;", "lv_timer_del(s_clock_timer)",
                   "a missing ACK must return false before any timer deletion")
    require_before(cleanup, "s_ble_observer = nullptr;",
                   "vQueueDelete(s_ble_event_queue)",
                   "BLE observer must be unregistered before its event queue is deleted")
    require("cyberdeck_cat_worker_teardown();" in cleanup,
            "late cat results must be quiesced during UI teardown")
    require(cleanup.count("wifi_remove_state_callback_bounded(on_wifi_state, nullptr, 0)") == 1,
            "Wi-Fi state callback must be removed (bounded/ACK) exactly once per cleanup pass")
    declared_timers = set(re.findall(r"lv_timer_t\s*\*\s*(s_[a-z_]+_timer)\s*=", source))
    deleted_timers = re.findall(r"lv_timer_del\((s_[a-z_]+_timer)\)", cleanup)
    require(declared_timers == set(deleted_timers) and len(deleted_timers) == len(declared_timers) and
            all(f"{timer} = nullptr;" in cleanup for timer in declared_timers),
            "every declared LVGL timer must be canceled exactly once and reset on teardown")

    # Survey export queues/task are deliberately process-lifetime, unlike UI
    # handles. They must be initialized once and never reclaimed by UI teardown.
    require("WIFI_SURVEY_EXPORT_QUEUE_CAPACITY = 1" in source and
            "if (s_wifi_survey_export_queue == nullptr)" in init and
            "if (s_wifi_survey_export_results == nullptr)" in init and
            "if (s_wifi_survey_export_task == nullptr" in init,
            "survey export worker and capacity-one queues are lazily initialized and reusable")
    for resource in ("s_wifi_survey_export_queue", "s_wifi_survey_export_results",
                     "s_wifi_survey_export_task"):
        require(resource not in cleanup,
                f"app-lifetime survey export resource {resource} must survive UI cleanup/reinit")
    require("s_wifi_survey_export_queue == nullptr || s_wifi_survey_export_results == nullptr" in init,
            "partial export queue initialization fails closed without destroying reusable resources")
    # The done semaphore is app-lifetime and created once: a fail-closed guard
    # that reads it must never run before the creation, or the first init
    # returns ESP_ERR_NO_MEM and the UI never starts.
    done_create = init.find("s_wifi_survey_export_done = xSemaphoreCreateBinary()")
    require(done_create >= 0, "init must create the survey export done semaphore")
    for match in re.finditer(r"s_wifi_survey_export_done\s*==\s*nullptr", init):
        if "return ESP_ERR_NO_MEM" in init[match.start():match.start() + 160]:
            require(match.start() > done_create,
                    "the survey export done semaphore must be created before any fail-closed guard reads it")

    require("s_keyboard_dispatch.start(on_keyboard_event, nullptr)" in init,
            "init must start the keyboard dispatcher")
    require(init.count("window_manager.policy().create(") == 2,
            "init must account for exactly shell and editor surfaces")
    require_before(init, "window_manager.policy().create(2, s_editor_view_context)",
                    "cyberdeck_editor::global_application().bind_input(",
                    "editor input must bind only after its surface is created")

    offsets = []
    for phase, fragments, must_unwind in FAIL_CLOSED_PHASES:
        branch = if_branch(init, *fragments)
        require(branch is not None,
                f"init must keep a fail-closed branch for the {phase} phase")
        if branch is None:
            continue
        offset, body = branch
        # A0 (NEG-CLICK-DEINIT-A0-01..15): falha sob o display lock NAO destroi,
        # nao faz join/free e nao espera: apenas fecha o ingresso sticky.
        require("return ui_init_failed(" in body,
                f"the {phase} phase must fail closed through ui_init_failed()")
        require("destroy_ui_resource_handles()" not in body,
                f"the {phase} phase must NOT destroy resources under the display lock")
        require("ESP_ERR_NO_MEM" in body or "ESP_ERR_INVALID_STATE" in body,
                f"the {phase} phase must keep the typed error")
        _ = must_unwind
        offsets.append(offset)
    require(len(offsets) == len(FAIL_CLOSED_PHASES),
            "every acquisition phase must be enumerated exactly once")
    require(all(left < right for left, right in zip(offsets, offsets[1:])),
            "the fail-closed phases must follow the acquisition order")
    require(init.count("return ui_init_failed(") >= len(FAIL_CLOSED_PHASES) - 1,
            "every fail-closed exit must go through ui_init_failed()")
    require("return ESP_ERR_NO_MEM" not in init and "return ESP_ERR_INVALID_STATE" not in init,
            "init must not keep raw error exits outside ui_init_failed()")
    require("destroy_ui_resource_handles()" not in init and "lv_timer_del(" not in init and
            "vQueueDelete(" not in init and "vSemaphoreDelete(" not in init and
            "s_keyboard_dispatch.stop(" not in init and "esp_restart" not in init,
            "A0: init failure must never destroy/join/stop or reset under the display lock")
    # ---- A0 (NEG-CLICK-DEINIT-A0-01..15): ingresso sticky e app_main ----
    helper = function_body(source, "esp_err_t ui_init_failed(esp_err_t error) {")
    require("s_ui_init_failed = true" in helper and "s_ui_ready = false" in helper and
            "destroy_ui_resource_handles(" not in helper and "xTaskCreate" not in helper,
            "A0: ui_init_failed must only publish the sticky flag and keep the partial UI")
    ingress = function_body(source, "bool ui_ingress_open() {")
    require("s_ui_ready" in ingress and "s_ui_init_failed" in ingress,
            "A0: ui_ingress_open must gate ready AND the sticky failure flag")
    for entry in ("void on_keyboard_event(const char *text", "void ota_decision_button(",
                  "void process_ble_events(lv_timer_t *) {", "void process_battery_protection(lv_timer_t *) {",
                  "void process_music_status(lv_timer_t *) {", "void process_image_status(lv_timer_t *) {",
                  "void update_clock(lv_timer_t *) {", "void process_wifi_state(lv_timer_t *) {",
                  "void process_wifi_scan(lv_timer_t *) {", "void process_wifi_survey(lv_timer_t *) {",
                  "void process_wifi_audit(lv_timer_t *) {", "void process_terminal_output(lv_timer_t *) {",
                  "void process_ssh_events(lv_timer_t *) {", "void process_ota_confirmation(lv_timer_t *) {"):
        body = function_body(source, entry)
        require("ui_ingress_open()" in body,
                f"A0: {entry} must close its ingress when init failed")
    # Worker callbacks that touch LVGL/partial views are async ingress too.
    for entry in ("void on_completion_result(cyberdeck_completion_worker::result &completed",
                  "void on_cat_result(const char *output"):
        body = function_body(source, entry)
        require("ui_ingress_open()" in body,
                f"A0: {entry} must reject a late worker callback after init failure")
    require("if (!ui_ingress_open())" in function_body(source, "void on_keyboard_event(const char *text"),
            "A0: keyboard ingress must return before touching partial views")
    app_main = (ROOT / "main/app_main.cpp").read_text(encoding="utf-8")
    init_err = app_main[app_main.index("err = cyberdeck_ui_init();"):]
    init_err = init_err[:init_err.index("screenshot_server_set_display_port")]
    require("bsp_display_unlock();" in init_err and init_err.count("bsp_display_unlock();") == 1,
            "A0-13: app_main must unlock exactly once on the ui_init error path")
    require("return;" in init_err and "ESP_ERROR_CHECK(err)" not in init_err,
            "A0-13: app_main must return without ESP_ERROR_CHECK/reset on ui_init failure")
    require("imu_reader_stop();" not in init_err,
            "A0: imu_reader_stop calls iot_sensor_stop/delete (waits) and must NOT run "
            "under the display lock; split/timer-only under lock and sensor stop after unlock")
    stop_helper = function_body(app_main, "static void stop_sensor_after_ui_failure(void) {")
    imu = (ROOT / "components/cyberdeck/src/platform/sensors/imu_reader.cpp").read_text(encoding="utf-8")
    imu_stop = function_body(imu, 'extern "C" void imu_reader_stop(void)')
    require("imu_reader_stop();" not in stop_helper or "lv_timer_del" not in imu_stop,
            "A0: the post-unlock sensor helper must not call imu_reader_stop while it still "
            "calls lv_timer_del (LVGL requires the display lock); split the sensor stop")
    gate = (ROOT / "components/cyberdeck/src/apps/portal/cyberdeck_portal_click_gate.cpp").read_text(encoding="utf-8")
    arm_body = function_body(gate, "gate::arm_result gate::arm(")
    require("try_lock" in arm_body or "try_to_lock" in arm_body,
            "A0: close_admission uses gate.arm(0) under the display lock; the gate mutex "
            "acquisition must be non-blocking (try_lock/try_to_lock), never lock_guard")
    resume_body = function_body(gate, "gate::resume_result gate::resume(")
    require("fenced_" in resume_body,
            "A0: a fenced click gate must not be rearmed by a later serial resume")
    require("cyberdeck_ui_deinit(" not in app_main,
            "A0-15: cyberdeck_ui_deinit stays without a caller")
    click_close = ("pause_for_serial_stop(0", "quiesce_for_shutdown(0", "s_ui_click_ingress_closed")
    require(any(marker in helper for marker in click_close),
            "A0: synthetic click/touch admission must close sticky without wait in ui_init_failed")
    require("close_admission_nowait()" in helper,
            "A0: ui_init_failed must use the nowait fence helper, not the blocking arm path")
    injector = (ROOT / "components/cyberdeck/src/platform/display/cyberdeck_serial_click_injector.cpp").read_text(encoding="utf-8")
    close_nowait = function_body(injector, "void close_admission_nowait() {")
    require("fence_nowait()" in close_nowait and "arm(" not in close_nowait,
            "A0: close_admission_nowait must only publish the sticky atomic fence and never take the gate mutex")
    # Synthetic in-flight delivery is not A0-reachable: the serial bridge is the
    # only producer of synthetic clicks (ui.click/ui.tap -> click_at ->
    # schedule_click), and app_main returns on a ui_init failure BEFORE
    # cyberdeck_system_apps_start(), which is the only path that starts that
    # bridge. Therefore no synthetic click can be scheduled or in flight when
    # the fence is published. A post-fence recheck in send_clicked_async would
    # be defense-in-depth for a future early bridge start, classified A1, not
    # an A0 requirement.
    require("click_at(" in injector,
            "A0: synthetic click entry must stay in the injector (click_at)")
    bridge = (ROOT / "components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp").read_text(encoding="utf-8")
    require("click_at(" in bridge,
            "A0: the serial bridge must be the synthetic click producer (ui.click/ui.tap)")
    ports = (ROOT / "components/cyberdeck/src/apps/system/cyberdeck_service_ports.cpp").read_text(encoding="utf-8")
    require("bridge_start()" in ports,
            "A0: the serial bridge must start through the service port")
    ui_init_at = app_main.index("err = cyberdeck_ui_init();")
    services_at = app_main.index("cyberdeck_system_apps_start();")
    require(ui_init_at < services_at,
            "A0: cyberdeck_ui_init must run before services start")
    ui_failure = app_main[ui_init_at:services_at]
    require("return;" in ui_failure,
            "A0: the ui_init failure path must return before cyberdeck_system_apps_start, "
            "so the serial bridge (only synthetic click producer) never starts")
    # Physical touch handlers must also stop after a partial init; normal UI
    # (ui_ingress_open true) remains unchanged.
    for entry in ("void focused(lv_event_t *event)", "void virtual_keyboard_changed(lv_event_t *event)",
                  "void terminal_insert(lv_event_t *event)", "void terminal_changed(lv_event_t *)",
                  "void terminal_key(lv_event_t *event)"):
        body = function_body(source, entry)
        require("ui_ingress_open()" in body,
                f"A0: physical touch handler {entry} must reject after init failure")
    # The header music action is wired before later init failures (12-timer
    # creation and terminal/editor creation). After a failure the header stays
    # visible, so a physical tap reaches music_indicator_action; it must not
    # execute a command against the preserved partial UI.
    music_action = function_body(source, "void music_indicator_action(void *) {")
    require("ui_ingress_open()" in music_action,
            "A0: the header music action is registered before later init failures and can be "
            "tapped physically on the preserved partial UI; it must reject on ui_ingress_open")
    require(music_action.index("ui_ingress_open()") < music_action.index("portal_input_allowed(")
            < music_action.index('execute_line("music")'),
            "A0: the header music guard must precede the portal check and execute_line")
    # terminal_geometry_changed is a LV_EVENT_SIZE_CHANGED callback on the
    # preserved terminal surface; it must stay a pure repaint through the
    # null-first render_terminal, and s_terminal is only assigned after the last
    # fail-closed exit, so a late size event on a partial surface cannot touch UI.
    geometry = function_body(source, "void terminal_geometry_changed(lv_event_t *) {")
    require("render_terminal();" in geometry and "s_" not in geometry,
            "A0: terminal_geometry_changed must only repaint through render_terminal")
    render = function_body(source, "void render_terminal() {")
    require(render.lstrip().startswith("if (!s_terminal)"),
            "A0: render_terminal must reject before touching UI when s_terminal is null")
    terminal_assign = init.index("s_terminal = s_terminal_view.textarea();")
    require(init.rfind("return ui_init_failed(") < terminal_assign,
            "A0: s_terminal must be assigned only after the last fail-closed exit, so a "
            "size-changed geometry callback on a partial surface cannot touch UI")
    terminal_view = (ROOT / "components/cyberdeck/src/platform/display/cyberdeck_terminal_view.cpp").read_text(encoding="utf-8")
    require("lv_obj_add_event_cb(s_surface, geometry_changed_cb, LV_EVENT_SIZE_CHANGED" in terminal_view,
            "A0: terminal geometry ingress must stay the LV_EVENT_SIZE_CHANGED surface callback")
    imu_start = function_body(imu, 'extern "C" esp_err_t imu_reader_start(')
    require("imu_reader_stop();" not in imu_start,
            "A0: imu_reader_start failure path runs under display lock and must not call the "
            "compatibility imu_reader_stop (sensor stop can wait); use the LVGL-only phase")
    require("imu_reader_stop_lvgl();" in imu_start,
            "A0: imu_reader_start failure path must still delete its LVGL timer via the "
            "LVGL-only phase")
    imu_error = app_main[app_main.index("err = imu_reader_start(display);"):]
    imu_error = imu_error.split("err = cyberdeck_ui_init();", 1)[0]
    require(imu_error.count("bsp_display_unlock()") == 1,
            "A0: the imu_reader_start error path must unlock the display exactly once")
    require("imu_reader_stop_sensor();" in imu_error and "imu_reader_stop();" not in imu_error,
            "A0: the imu_reader_start error path must stop only the sensor phase after unlock, "
            "never the LVGL phase or the compatibility stop")
    require("ESP_ERROR_CHECK(err);" in imu_error,
            "A0: the imu_reader_start reset is deliberately preserved (outside the ui_init "
            "no-reset exception) and must not change silently")
    require("cyberdeck_ui_deinit(" not in source.split("extern \"C\" void cyberdeck_ui_deinit", 1)[0],
            "A0-15: no init/failure path may call cyberdeck_ui_deinit")
    require(cleanup.index("begin_teardown(s_shell_view_context)")
            < cleanup.index("window_manager.deinit()"),
            "cleanup must tear the shell surface down before releasing the "
            "composed root, so the root phases unwind it")

    print("PASS: UI partial-allocation cleanup and keyboard-dispatch contract")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (AssertionError, OSError, ValueError) as error:
        print(f"FAIL: {error}")
        raise SystemExit(1)
