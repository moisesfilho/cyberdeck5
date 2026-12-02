#!/usr/bin/env python3
"""Structural lifecycle contract for the Screenshot service."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[3]
SERVER = ROOT / "components/cyberdeck/src/apps/screenshot/screenshot_server.cpp"
HEADER = ROOT / "components/cyberdeck/include/apps/screenshot/screenshot_server.h"
WIFI = ROOT / "components/cyberdeck/src/apps/wifi/wifi_mgr.cpp"
WIFI_HEADER = ROOT / "components/cyberdeck/include/apps/wifi/wifi_mgr.h"
APPS = ROOT / "components/cyberdeck/src/apps/system/cyberdeck_system_apps.cpp"
UI = ROOT / "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp"
BRIDGE = ROOT / "components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp"
CONTROL_SERVER = ROOT / "components/cyberdeck/src/apps/control/cyberdeck_control_server.cpp"
RUNTIME = ROOT / "components/cyberdeck/src/apps/runtime/cyberdeck_app_runtime.cpp"


def main() -> int:
    server = SERVER.read_text(encoding="utf-8")
    header = HEADER.read_text(encoding="utf-8")
    wifi = WIFI.read_text(encoding="utf-8")
    wifi_header = WIFI_HEADER.read_text(encoding="utf-8")
    apps = APPS.read_text(encoding="utf-8")
    ui = UI.read_text(encoding="utf-8")
    bridge = BRIDGE.read_text(encoding="utf-8")
    control_server = CONTROL_SERVER.read_text(encoding="utf-8")
    runtime = RUNTIME.read_text(encoding="utf-8")
    failures = []

    for symbol in ("s_control_queue", "s_task", "s_ready", "s_quiesced"):
        if symbol not in server:
            failures.append(f"missing Screenshot lifecycle resource {symbol}")
    for symbol in ("screenshot_server_start", "screenshot_server_stop"):
        if symbol not in header or symbol not in server:
            failures.append(f"missing public API {symbol}")
    if "xQueueCreate(k_control_queue_depth" not in server:
        failures.append("Screenshot control queue must be bounded")
    if "k_screenshot_control_queue_depth = 8" not in apps:
        failures.append("Screenshot manifest queue must match the controller queue")
    if "k_screenshot_task_stack_bytes = 6144" not in apps:
        failures.append("Screenshot manifest stack must match the controller task")
    if "xSemaphoreTake(s_ready" not in server:
        failures.append("Screenshot start must wait for task readiness")
    if "xSemaphoreTake(s_quiesced" not in server:
        failures.append("Screenshot stop must join through quiescence")
    if "vTaskDelete(NULL)" not in server or "s_task.store(NULL" not in server:
        failures.append("task must clear its handle before self-delete")
    if "s_quarantined.store(true, std::memory_order_release)" not in server:
        failures.append("timeout must quarantine resources")
    callback_body = server.split("void screenshot_server_wifi_state", 1)[-1].split("\n}", 1)[0]
    if "start_server()" in callback_body or "stop_server()" in callback_body:
        failures.append("Wi-Fi callback must not start/stop HTTPD")
    if "wifi_mgr_remove_state_callback" not in wifi_header or "wifi_mgr_remove_state_callback" not in wifi:
        failures.append("Wi-Fi listener removal API is missing")
    if "xSemaphoreTake(s_state_listener_mutex" not in wifi:
        failures.append("Wi-Fi listener invocation must be synchronized")
    if "stop_screenshot" not in apps or "screenshot_server_stop(1000)" not in apps:
        failures.append("system apps must wire Screenshot stop")
    if "start_screenshot, stop_screenshot, true" not in apps:
        failures.append("Screenshot lifecycle must be idempotent")

    # ---- normal HTTP admission fence (portal handoff, fail-closed) ----
    for symbol in ("screenshot_server_close_normal_admission",
                   "screenshot_server_normal_admission_closed",
                   "screenshot_server_reopen_normal_admission"):
        if symbol not in header or symbol not in server:
            failures.append(f"missing internal admission-fence API {symbol}")
    if "std::atomic<bool> s_normal_admission_closed{false};" not in server:
        failures.append("admission fence must be an atomic flag")
    reopen_body = server.split("esp_err_t screenshot_server_reopen_normal_admission(void)", 1)[-1].split("\n}", 1)[0]
    if server.count("s_normal_admission_closed.store(false") != 1 or \
            "s_normal_admission_closed.store(false" not in reopen_body:
        failures.append("only verified restoration may lift the normal HTTP fence")
    for guard in ("global_normal_access_ready()", "s_portal_http_stop_verified.load",
                  "s_task.load", "s_server == NULL",
                  "s_quarantined.load", "s_stop_failed.load", "s_normal_admission_closed.load"):
        if guard not in reopen_body:
            failures.append(f"reopen must verify {guard}")
    if "xSemaphoreTake(s_request_mutex" not in reopen_body or \
            reopen_body.find("xSemaphoreTake(s_request_mutex") > \
            reopen_body.find("s_normal_admission_closed.store(false"):
        failures.append("reopen must serialize with the listener and fence")

    start_server_body = server.split("static esp_err_t start_server(void)", 1)[-1].split("\n}", 1)[0]
    fence_check = start_server_body.find("s_normal_admission_closed.load")
    existing_server_check = start_server_body.find("if (s_server != NULL)")
    if fence_check < 0 or existing_server_check < 0 or fence_check > existing_server_check:
        failures.append("start_server must refuse the fence before reusing an existing server")

    public_start_body = server.split("esp_err_t screenshot_server_start(void)", 1)[-1].split("\n}", 1)[0]
    if "s_normal_admission_closed.load" not in public_start_body:
        failures.append("screenshot_server_start must refuse after the fence")
    if public_start_body.find("s_normal_admission_closed.load") > public_start_body.find("screenshot_server_init()"):
        failures.append("start must check the fence before initializing resources")
    if "xSemaphoreTake(s_quiesced, pdMS_TO_TICKS(1000))" not in public_start_body:
        failures.append("an in-flight start refused by the fence must join its worker")

    wifi_body = server.split("void screenshot_server_wifi_state", 1)[-1].split("\n}", 1)[0]
    if "s_normal_admission_closed.load" not in wifi_body:
        failures.append("Wi-Fi callback must drop snapshots after the fence")
    if "start_server()" in wifi_body or "stop_server()" in wifi_body:
        failures.append("Wi-Fi callback must not start/stop HTTPD even after the fence")

    control_task = server.split("static void screenshot_control_task", 1)[-1].split("\n}", 1)[0]
    if "xSemaphoreTake(s_request_mutex" not in control_task or "start_server()" not in control_task:
        failures.append("control task must serialize start with the fence/stop mutex")
    if control_task.find("xSemaphoreTake(s_request_mutex") > control_task.find("start_server()"):
        failures.append("control task must take the mutex before start_server()")
    if "s_stop_requested.load" not in control_task:
        failures.append("control task must re-check stop_requested even when the wake queue is full")

    close_body = server.split("esp_err_t screenshot_server_close_normal_admission(void)", 1)[-1].split("\n}", 1)[0]
    store = close_body.find("s_normal_admission_closed.store(true")
    stop = close_body.find("stop_server()")
    if store < 0 or stop < 0 or store > stop:
        failures.append("fence must be published before stopping the listener")
    if "s_stop_failed.load" not in close_body or "s_server == NULL" not in close_body:
        failures.append("close admission must report stop failure and verify listener absence")
    if "s_quarantined" not in close_body:
        failures.append("close admission must refuse a quarantined service")

    stop_body = server.split("esp_err_t screenshot_server_stop(uint32_t timeout_ms)", 1)[-1].split("\n}", 1)[0]
    if "s_portal_http_stop_verified.store(true" not in stop_body or \
            "control_result == ESP_OK" not in stop_body:
        failures.append("phase 2 may be acknowledged only after a verified control stop")
    if "s_portal_http_stop_verified.store(false" not in close_body:
        failures.append("each phase 1 must invalidate the previous phase 2 ACK")
    if "s_server != NULL" not in stop_body or "s_stop_failed.load" not in stop_body:
        failures.append("stop must verify listener absence or report failure")
    if "s_task.load(std::memory_order_acquire) != NULL" not in stop_body:
        failures.append("stop must verify worker absence")
    server_stop_body = stop_body
    stop_signal = stop_body.find("s_stop_requested.store(true")
    queue_send = stop_body.find("xQueueSend(s_control_queue")
    if stop_signal < 0 or queue_send < 0 or stop_signal > queue_send:
        failures.append("stop must set stop_requested before the best-effort queue wake")

    if "screenshot_server_start()" not in apps:
        failures.append("normal service app must call screenshot_server_start (fence-gated)")
    if "screenshot_server_close_normal_admission" in apps:
        failures.append("app lifecycle must not bypass the fence through the internal close API")

    # ---- sticky/atomic audit and start-before-side-effect gates ----
    for bad in ("s_quarantined =", "s_stop_failed =", "s_quarantined == true", "s_stop_failed == true"):
        if bad in server:
            failures.append(f"atomic flag must not use plain assignment/read: {bad}")
    control_start = public_start_body.find("cyberdeck_control::start")
    fence_start = public_start_body.find("s_normal_admission_closed.load")
    if control_start < 0 or fence_start < 0 or fence_start > control_start:
        failures.append("start must check the fence before starting the control channel")
    if "httpd_register_uri_handler" not in start_server_body or "httpd_stop(s_server)" not in start_server_body:
        failures.append("partial route registration must stop the server")
    if "s_stop_failed.store(true" not in start_server_body:
        failures.append("a failed partial-registration stop must set the sticky flag")

    # The fence setter must not be reachable from any remote/local surface.
    for name, source in (("UI", ui), ("serial bridge", bridge), ("control server", control_server)):
        if "screenshot_server_close_normal_admission" in source or \
                "screenshot_server_reopen_normal_admission" in source:
            failures.append(f"{name} must not control the admission fence")
    handler_block = server.split("const httpd_uri_t uris[]", 1)[-1].split("};", 1)[0]
    if "close_normal_admission" in handler_block:
        failures.append("no HTTP route may set the admission fence")
    # Normal routes stay intact before the fence.
    if server.count("{.uri =") != 8:
        failures.append("the eight normal HTTP routes must be preserved")
    for route in ("/screenshot", "/events.txt", "/battery", "/usb/audio", "/control/challenge",
                  "/control/type", "/control/terminal", "/control/upload"):
        if route not in handler_block:
            failures.append(f"missing normal route {route}")
    if "portal" in server.lower() and "portal handoff" not in server:
        failures.append("this slice must not start a portal listener")

    # ---- sticky stop_failed and thread-safe quarantine ----
    if "std::atomic<bool> s_quarantined{false};" not in server:
        failures.append("quarantine must be a std::atomic<bool>")
    if "static bool s_quarantined" in server:
        failures.append("quarantine must not remain a plain bool")
    if "s_quarantined = true" in server:
        failures.append("quarantine writes must use the atomic store")
    if "s_quarantined.store(true, std::memory_order_release)" not in server:
        failures.append("quarantine store must be release-ordered")
    if "s_quarantined.load(std::memory_order_acquire)" not in server:
        failures.append("quarantine reads must be acquire-ordered")

    init_body = server.split("esp_err_t screenshot_server_init(void)", 1)[-1].split("\n}", 1)[0]
    if "s_stop_failed.load" not in init_body:
        failures.append("init must fail closed on the sticky stop failure")
    if init_body.find("s_stop_failed.load") > init_body.find("s_quarantined.load"):
        failures.append("init must check the sticky stop failure before quarantine")
    if init_body.find("s_stop_failed.load") > init_body.find("xSemaphoreCreateMutex"):
        failures.append("init must check the sticky stop failure before creating resources")

    if public_start_body.find("s_stop_failed.load") < 0:
        failures.append("screenshot_server_start must fail closed on sticky stop failure")
    if public_start_body.find("s_stop_failed.load") > public_start_body.find("screenshot_server_init()"):
        failures.append("start must check the sticky stop failure before init")

    if start_server_body.find("s_stop_failed.load") < 0:
        failures.append("start_server must refuse a sticky stop failure")
    if start_server_body.find("s_stop_failed.load") > start_server_body.find("s_normal_admission_closed.load"):
        failures.append("start_server must check sticky failure before the fence")

    # close_normal_admission is phase 1; stop must be documented as mandatory.
    if "screenshot_server_stop" not in header or "PHASE 2" not in header:
        failures.append("header must document the mandatory phase-2 stop after the fence")

    # ---- R3: owner ACK bounded do slot de listener no stop do screenshot ----
    # NEG-SCREENSHOT-ACK-01..12 / TEST-SCREENSHOT-ACK-01..12 (caller exato:
    # `stop_screenshot` em cyberdeck_system_apps.cpp; o servidor nao muda).
    stop_marker = "bool stop_screenshot() {"
    if stop_marker not in apps:
        failures.append("stop_screenshot must exist")
        stop_body = ""
    else:
        stop_body = apps[apps.index(stop_marker):].split("\n}", 1)[0]
    remove_call = "wifi_mgr_remove_state_callback_bounded(screenshot_server_wifi_state, nullptr,"
    if stop_body:
        if remove_call not in stop_body:
            failures.append("stop_screenshot must use the bounded owner removal (NEG-01/02/03)")
        if "screenshot_server_stop(" not in stop_body:
            failures.append("stop_screenshot must stop the server after the ACK (NEG-01/04/12)")
        elif remove_call in stop_body and stop_body.index("screenshot_server_stop(") < stop_body.index(remove_call):
            failures.append("the server stop must run only AFTER the listener ACK (NEG-06)")
        # NEG-06: sem ACK nenhum recurso do servidor/HTTP/ctx pode ser liberado.
        for forbidden in ("httpd_stop", "xTaskDelete", "vQueueDelete", "vSemaphoreDelete",
                          "s_capture =", "s_release =", "s_display_context =", "esp_restart"):
            if forbidden in stop_body:
                failures.append(f"stop_screenshot must not release/restart via {forbidden!r} (NEG-06/11)")
        # NEG-07: UM deadline monotonic; saldo zero nunca chama o server stop.
        if "esp_timer_get_time()" not in stop_body:
            failures.append("stop_screenshot must use a monotonic shared deadline (NEG-07)")
        if "remaining_ms()" not in stop_body:
            failures.append("stop_screenshot must derive the remaining budget from that deadline")
        if "remove_ms == 0" not in stop_body or "server_ms == 0" not in stop_body:
            failures.append("zero balance must return without calling the server stop (NEG-07)")
        elif remove_call in stop_body and stop_body.index("remove_ms == 0") > stop_body.index(remove_call):
            failures.append("the zero-balance guard must precede the removal")
        # NEG-01/03: so ESP_OK autoriza; absent ja e OK no bounded (sem NOT_FOUND).
        if "!= ESP_OK" not in stop_body:
            failures.append("only ESP_OK may authorize the server stop (NEG-01/03)")
        if "ESP_ERR_NOT_FOUND" in stop_body:
            failures.append("absent is already OK in the bounded API; no NOT_FOUND special-case (NEG-04)")
        # Orcamento unico: o remove e o server stop usam os saldos derivados
        # do MESMO deadline; nenhum literal/fresh timeout.
        exact_remove = ("wifi_mgr_remove_state_callback_bounded("
                        "screenshot_server_wifi_state, nullptr, remove_ms)")
        if exact_remove not in stop_body:
            failures.append("the bounded removal must consume remove_ms from the shared deadline (NEG-07)")
        if "server_ms = remaining_ms()" not in stop_body:
            failures.append("the server stop budget must be re-derived after the removal (NEG-07)")
        elif exact_remove in stop_body and stop_body.index("server_ms = remaining_ms()") < stop_body.index(exact_remove):
            failures.append("server_ms must be derived AFTER the removal ACK (NEG-07)")
        if "screenshot_server_stop(server_ms)" not in stop_body:
            failures.append("the server stop must consume the shared remaining budget (NEG-07)")
        elif stop_body.index("screenshot_server_stop(server_ms)") < stop_body.index("if (server_ms == 0)"):
            failures.append("the server stop must be gated by the post-removal zero-balance check (NEG-07)")
        # NEG-06: a falha do remove nao pode chamar o server stop.
        fail_at = stop_body.find("if (wifi_mgr_remove_state_callback_bounded")
        if fail_at >= 0:
            fail_end = stop_body.find("return false;", fail_at)
            if fail_end < 0:
                failures.append("remove failure must return false before any server stop (NEG-06)")
            else:
                fail_slice = stop_body[fail_at:fail_end]
                if "screenshot_server_stop(" in fail_slice:
                    failures.append("remove failure must not call screenshot_server_stop (NEG-06)")
        # NEG-07: o saldo zero pos-ACK tambem nao pode chamar o server stop.
        zero_at = stop_body.find("if (server_ms == 0)")
        if zero_at >= 0:
            zero_end = stop_body.find("return false;", zero_at)
            if zero_end < 0:
                failures.append("zero post-removal balance must return false (NEG-07)")
            elif "screenshot_server_stop(" in stop_body[zero_at:zero_end]:
                failures.append("zero post-removal balance must not call the server stop (NEG-07)")
        # O remove NAO pode ser o legado sem deadline.
        if "wifi_mgr_remove_state_callback(screenshot_server_wifi_state" in stop_body:
            failures.append("stop_screenshot must not use the unbounded legacy removal")
    if "k_screenshot_lifecycle_timeout_ms = 1000" not in apps:
        failures.append("the screenshot stop budget must be one named constant (NEG-07)")
    # NEG-08: normal start adds exactly one listener after the server; add
    # failure rolls the server back; the server's early task check prevents a
    # second control task.
    start_ss_marker = "bool start_screenshot() {"
    if start_ss_marker in apps:
        start_ss = apps[apps.index(start_ss_marker):].split("\n}", 1)[0]
        if "screenshot_server_start()" not in start_ss or                 "wifi_mgr_add_state_callback(screenshot_server_wifi_state, nullptr)" not in start_ss:
            failures.append("start_screenshot must start the server and register exactly one listener (NEG-08)")
        elif start_ss.count("wifi_mgr_add_state_callback(screenshot_server_wifi_state, nullptr)") != 1:
            failures.append("start_screenshot must not register a duplicate listener (NEG-08)")
        elif start_ss.index("screenshot_server_start()") > start_ss.index(
                "wifi_mgr_add_state_callback(screenshot_server_wifi_state, nullptr)"):
            failures.append("the server must exist before the listener is registered (NEG-08)")
        if "screenshot_server_stop(1000)" not in start_ss:
            failures.append("add failure must roll back the just-started server (NEG-08)")
    else:
        failures.append("start_screenshot must exist (NEG-08)")
    if "if (s_task.load(std::memory_order_acquire) != NULL) return ESP_OK;" not in public_start_body:
        failures.append("screenshot_server_start must not create a second control task (NEG-08)")
    # NEG-09: normal WiFi stop/start must not remove/re-register the screenshot
    # slot; only stop_screenshot owns that removal.
    for wifi_fn, forbidden in (("bool start_wifi() {", "wifi_mgr_add_state_callback"),
                               ("bool stop_wifi() {", "wifi_mgr_remove_state_callback")):
        if wifi_fn in apps:
            body = apps[apps.index(wifi_fn):].split("\n}", 1)[0]
            if forbidden in body or "screenshot_server_wifi_state" in body:
                failures.append(f"{wifi_fn} must preserve the screenshot subscriber (NEG-09)")
        else:
            failures.append(f"missing normal WiFi lifecycle hook {wifi_fn} (NEG-09)")
    # NEG-12: the already-idle server stop path verifies a null task/listener.
    if "if (s_task.load(std::memory_order_acquire) == NULL)" not in server_stop_body:
        failures.append("idle server stop must handle a null control task (NEG-12)")
    if "s_server != NULL" not in server_stop_body or "s_stop_failed.load" not in server_stop_body:
        failures.append("idle server stop must verify the listener is absent/failed (NEG-12)")
    # NEG-11: propagacao do caller - false mantem running/grants e retry.
    service_stop = "bool stop() override {"
    if service_stop in apps:
        service_body = apps[apps.index(service_stop):].split("\n    }", 1)[0]
        if "if (stop_ == nullptr || !stop_())" not in service_body or "return false;" not in service_body:
            failures.append("service_application::stop must propagate the hook failure (NEG-11)")
        elif service_body.index("running_ = false;") < service_body.index("return false;"):
            failures.append("running_ must only be cleared after the stop hook succeeds (NEG-11)")
    else:
        failures.append("service_application::stop must exist (NEG-11)")
    if "const bool stopped = applications_[index]->teardown() && !applications_[index]->running();" not in runtime:
        failures.append("runtime stop must require teardown success and !running (NEG-11)")
    if "if (!stopped)" not in runtime:
        failures.append("runtime must keep the app running/grants when the stop hook fails (NEG-11)")
    runtime_fail_at = runtime.find("if (!stopped)")
    registered_at = runtime.find("states_[index] = app_state::registered;")
    if runtime_fail_at >= 0 and registered_at >= 0 and registered_at < runtime_fail_at:
        failures.append("the registered transition must happen only after a successful stop (NEG-11)")
    if "!stop_index(index)" not in runtime:
        failures.append("stop_application must return false when stop_index fails (NEG-11)")

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}")
        return 1
    print("PASS: Screenshot lifecycle contract")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
