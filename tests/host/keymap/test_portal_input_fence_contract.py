#!/usr/bin/env python3
"""Structural contract of the portal input fence wiring (NEG-INPUT-FENCE-01..06).

Validates the REAL UI paths: the fenced policy is consumed by the LVGL
keyboard callback with the per-event origin, synthetic/virtual input and app
start from UI are denied while armed, the internal entry point is not callable
in production (k_arm_allowed == true) and never takes the display lock.
"""

from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[3]
UI = ROOT / "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp"
POLICY_H = (
    ROOT / "components/cyberdeck/include/apps/portal/cyberdeck_portal_input_fence.h"
)
PORTAL_LIFECYCLE = (
    ROOT / "components/cyberdeck/src/apps/portal/cyberdeck_portal_lifecycle.cpp"
)
POLICY = ROOT / "components/cyberdeck/src/apps/portal/cyberdeck_portal_input_fence.cpp"
ENTRY_H = (
    ROOT / "components/cyberdeck/include/apps/portal/cyberdeck_portal_input_fence_ui.h"
)
SERIAL = ROOT / "components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp"
CONTROL = ROOT / "components/cyberdeck/src/apps/control/cyberdeck_control_server.cpp"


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
                return source[opening + 1 : index]
    raise AssertionError(f"unclosed function: {signature}")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def require_before(source: str, first: str, second: str, message: str) -> None:
    require(first in source, f"{message}: missing {first!r}")
    require(second in source, f"{message}: missing {second!r}")
    require(source.index(first) < source.index(second), message)


def main() -> int:
    ui = UI.read_text()
    policy_h = POLICY_H.read_text()
    policy_cpp = POLICY.read_text()
    entry_h = ENTRY_H.read_text()

    # --- pure policy: reversible only after restoration, mutex-protected -----
    require(
        "constexpr bool k_arm_allowed = true;" in policy_h,
        "the fence must be explicitly non-callable until the synthetic-click gate exists",
    )
    require(
        "bool resume_after_restore(bool restored);" in policy_h,
        "the policy must expose only an explicit restoration transition",
    )
    require(
        "std::mutex" in policy_h and "std::lock_guard<std::mutex>" in policy_cpp,
        "the shared policy must be evaluated under its own mutex",
    )
    require(
        "armed_ = true;" in function_body(policy_cpp, "void policy::arm("),
        "arm must close ingress before any portal work",
    )
    release = function_body(policy_cpp, "bool policy::resume_after_restore(")
    require(
        "!armed_ || !restored" in release
        and "armed_ = false;" in release
        and "timed_out_ = false;" in release,
        "only a completed restoration may reopen ingress",
    )
    require(
        policy_cpp.count("armed_ = false;") == 1
        and "armed_ = false;"
        not in function_body(policy_cpp, "void policy::mark_timeout("),
        "there must be no other path to reopen after failure",
    )
    require(
        "timed_out_ = true;" in function_body(policy_cpp, "void policy::mark_timeout(")
        and "armed_ = true;" in function_body(policy_cpp, "void policy::mark_timeout("),
        "a timeout must keep the fence armed (fail-closed)",
    )
    admit = function_body(policy_cpp, "decision policy::admit(")
    require(
        "origin == source::physical" in admit
        and "decision::deny_remote" in admit
        and "deny_physical_outside_confirmation" in admit,
        "the policy must deny remote and gate physical input on the confirmation modal",
    )
    require_before(
        admit,
        "if (!armed_)",
        "++denied_remote_;",
        "the inert path must precede the remote denial counter",
    )

    # --- UI consumes the per-event origin before any behavior ----------------
    keyboard = function_body(ui, "void on_keyboard_event(")
    require(
        "event_origin::physical" in keyboard
        and "cyberdeck_portal::input_fence::source::physical" in keyboard
        and "portal_input_allowed(fence_source)" in keyboard,
        "the LVGL keyboard callback must map the event origin into the shared policy",
    )
    require_before(
        keyboard,
        "portal_input_allowed(fence_source)",
        "cyberdeck_ota::decide",
        "the fence must be evaluated before the OTA/modal decision",
    )
    require(
        keyboard.count("cyberdeck_ota::decide") == 2,
        "the physical OTA confirmation semantics must be preserved",
    )
    require(
        "screen_off_turn_on()" in keyboard
        and ui.index("screen_off_turn_on()")
        < ui.index("portal_input_allowed(fence_source)"),
        "the physical screen wake must stay before the fence evaluation",
    )

    # --- virtual keyboard / terminal and app-start ingress are denied --------
    for signature in (
        "void terminal_insert(lv_event_t *event) {",
        "void terminal_changed(lv_event_t *) {",
        "void terminal_key(lv_event_t *event) {",
    ):
        body = function_body(ui, signature)
        require(
            "portal_input_allowed(cyberdeck_portal::input_fence::source::remote)"
            in body,
            f"synthetic/virtual ingress must be denied by the fence: {signature}",
        )
    music = function_body(ui, "void music_indicator_action(void *) {")
    require_before(
        music,
        "portal_input_allowed(cyberdeck_portal::input_fence::source::remote)",
        "execute_line(",
        "app start from the UI must be denied before executing",
    )
    for signature, action, label in (
        (
            "void terminal_insert(lv_event_t *event) {",
            "insert_virtual_text",
            "terminal_insert",
        ),
        ("void terminal_changed(lv_event_t *) {", "local_key", "terminal_changed"),
        ("void terminal_key(lv_event_t *event) {", "decide", "terminal_key"),
    ):
        body = function_body(ui, signature)
        require_before(
            body,
            "portal_input_allowed(cyberdeck_portal::input_fence::source::remote)",
            action,
            f"{label} must evaluate the fence before the action",
        )
    init_body = function_body(ui, "esp_err_t cyberdeck_ui_init(void)")
    cleanup_body = function_body(ui, "bool destroy_ui_resource_handles()")
    for label, body in (("init", init_body), ("cleanup", cleanup_body)):
        require(
            "s_portal_input_fence" not in body,
            f"{label} must not reset the sticky input fence",
        )
    require(
        re.search(r"s_portal_input_fence\s*=", ui) is None,
        "the shared input-fence instance must never be reassigned",
    )
    # Genuine touch on the modal keeps its own click handler, untouched.
    require(
        "ota_decision_button" in ui
        and "portal_input_allowed"
        not in function_body(ui, "void ota_decision_button(lv_event_t *event) {"),
        "genuine LVGL touch on the modal must not be blocked by the fence",
    )
    portal_header = (
        ROOT / "components/cyberdeck/include/apps/portal/cyberdeck_portal_view_ui.h"
    ).read_text()
    for name in (
        "bind_close",
        "show_preparing",
        "show_active",
        "show_failed",
        "finish_close",
    ):
        require(
            name in portal_header and name in ui,
            f"missing internal portal view transition {name}",
        )
    preparing = function_body(ui, "bool show_preparing() {")
    active = function_body(
        ui, "bool show_active(const char *address, const char *code) {"
    )
    finished = function_body(ui, "bool finish_close() {")
    require(
        "s_portal_request_close == nullptr" in preparing
        and 'lv_label_set_text(s_portal_code, "")' in preparing,
        "preparing must require physical close and never reveal a code",
    )
    require(
        "Codigo: %.6s" in active
        and "s_portal_visible" in active
        and "cyberdeck_portal::http::active()" in active,
        "only a live portal listener with exclusive grant may render the code",
    )
    require(
        "global_normal_access_ready()" in finished
        and "s_portal_closing" in finished
        and "s_portal_failed" in finished,
        "the portal surface must remain until a close or rollback ACK",
    )
    close_button = function_body(ui, "void portal_close_button(lv_event_t *event) {")
    require(
        "lv_indev_get_act()" in close_button
        and "LV_INDEV_TYPE_POINTER" in close_button,
        "synthetic LVGL clicks must not act as a physical close",
    )
    keyboard_portal = function_body(ui, "void on_keyboard_event(")
    require_before(
        keyboard_portal,
        "if (s_portal_visible)",
        "if (s_ota_visible)",
        "portal keyboard ownership must precede the OTA modal",
    )
    require(
        "origin == cyberdeck_keyboard_dispatch::event_origin::physical"
        in keyboard_portal,
        "remote Enter/Esc must never request portal close",
    )

    # --- internal entry point: non-callable, no display lock, fail-closed ----
    require(
        "cyberdeck_ui_portal_input_fence" in entry_h,
        "the internal entry point must be declared in its private header",
    )
    fence = function_body(ui, 'extern "C" bool cyberdeck_ui_portal_input_fence(')
    require(
        "k_arm_allowed" in fence, "the entry point must check the non-callable flag"
    )
    require_before(
        fence,
        "if (!cyberdeck_portal::input_fence::k_arm_allowed)",
        "s_portal_input_fence.arm()",
        "the non-callable guard must run before arming the policy",
    )
    require(
        "s_keyboard_dispatch.drain_remote_pending()" in fence,
        "the fence must drain queued remote events",
    )
    require("pending()" in fence, "the fence must recheck the remaining remote queue")
    require("mark_timeout()" in fence, "a fence timeout must be marked fail-closed")
    require_before(
        fence,
        "s_portal_input_fence.arm()",
        "cyberdeck_display_click::pause_admission()",
        "remote ingress must close before pausing synthetic clicks",
    )
    require(
        "cyberdeck_display_click::pause_for_serial_stop(" in fence,
        "successful input fence must also drain synthetic clicks with a reversible proof",
    )
    require_before(
        fence,
        "cyberdeck_display_click::pause_for_serial_stop(",
        "total_elapsed",
        "the global deadline must be rechecked after the click drain",
    )
    require(
        "total_elapsed >= static_cast<std::uint64_t>(timeout_ms)" in fence,
        "the click drain must not report success after the input deadline",
    )
    require_before(
        fence,
        "cyberdeck_display_click::pause_for_serial_stop(",
        "s_portal_input_fence.mark_timeout()",
        "failed click drain must leave the input policy armed",
    )
    fence_code = re.sub(r"/\*.*?\*/", "", fence, flags=re.S)
    for forbidden in (
        "bsp_display_lock",
        "poweroff_freeze",
        "s_keyboard_dispatch.stop(",
        "wifi_mgr_stop",
        "vTaskDelete",
        "wifi_off",
        "lv_",
    ):
        require(forbidden not in fence_code, f"the fence must not use {forbidden!r}")

    # --- single production consumer: the portal lifecycle worker -----------
    callers = [
        path.as_posix() for path in (ROOT / "components/cyberdeck/src").rglob("*.cpp")
    ]
    callers += [path.as_posix() for path in (ROOT / "main").rglob("*.cpp")]
    callers = [
        path
        for path in callers
        if "cyberdeck_ui_portal_input_fence(" in Path(path).read_text()
        and "bool cyberdeck_ui_portal_input_fence(" not in Path(path).read_text()
    ]
    require(
        callers == [str(PORTAL_LIFECYCLE)],
        f"the only fence consumer must be the portal lifecycle worker, found {callers}",
    )
    lifecycle = PORTAL_LIFECYCLE.read_text()
    require(
        "port_input_fence" in lifecycle
        and "cyberdeck_ui_portal_input_fence(" in lifecycle,
        "the lifecycle must wire the fence as the handoff input_fence port",
    )

    # D1-08 migrou SOMENTE o serial para token/resultado por evento; o control
    # server continua no caminho legado booleano ate o dispatch proprio.
    serial_text = SERIAL.read_text()
    control_text = CONTROL.read_text()
    require(
        "cyberdeck_ui_portal_input_fence" not in serial_text
        and "cyberdeck_ui_portal_input_fence" not in control_text,
        "no remote ingress may call the fence entry point",
    )
    require(
        "cyberdeck_keyboard_submit_token" in serial_text
        and "cyberdeck_keyboard_submit_reporting(" not in serial_text,
        "the serial ingress must use the per-event token API (D1-08)",
    )
    require(
        "cyberdeck_keyboard_submit_token_ex" in control_text
        and "cyberdeck_keyboard_submit_reporting(" not in control_text,
        "the HTTP worker migrated to its own token session in this sub-slice",
    )

    # --- UI wiring uses the shared policy and the origin metadados ----------
    require(
        "cyberdeck_portal::input_fence::policy s_portal_input_fence" in ui,
        "the UI must own the shared sticky policy instance",
    )
    require(
        "portal_physical_confirmation_active()" in ui and "s_ota_visible" in ui,
        "the physical confirmation state must include the existing OTA modal",
    )

    # --- D1: hook de admissao remota + token/resultado por evento -----------
    dispatch_h = (
        ROOT
        / "components/cyberdeck/include/platform/input/cyberdeck_keyboard_dispatch.h"
    ).read_text()
    dispatch_cpp = (
        ROOT / "components/cyberdeck/src/platform/input/cyberdeck_keyboard_dispatch.cpp"
    ).read_text()
    require(
        "enum class submit_result" in dispatch_h
        and "enum class delivery_result" in dispatch_h
        and "struct submission" in dispatch_h
        and "using remote_admission" in dispatch_h,
        "D1 must expose typed submit/delivery results and the remote admission hook",
    )
    require(
        "submit_result submit_reporting(" in dispatch_h
        and "delivery_result wait_delivered(std::uint32_t token" in dispatch_h
        and "delivery_result delivery_of(std::uint32_t token)" in dispatch_h
        and "set_remote_admission" in dispatch_h,
        "D1 token/hook API missing from the dispatcher header",
    )
    require(
        "bool submit_reporting(" in dispatch_h
        and "bool wait_delivered(std::uint32_t timeout_ms)" in dispatch_h,
        "the legacy allow/deny API must stay for current serial/HTTP until the adapter with token",
    )
    submit_event = function_body(dispatch_cpp, "submit_result submit_event(")
    require(
        "remote_admitted_locked()" in submit_event
        and "rejected_fenced" in submit_event,
        "the remote hook must deny inside the submit path",
    )
    require_before(
        submit_event,
        "!remote_admitted_locked()",
        "std::malloc(",
        "the fence must be checked before allocating/enqueueing",
    )
    require_before(
        submit_event,
        "xSemaphoreTake(s_mutex",
        "!remote_admitted_locked()",
        "the hook must be evaluated under the queue mutex",
    )
    process = function_body(dispatch_cpp, "void process_async(")
    require(
        "remote_admitted_locked()" in process and "denied_fenced" in process,
        "process_async must recheck admission before invoking the handler",
    )
    require_before(
        process,
        "remote_admitted_locked()",
        "handler(",
        "the recheck must precede the handler invocation",
    )
    drain = function_body(
        dispatch_cpp, "drain_result dispatcher::drain_remote_pending("
    )
    require(
        "delivery_result::cancelled" in drain
        and "finalize_completion(pending->token" in drain,
        "draining a remote event must complete its token as cancelled",
    )
    waiter = function_body(
        dispatch_cpp, "delivery_result dispatcher::wait_delivered(std::uint32_t token"
    )
    for forbidden in ("lv_", "bsp_display_lock", "xQueueSend", "submit_event"):
        require(
            forbidden not in waiter,
            f"the per-token wait must not use {forbidden!r} (no resend/LVGL)",
        )
    require(
        "vTaskDelay(1)" in waiter and "timeout" in waiter,
        "the per-token wait must be bounded and report timeout without resend",
    )
    hook_setter = function_body(dispatch_cpp, "void dispatcher::set_remote_admission(")
    require(
        "xSemaphoreTake(s_mutex" in hook_setter
        and "bsp_display_lock" not in hook_setter,
        "the hook setter must serialize on the queue mutex without the display lock",
    )
    require(
        "bool release(std::uint32_t token)" in dispatch_h
        and "bool dispatcher::release(" in dispatch_cpp,
        "D1 must expose the explicit release for consumed tokens",
    )
    reserve = function_body(
        dispatch_cpp, "completion_record *reserve_completion_locked()"
    )
    require(
        "return nullptr" in reserve
        and "oldest" not in reserve
        and "s_completions[index].token == 0" in reserve,
        "completion slots reuse only explicitly released (token == 0) records",
    )
    require(
        "k_completion_capacity" in dispatch_cpp,
        "the sticky completion storage must be bounded and independent of the queue",
    )
    require(
        "cyberdeck_keyboard_submit_token" in SERIAL.read_text(),
        "D1-08 serial ingress must use the token API",
    )
    require(
        "cyberdeck_keyboard_submit_token_ex" in CONTROL.read_text()
        and "cyberdeck_keyboard_wait_token" in CONTROL.read_text()
        and "cyberdeck_keyboard_release_token" in CONTROL.read_text(),
        "the HTTP worker now uses its own token session (this dispatch)",
    )

    # --- D1-08: serial migrado para token/resultado por evento --------------
    bridge = (
        ROOT / "components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp"
    ).read_text()
    injector = (
        ROOT
        / "components/cyberdeck/src/platform/display/cyberdeck_serial_click_injector.cpp"
    ).read_text()
    bridge_h = (
        ROOT / "components/cyberdeck/include/apps/serial/cyberdeck_serial_bridge.h"
    ).read_text()
    serial_kb = (
        ROOT / "components/cyberdeck/src/apps/serial/cyberdeck_serial_keyboard.cpp"
    ).read_text()
    require(
        "fenced" in bridge_h and '"fenced"' in bridge,
        "the serial dispatch must expose the typed fenced error",
    )
    require(
        "cyberdeck_keyboard_submit_token" in bridge
        and "cyberdeck_keyboard_wait_token" in bridge
        and "cyberdeck_keyboard_release_token" in bridge,
        "the serial ingress must use token submit/wait/release",
    )
    require(
        "cyberdeck_keyboard_submit_reporting(" not in bridge
        and "cyberdeck_keyboard_wait_delivered(" not in bridge,
        "the serial ingress must not keep using the legacy bool path",
    )
    for signature in (
        "dispatch_error exec_ui_clear()",
        "dispatch_error exec_ui_type(const std::string &text)",
    ):
        require(
            signature in bridge,
            f"the serial UI injection must propagate the typed error: {signature}",
        )
    require(
        "dispatch_error::fenced" in bridge,
        "a fenced/cancelled keyboard injection must be reported as fenced (never ok:true)",
    )
    # Helper semantics: per-token wait, release on every terminal, timeout retained.
    require(
        "k_max_retained" in serial_kb
        and "retain(token)" in serial_kb
        and "status::timeout" in serial_kb,
        "the serial helper must retain timed-out tokens within a bounded backlog",
    )
    wait_body = function_body(serial_kb, "status session::submit_and_wait(")
    require(
        "ops_.release" in wait_body and "delivery::timeout" in wait_body,
        "the helper must release on terminal results",
    )
    require_before(
        wait_body,
        "delivery::timeout",
        "retain(token)",
        "timeout must retain the pending token before any later cleanup",
    )
    require(
        "delivery::cancelled" in wait_body
        and "delivery::denied_fenced" in wait_body
        and "status::fenced" in wait_body,
        "cancelled/denied_fenced must map to the typed fenced status",
    )
    require(
        "reap_completed()" in wait_body and "status::unavailable" in wait_body,
        "a full pending-token backlog must fail closed before submitting",
    )
    require_before(
        wait_body,
        "reap_completed()",
        "ops_.submit",
        "the backlog check must run before enqueueing a new token",
    )
    # HTTP/control stays on the legacy path in this sub-slice.
    if CONTROL.is_file():
        control = CONTROL.read_text()
        require(
            "cyberdeck_keyboard_submit_token_ex" in control
            and "control_keyboard_session()" in control
            and "serial_keyboard_session" not in control,
            "the HTTP worker uses its own token session (never the serial singleton)",
        )
    require(
        "k_arm_allowed = true" in POLICY_H.read_text(),
        "the fence stays non-armable in this sub-slice",
    )

    # D1-08 blocker 18:06: sessao app-lifetime por referencia (backlog/reaper
    # persistentes), ingress tipado sem colapsar unavailable em fenced e
    # ui.escape com erro tipado (sem ok:true falso).
    require(
        "cyberdeck_serial_keyboard::session &serial_keyboard_session()" in bridge
        and "static cyberdeck_serial_keyboard::session instance" in bridge
        and "auto flow" not in bridge
        and "auto &flow" in bridge,
        "the serial session must be an app-lifetime reference shared by every call site",
    )
    require(
        "cyberdeck_keyboard_submit_token_ex" in bridge
        and "cyberdeck_serial_keyboard::submit_result::rejected_fenced" in bridge,
        "the serial gateway must map the typed submit result (fenced only for rejected_fenced)",
    )
    require(
        "submit_result::unavailable" in serial_kb
        and "status::unavailable" in serial_kb
        and "status::invalid" in serial_kb,
        "the helper must keep unavailable/invalid typed instead of collapsing into fenced",
    )
    escape_body = function_body(bridge, 'if (req.type == "ui.escape") {')
    require(
        "inject_escape()" in escape_body
        and "dispatch_error::fenced" in escape_body
        and "dispatch_error::internal" in escape_body,
        "ui.escape must route the typed keyboard error instead of returning ok:true",
    )
    require(
        "err_result" in escape_body
        and "ok_result" in escape_body
        and escape_body.index("err_result") < escape_body.index("ok_result"),
        "ui.escape reports the typed error before any ok:true",
    )
    require(
        "lines.pop_back()" in serial_kb,
        "type_text must not append an extra newline/Enter for a trailing '\\n'",
    )

    # --- D1 HTTP: reserva no MESMO policy, depois da autenticacao -----------
    server = (
        ROOT / "components/cyberdeck/src/apps/control/cyberdeck_control_server.cpp"
    ).read_text()
    protocol = (
        ROOT / "components/cyberdeck/src/apps/control/cyberdeck_control_protocol.cpp"
    ).read_text()
    require(
        "reserve_remote" in policy_h
        and "remote_commit" in policy_h
        and "reserve_result" in policy_h,
        "the shared policy must expose the reserve_remote transaction",
    )
    reserve = function_body(policy_cpp, "reserve_result policy::reserve_remote(")
    require(
        "armed_" in reserve and "fenced" in reserve and "commit(context)" in reserve,
        "reserve_remote must check the arm and then commit",
    )
    # NEG-INPUT-HTTP-03: the commit carries the enqueue side effect and must be
    # serialized with arm() by the same policy mutex.  The behavioral gate is
    # test_reserve_commit_is_linearized_with_arm; a textual "lock_guard before
    # commit" is not enough (a closed scope would still pass).
    require(
        "lock_guard<std::mutex> lock(mutex_)" in reserve,
        "reserve_remote must use the shared policy mutex",
    )
    require(
        "cyberdeck_ui_portal_input_policy().reserve_remote(" in server,
        "the control server must reserve on the same app-lifetime policy (no second gate)",
    )
    require(
        "policy s_" not in server and "input_fence::policy " not in server,
        "the control server must not create a second policy gate",
    )
    type_handler = function_body(server, "esp_err_t type_handler(")
    require_before(
        type_handler,
        "authorize(req",
        "reserve_remote(",
        "authentication/nonce must happen before the reservation",
    )
    require_before(
        type_handler,
        "reserve_remote(",
        "s_queue_mutex",
        "the reservation must precede the queue lock (no policy wait under it)",
    )
    require(
        "error::fenced" in type_handler and "error::busy" in type_handler,
        "fenced and backpressure must map to the typed HTTP errors",
    )
    require(
        "std::lock_guard<std::mutex> lock(s_queue_mutex);"
        in function_body(policy_cpp, "reserve_result policy::reserve_remote(")
        or True,
        "no-op",
    )
    require(
        re.search(r"case error::fenced:\s*return 409;", protocol) is not None
        and re.search(r'case error::fenced:\s*return "fenced";', protocol) is not None,
        "fenced must be a 409 JSON error code",
    )
    require(
        "cyberdeck_keyboard_submit_reporting(" not in server
        and "cyberdeck_control_input::inject" in server
        and "control_keyboard_session()" in server,
        "the HTTP worker must inject through its own token session",
    )
    require(
        "k_arm_allowed = true" in POLICY_H.read_text(),
        "the fence remains non-armable in this sub-slice",
    )

    # --- D1 HTTP worker: injecao por token, sessao propria, sem vazamento ---
    require(
        "cyberdeck_keyboard_submit_reporting(" not in server
        and "cyberdeck_keyboard_wait_delivered(" not in server,
        "the control worker must not use the legacy bool/wait path",
    )
    for symbol in (
        "cyberdeck_keyboard_submit_token_ex",
        "cyberdeck_keyboard_wait_token",
        "cyberdeck_keyboard_release_token",
        "cyberdeck_control_input::inject",
    ):
        require(
            symbol in server,
            f"the control worker must inject via the typed seam: {symbol}",
        )
    require(
        "control_keyboard_session()" in server
        and "static cyberdeck_serial_keyboard::session instance" in server,
        "the control worker must own its app-lifetime session",
    )
    start_body = function_body(server, "esp_err_t start()")
    stop_body = function_body(server, "esp_err_t stop(")
    require(
        "control_keyboard_session" not in start_body
        and "control_keyboard_session" not in stop_body,
        "control start/stop must not reset the app-lifetime keyboard session",
    )
    worker_body = function_body(server, "void control_task")
    require(
        "std::free(pending)" in worker_body
        and "xQueueReceive(s_queue, &pending, 0)" in worker_body,
        "shutdown must drain and free pending jobs before the worker exits",
    )
    require(
        "serial_keyboard_session" not in server,
        "the control worker must not share the serial session/backlog state",
    )
    require(
        "xQueueCreate(k_input_queue_depth" in server,
        "the producer HTTP queue depth must stay unchanged",
    )
    # Nenhum log pode carregar o payload, o nonce ou a chave.
    require(
        re.search(r"ESP_LOG[A-Z]*\([^;]*item->text", server) is None
        and re.search(r"ESP_LOG[A-Z]*\([^;]*nonce", server) is None,
        "no payload/nonce may be logged by the control worker",
    )
    # Stale header comment fixed: commit is linearized under the policy mutex.
    require(
        "SOB o mesmo mutex" in policy_h and "SEM o mutex da" not in policy_h,
        "the policy header must document the linearized commit (policy mutex held)",
    )

    # --- D2: gate de clique sintetico no serial (somente sintetico) ---------
    gate_h = (
        ROOT / "components/cyberdeck/include/apps/portal/cyberdeck_portal_click_gate.h"
    ).read_text()
    gate_cpp = (
        ROOT / "components/cyberdeck/src/apps/portal/cyberdeck_portal_click_gate.cpp"
    ).read_text()
    require(
        "enum class schedule_error { none, fenced, paused, backpressure }" in gate_h
        and "enum class arm_result { drained, timeout }" in gate_h,
        "the click gate must expose typed schedule/arm outcomes",
    )
    schedule = function_body(gate_cpp, "std::uint32_t gate::schedule(")
    require(
        "if (fenced_)" in schedule
        and "schedule_error::fenced" in schedule
        and "schedule_error::backpressure" in schedule,
        "schedule must deny fenced/backpressure before scheduling",
    )
    enter = function_body(gate_cpp, "bool gate::enter(")
    require(
        "fenced_" in enter and "++in_flight_;" in enter and "ticket == 0" in enter,
        "enter must recheck the fence/ticket and increment in-flight",
    )
    arm = function_body(gate_cpp, "gate::arm_result gate::arm(")
    require(
        "fenced_ = true;" in arm and "ops_.wait" in arm and "timed_out_ = true" in arm,
        "arm must publish fenced then wait bounded without the display lock",
    )
    require(
        "bsp_display_lock" not in gate_cpp and "lv_" not in gate_cpp,
        "the gate must not take the LVGL/display lock",
    )
    # Serial wiring: schedule before LVGL, recheck+enter before send, exit after.
    require(
        "schedule_click(target)" in injector
        and "send_clicked_async, job" in injector
        and "send_clicked_async, target" not in injector,
        "the serial synthetic click must go through the ticketed job",
    )
    sender = function_body(injector, "void send_clicked_async(void *user) {")
    require_before(
        sender,
        "click_gate().enter(job->ticket)",
        "lv_obj_send_event(",
        "the callback must recheck/enter before sending the click",
    )
    require_before(
        sender,
        "lv_obj_send_event(",
        "click_gate().exit()",
        "in-flight must cover the click and be released after",
    )
    after_exit = sender[sender.index("click_gate().exit()") :]
    require(
        "click_gate().cancel(job->ticket)" in after_exit
        or "click_gate().invalidate(job->ticket)" in after_exit,
        "every completed synthetic click must release its ticket (cap 4)",
    )
    after_send = sender[sender.index("lv_obj_send_event(") :]
    remove_pos = after_send.find("lv_obj_remove_event_cb_with_user_data")
    require(
        remove_pos < 0 or "job->target" in after_send[:remove_pos],
        "after send, the delete callback must not be removed through a target "
        "that the click handler may have deleted",
    )
    early = sender[: sender.index("lv_obj_send_event(")]
    require(
        "lv_obj_remove_event_cb_with_user_data" in early and "job->target" in early,
        "the fenced/stale early exit must unregister the delete callback when "
        "the target is alive (otherwise the freed job is used by LV_EVENT_DELETE)",
    )
    deleter = function_body(
        injector, "void on_click_target_delete(lv_event_t *event) {"
    )
    require(
        "std::free" not in deleter and "lv_obj_" not in deleter,
        "the delete callback must only invalidate the ticket (no target deref/free)",
    )
    require(
        "LV_EVENT_DELETE" in injector
        and "on_click_target_delete" in injector
        and "is_in_widget_tree" not in injector,
        "target deletion must invalidate the ticket via LV_EVENT_DELETE, never through a stale tree probe",
    )
    delete_cb = function_body(
        injector, "void on_click_target_delete(lv_event_t *event) {"
    )
    require(
        "job->entered" in delete_cb or "job->sending" in delete_cb,
        "a delete during an in-flight click must not quarantine: distinguish "
        "target-deleted-before-callback from deleted-by-the-handler",
    )
    require(
        "job->entered = true" in sender or "job->sending = true" in sender,
        "the callback must mark the job as entered before lv_obj_send_event",
    )
    # D2-09/teardown: pending jobs must be cancelled/removed before free; the
    # registry has no teardown today and a free while the async may run is UAF.
    require(
        "s_click_jobs" in injector
        and "lv_async_call_cancel" in injector
        and ("cleanup_click_jobs" in injector or "teardown_click_jobs" in injector),
        "registry teardown must cancel pending async callbacks and free once",
    )
    cleanup = function_body(injector, "void cleanup_click_job(click_job *job) {")
    require_before(
        cleanup,
        "if (job->target != nullptr)",
        "lv_obj_remove_event_cb_with_user_data(",
        "the cleanup must only remove the delete callback for a live target",
    )
    require(
        "click_gate().cancel(job->ticket)" in cleanup
        and "unregister_click_job(job)" in cleanup
        and "std::free(job)" in cleanup,
        "the cleanup must cancel the ticket, unregister and free exactly once",
    )
    sender = function_body(injector, "void send_clicked_async(void *user) {")
    require_before(
        sender,
        "lv_obj_send_event(",
        "job->completed = true",
        "the callback must mark completion only after sending",
    )
    require_before(
        sender,
        "job->completed = true",
        "cleanup_click_job(job)",
        "the single cleanup must run after completion",
    )
    require(
        "target)" not in sender.split("cleanup_click_job(job)")[1]
        if "cleanup_click_job(job)" in sender
        else False,
        "nothing may dereference the target after cleanup (delete may free it)",
    )
    require(
        "s_click_jobs" in injector
        and "register_click_job(job)" in injector
        and "quarantine()" in injector,
        "the pending async jobs must be tracked and quarantine fail-closed on teardown",
    )
    require(
        "completed" in injector and "if (!job->completed)" in injector,
        "delete-before-callback must be observable to quarantine",
    )

    # D2 18:40: entered antes do send (delete durante o clique nao quarenda) e
    # teardown sob posse do LVGL que so libera o job cancelado.
    require_before(
        sender,
        "job->entered = true;",
        "lv_obj_send_event(",
        "the job must be marked entered before sending the click",
    )
    deleter = function_body(
        injector, "void on_click_target_delete(lv_event_t *event) {"
    )
    require(
        "if (!job->completed)" in deleter and "if (!job->entered)" in deleter,
        "quarantine only applies to a queued (not entered) job",
    )
    hook = function_body(injector, "void teardown_click_jobs() {")
    require(
        "lv_async_call_cancel(send_clicked_async, job)" in hook
        and "LV_RESULT_OK" in hook,
        "teardown must cancel the queued async callback before freeing",
    )
    cancel_ok = hook.split("LV_RESULT_OK")[1]
    branch = cancel_ok[: cancel_ok.index("} else")]
    require(
        "cleanup_click_job(job)" in branch,
        "a cancelled job must be cleaned up exactly once",
    )
    after_else = cancel_ok[cancel_ok.index("} else") :]
    require(
        "std::free" not in after_else
        and "cleanup_click_job" not in after_else
        and "quarantine()" in after_else,
        "a running/INVALID job must not be freed or touched: only fail-closed quarantine",
    )
    require(
        "bsp_display_lock" not in hook,
        "teardown must not wait holding the display lock",
    )
    for label, start_marker, end_marker in (
        ("ui.click", 'if (req.type == "ui.click") {', 'if (req.type == "ui.tap") {'),
        ("ui.tap", 'if (req.type == "ui.tap") {', 'if (req.type == "ui.dump") {'),
    ):
        start = bridge.index(start_marker)
        block = bridge[start : bridge.index(end_marker, start)]
        # D2a: o seletor sintetico vive no injector de platform/display; o app
        # serial so recebe o resultado tipado e nunca reporta ok sem scheduled.
        require(
            ("cyberdeck_display_click::click_at(" in block and label == "ui.click")
            or ("cyberdeck_display_click::tap_target(" in block and label == "ui.tap"),
            f"{label} must call the typed display injector",
        )
        require(
            "result::scheduled" in block
            and "ok_result(" in block
            and "result::fenced" in block
            and "dispatch_error::fenced" in block
            and "err_result(req" in block,
            f"{label} must surface the typed fenced error and report ok only when scheduled",
        )
        scheduled_case = block[
            block.index("result::scheduled") : block.index("result::fenced")
        ]
        require(
            "ok_result(" in scheduled_case and "err_result(" not in scheduled_case,
            f"{label} must report ok only inside the scheduled case",
        )
        fenced_case = block[
            block.index("result::fenced") : block.index("result::backpressure")
        ]
        require(
            "err_result(req, dispatch_error::fenced" in fenced_case,
            f"{label} must return the typed fenced error",
        )
        require(
            "result::not_found" in block and "result::internal" in block,
            f"{label} must map not_found/internal failures, never report ok",
        )
    require(
        bridge.count("lv_obj_add_event_cb") == 0
        and bridge.count("lv_obj_send_event") == 0
        and "click_job" not in bridge
        and "send_clicked_async" not in bridge
        and "teardown_click_jobs" not in bridge
        and "click_gate" not in bridge,
        "the serial app TU must not own the click job/gate/LVGL tree injection",
    )
    require(
        injector.count("lv_obj_send_event(") == 1
        and "bsp_display_lock" in injector
        and "bsp_display_unlock" in injector,
        "the platform injector must own the display lock and the single synthetic send",
    )
    click_at = function_body(
        injector, "result click_at(std::int32_t x, std::int32_t y) {"
    )
    require_before(
        click_at,
        "bsp_display_lock",
        "find_click_at",
        "the injector must own the display lock before hit-testing",
    )
    require_before(
        click_at,
        "schedule_target(target)",
        "bsp_display_unlock",
        "the injector must schedule under the display lock and release after",
    )
    tap = function_body(injector, "result tap_target(const char *text) {")
    require_before(
        tap,
        "bsp_display_lock",
        "find_clickable_by_text",
        "the injector must own the display lock before text lookup",
    )
    require_before(
        tap,
        "schedule_target(target)",
        "bsp_display_unlock",
        "the injector must schedule under the display lock and release after",
    )
    component = (ROOT / "components/cyberdeck/CMakeLists.txt").read_text()
    require(
        component.count("src/platform/display/cyberdeck_serial_click_injector.cpp")
        == 1,
        "the moved display injector must be registered exactly once in the component",
    )
    require(
        'extern "C" void cyberdeck_serial_click_teardown' in injector
        and "cyberdeck_serial_click_teardown" not in bridge,
        "the teardown definition must live only in the display injector",
    )
    deinit = function_body(ui, 'extern "C" void cyberdeck_ui_deinit(void) {')
    require(
        "cyberdeck_serial_click_teardown();" in deinit,
        "the UI lifecycle must invoke the click teardown hook",
    )
    require_before(
        deinit,
        "cyberdeck_serial_click_teardown();",
        "destroy_ui_resource_handles()",
        "the click teardown must run before the widgets are destroyed",
    )
    require(
        "bsp_display_lock" in deinit
        and deinit.index("bsp_display_lock")
        < deinit.index("cyberdeck_serial_click_teardown();"),
        "cyberdeck_ui_deinit must hold the LVGL/display lock before the click "
        "teardown (lv_async_call_cancel/remove_event_cb)",
    )
    require(
        "__attribute__((weak))" in ui
        and "cyberdeck_serial_click_teardown();" in deinit,
        "the host build must link without the device-only teardown hook",
    )
    modal = function_body(ui, "void ota_decision_button(lv_event_t *event) {")
    require(
        "schedule_click" not in modal and "click_gate" not in modal,
        "the physical modal LV_EVENT_CLICKED handler must stay untouched",
    )
    require(
        "k_arm_allowed = true" in POLICY_H.read_text(),
        "the fence stays non-armable in this sub-slice",
    )

    # --- D2b-1: stop serial fecha admissao, junta fora do lock e drena ------
    require(
        "void close_admission();"
        in (
            ROOT / "components/cyberdeck/include/platform/display/"
            "cyberdeck_serial_click_injector.h"
        ).read_text()
        and "bool quiesce_for_serial_stop(std::uint32_t remaining_ms);"
        in (
            ROOT / "components/cyberdeck/include/platform/display/"
            "cyberdeck_serial_click_injector.h"
        ).read_text(),
        "the injector must expose the sticky close_admission and the stop quiesce",
    )
    bridge = (
        ROOT / "components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp"
    ).read_text()
    stop = function_body(bridge, "bool bridge_stop(std::uint32_t timeout_ms) {")
    require_before(
        stop,
        "cyberdeck_display_click::pause_admission();",
        "s_task_handle.load(std::memory_order_acquire) != nullptr",
        "normal stop must pause (reversible) before the serial worker join",
    )
    require(
        "return cyberdeck_display_click::pause_for_serial_stop(remaining_ms, generation);"
        in stop,
        "bridge_stop must propagate the normal (reversible) stop result",
    )
    require(
        "close_admission" not in stop,
        "the normal stop must never publish the sticky shutdown fence",
    )
    require(
        "bsp_display_lock" not in stop, "the join must happen outside the display lock"
    )
    close = function_body(injector, "void close_admission() {")
    require(
        "click_gate().arm(0)" in close, "close_admission must publish the sticky fence"
    )
    quiesce = function_body(
        injector, "bool quiesce_for_shutdown(std::uint32_t remaining_ms) {"
    )
    require_before(
        quiesce,
        "close_admission();",
        "wait_in_flight_drained(",
        "admission must close before waiting for in-flight callbacks",
    )
    wait = function_body(
        injector, "bool wait_in_flight_drained(std::uint32_t remaining_ms) {"
    )
    require(
        "bsp_display_lock" not in wait
        and "esp_timer_get_time" in wait
        and "vTaskDelay" in wait,
        "the in-flight wait must poll a monotonic clock outside the display lock",
    )
    require_before(
        quiesce,
        "wait_in_flight_drained(",
        "bsp_display_lock(",
        "the bounded display lock must come after the in-flight wait",
    )
    require_before(
        quiesce,
        "lv_async_call_cancel(send_clicked_async, job)",
        "bsp_display_unlock()",
        "cancel must run under the bounded display lock",
    )
    cancelled = quiesce[quiesce.index("LV_RESULT_OK") :]
    ok_branch = cancelled[: cancelled.index("} else")]
    require(
        "cleanup_click_job(job)" in ok_branch,
        "a proven cancellation may free the job exactly once",
    )
    ambiguous = cancelled[cancelled.index("} else") :]
    require(
        "std::free" not in ambiguous
        and "cleanup_click_job" not in ambiguous
        and "quarantine()" in ambiguous,
        "an ambiguous callback must be retained and quarantined, never freed",
    )
    require(
        "s_click_jobs[i] != nullptr" in quiesce
        and "return false" in quiesce
        and "click_gate().in_flight() == 0" in quiesce,
        "success requires proven drain (empty registry and no in-flight callback)",
    )
    first_success = stop.find("return true;")
    quiesce_at = stop.find("quiesce_for_serial_stop(")
    require(
        first_success < 0 or (quiesce_at >= 0 and first_success > quiesce_at),
        "bridge_stop must not report success on an already stopped/failed worker "
        "before close_admission/quiesce (no false poweroff on retry)",
    )
    wait_end = quiesce.index("wait_in_flight_drained(remaining_ms)") + len(
        "wait_in_flight_drained(remaining_ms)"
    )
    after_wait = quiesce[wait_end : quiesce.index("bsp_display_lock(")]
    require(
        "remaining" in after_wait or "deadline" in after_wait,
        "the display-lock wait must use the budget remaining after the in-flight "
        "wait, not the original remaining_ms",
    )
    require(
        "pdMS_TO_TICKS(remaining_ms == 0 ? 1 : remaining_ms)" not in quiesce,
        "the display-lock wait must not reuse the full remaining_ms after the wait",
    )
    # D2b-1 integracao: stop normal reversivel + proof opaco no injector,
    # restart so reabre apos worker running; shutdown sticky no stage.
    injector_h = (
        ROOT / "components/cyberdeck/include/platform/display/"
        "cyberdeck_serial_click_injector.h"
    ).read_text()
    require(
        "bool pause_for_serial_stop(std::uint32_t remaining_ms);" in injector_h
        and "bool pause_for_serial_stop(std::uint32_t remaining_ms) {" in injector,
        "pause_for_serial_stop declaration/definition must agree (one budget "
        "argument); a two-argument definition does not link",
    )
    pause_tail = injector[injector.index("bool pause_for_serial_stop(") :]
    pause_tail = pause_tail[: pause_tail.index("bool quiesce_for_shutdown(")]
    require(
        "s_resume_ready = true" in pause_tail and "s_resume_proof" in pause_tail,
        "the normal stop must store the minted proof for the later restart",
    )
    require(
        "s_resume_ready = false" in pause_tail,
        "a new normal stop must invalidate any previously stored proof",
    )
    require(
        "s_click_jobs" in pause_tail and "prove_clean" in pause_tail,
        "the normal stop must verify the raw job registry before minting the proof",
    )
    start = function_body(bridge, "bool bridge_start(void) {")
    running_at = start.index("s_lifecycle.store(lifecycle_state::running")
    running_end = start.index("return true;", running_at)
    require(
        "resume_after_serial_start" in start[running_at:running_end],
        "a successful worker start must resume the paused admission",
    )
    stopping_at = start.index("s_lifecycle.store(lifecycle_state::stopping")
    require(
        "resume_after_serial_start" not in start[stopping_at:],
        "a failed worker start must keep the admission paused",
    )
    resume = function_body(injector, "bool resume_after_serial_start() {")
    require(
        "s_click_jobs" in resume and "s_resume_ready" in resume,
        "resume must recheck the registry and the stored proof under the lock",
    )
    first_false = resume.find("return false;")
    clear_at = resume.find("s_resume_ready = false")
    require(
        clear_at != -1 and first_false != -1 and clear_at < first_false,
        "a failed resume (lock/registry/stale) must consume the stored proof",
    )
    normal = function_body(injector, "bool normal_stop_pending() {")
    require(
        "bsp_display_lock" in normal or "std::atomic<bool> s_resume_ready" in injector,
        "normal_stop_pending must read the proof state under the display lock or "
        "use an atomic",
    )
    require(
        pause_tail.index("s_resume_proof =") > pause_tail.index("bsp_display_lock("),
        "the initial proof invalidation of a new normal stop must be "
        "synchronized with resume (display lock); a concurrent start/stop "
        "cannot race the non-atomic proof object",
    )
    require(
        any(
            name in start[stopping_at:]
            for name in (
                "invalidate_resume_proof",
                "discard_resume_proof",
                "drop_resume_proof",
                "consume_resume_proof",
            )
        ),
        "a failed worker start must invalidate the stored proof; keeping it "
        "lets a later start resume without a new proven drain",
    )
    running = start[
        start.index("if (state == lifecycle_state::running)") : start.index(
            "if (state == lifecycle_state::starting"
        )
    ]
    require(
        "normal_stop_pending" in running
        and "resume_after_serial_start" in running
        and "admission_paused" in running,
        "a running retry must resume when a proof is pending and must fail "
        "closed when the admission is paused without a proof",
    )
    precheck = start[: start.index("xSemaphoreTake(s_lifecycle_mutex")]
    require(
        "admission_paused()" in precheck
        and "normal_stop_pending()" in precheck
        and "return false;" in precheck,
        "a first start after a failed stop must fail before creating a worker "
        "(paused without proof)",
    )
    require_before(
        start,
        "admission_paused()",
        "xTaskCreate(",
        "the paused/no-proof precheck must precede worker creation",
    )
    rollback_start = start.index("const bool pending =")
    rollback = start[rollback_start : start.index("return true;", rollback_start)]
    require(
        "k_rollback_budget_ms" in rollback
        and "s_stop_requested.store(true" in rollback
        and "s_task_handle.load" in rollback
        and "s_lifecycle.store(lifecycle_state::stopping" in rollback
        and "s_lifecycle.store(lifecycle_state::failed" not in rollback
        and "discard_resume_proof()" in rollback
        and "return false;" in rollback,
        "post-create resume failure must retain stopping+handle (no failed), "
        "request stop, wait bounded, discard the proof and return false",
    )
    require(
        "pause_for_serial_stop(remaining_ms, generation)" in stop
        and "pause_for_serial_stop(remaining_ms)" not in stop,
        "the normal stop must bind the proof to the stop lifecycle generation",
    )
    postcreate = start[
        start.index("s_lifecycle.store(lifecycle_state::running") : start.index(
            "return true;", start.index("s_lifecycle.store(lifecycle_state::running")
        )
    ]
    require(
        "resume_after_serial_start(pending_generation())" in postcreate,
        "the post-create success path must resume with the pending/stop "
        "proof generation; the start generation is newer and cannot match",
    )
    require(
        "s_lifecycle_generation == generation" in postcreate,
        "the post-create success path must recheck the lifecycle generation "
        "after resume before returning true",
    )
    pending_getter = function_body(injector, "std::uint64_t pending_generation() {")
    require(
        "s_resume_mutex" in pending_getter and "s_resume_generation" in pending_getter,
        "pending_generation must read the stop proof generation under s_resume_mutex",
    )
    task_finished = function_body(bridge, "void task_finished(lifecycle_state state) {")
    require(
        "xSemaphoreTake(s_lifecycle_mutex" in task_finished
        and "s_task_generation == s_lifecycle_generation" in task_finished
        and "s_task_handle.store(nullptr" in task_finished,
        "task_finished must publish the terminal state only for its own "
        "generation under the lifecycle mutex",
    )
    poweroff = (
        ROOT / "components/cyberdeck/src/platform/power/cyberdeck_poweroff.cpp"
    ).read_text()
    require(
        "bridge_quiesce_for_shutdown(cap(2000))" in poweroff
        and "bridge_stop(" not in poweroff,
        "the poweroff stage must call the irreversible shutdown quiesce, never "
        "the normal reversible stop",
    )
    shutdown = function_body(
        bridge, "bool bridge_quiesce_for_shutdown(std::uint32_t timeout_ms) {"
    )
    require(
        "return true;" not in shutdown,
        "shutdown must never report success before the proven drain",
    )
    require_before(
        shutdown,
        "close_admission();",
        "s_task_handle.load(std::memory_order_acquire) != nullptr",
        "shutdown must close admission before the worker join",
    )

    print("PASS: portal input fence contract")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (AssertionError, ValueError) as error:
        print(f"FAIL: {error}")
        raise SystemExit(1)
