#!/usr/bin/env python3
"""Structural contract for the bounded physical-keyboard handoff."""

from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[3]
UI = ROOT / "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp"
SESSION = ROOT / "components/cyberdeck/src/apps/shell/cyberdeck_shell_session.cpp"
DISPATCH = ROOT / "components/cyberdeck/src/platform/input/cyberdeck_keyboard_dispatch.cpp"
KEYMAP = ROOT / "components/cyberdeck/src/platform/input/tab5_keyboard_keys.cpp"
KEYBOARD = ROOT / "components/cyberdeck/src/platform/input/tab5_keyboard.cpp"
DISPATCH_H = ROOT / "components/cyberdeck/include/platform/input/cyberdeck_keyboard_dispatch.h"
DISPATCH_PHYSICAL_H = ROOT / "components/cyberdeck/include/platform/input/cyberdeck_keyboard_dispatch_physical.h"


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    opening = source.index("{", start)
    semicolon = source.find(";", start)
    while semicolon >= 0 and semicolon < opening:
        start = source.index(signature, semicolon + 1)
        opening = source.index("{", start)
        semicolon = source.find(";", start)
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


def main() -> int:
    ui = UI.read_text(encoding="utf-8")
    dispatch = DISPATCH.read_text(encoding="utf-8")
    # The producer keeps the enqueue/schedule/rollback logic in `submit_event`;
    # the public `submit`/`submit_reporting` entries only choose the origin.
    submit = function_body(dispatch, "submit_result submit_event(")
    process = function_body(dispatch, "void process_async(")
    discard = function_body(dispatch, "void discard_from_queue(")

    require("constexpr UBaseType_t k_queue_capacity = 8" in dispatch,
            "keyboard handoff must declare an explicit capacity of 8")
    require("xQueueCreate(k_queue_capacity, sizeof(event *))" in dispatch,
            "keyboard handoff must use a bounded pointer queue")
    require("xQueueSend(s_queue, &pending, 0)" in submit,
            "keyboard handoff must enqueue snapshots")
    require("free(pending)" in submit,
            "rejected snapshots must be released")
    require("lv_async_call(process_async, const_cast<void *>(user_data))" in submit,
            "physical input must schedule its unique opaque ticket identity")
    require("lvgl_port_task_wake(LVGL_PORT_EVENT_USER, nullptr)" in submit,
            "successful async scheduling must wake the LVGL port task")
    require(submit.index("lv_async_call(process_async, const_cast<void *>(user_data))") <
            submit.index("lvgl_port_task_wake(LVGL_PORT_EVENT_USER, nullptr)"),
            "the port task must be woken after async scheduling")
    require("std::uintptr_t s_next_ticket_identity = 1" in dispatch and
            "s_ticket_identity_exhausted" in dispatch and
            "s_next_ticket_identity == UINTPTR_MAX" in dispatch,
            "ticket identities must be monotonic and exhaust without wrapping")
    require("reinterpret_cast<std::uintptr_t>(user_data)" in process and
            "find_ticket(identity)" in process and
            "if (ticket == nullptr)" in process,
            "unknown or duplicate callback identities must return before queue access")
    require("xSemaphoreTake(s_mutex" in submit and
            "xSemaphoreGive(s_mutex)" in submit,
            "producer must serialize enqueue and async rollback")
    require("discard_from_queue(pending)" in submit,
            "async scheduling failure must remove the queued snapshot")
    require("report && s_done == nullptr" in submit,
            "a reporting submission must fail closed without the completion semaphore")
    require("pending != nullptr && pending->report" in process and
            "report && s_done != nullptr" in process,
            "the consumer must capture and signal only events submitted with report")
    require("xSemaphoreCreateBinary()" in dispatch,
            "the completion signal must be a binary semaphore")
    wait = function_body(dispatch, "bool dispatcher::wait_delivered(")
    require("xSemaphoreTake(s_done, pdMS_TO_TICKS(timeout_ms))" in wait,
            "wait_delivered must bound the wait on the completion semaphore")
    require("xQueueReceive(s_queue" in discard and
            "pending_count < k_queue_capacity" in discard and
            re.search(r"if \(pending\[i\] == rejected\)\s*continue;", discard) is not None,
            "rollback must preserve bounded FIFO survivors")
    require("discard_from_queue(pending)" in process and
            "xSemaphoreGive(s_mutex)" in process and
            "free(pending)" in process,
            "consumer must release the mutex before UI callback and cleanup")
    require("bsp_display_lock" not in process and "bsp_display_unlock" not in process,
            "async consumer must not take a nested display lock")

    producer = function_body(ui, "extern \"C\" bool cyberdeck_keyboard_submit_reporting(")
    require("s_keyboard_dispatch.submit_reporting" in producer and
            "::submit_physical(" not in producer and
            "execute_line" not in producer and "render_terminal" not in producer,
            "the remote wrapper must only submit a reporting snapshot")
    wrapper = function_body(ui, "extern \"C\" void cyberdeck_keyboard_input(")
    require("cyberdeck_keyboard_dispatch::submit_physical(" in wrapper and
            "cyberdeck_poweroff_pending()" in wrapper,
            "the void keyboard entry point must be the physical origin entry and keep the poweroff guard")
    delivery = function_body(ui, "extern \"C\" bool cyberdeck_keyboard_wait_delivered(")
    require("s_keyboard_dispatch.wait_delivered" in delivery,
            "the UI must expose the bounded consumption wait")
    reporting = function_body(ui, "extern \"C\" bool cyberdeck_keyboard_submit_reporting(")
    require("wait_delivered(0)" in reporting,
            "a reporting submission must drain a stale completion signal")
    require("special_key, true" in reporting,
            "a reporting submission must request consumption reporting")
    consumer = function_body(ui, "void on_keyboard_event(")
    require("local_key(special_key)" in consumer,
            "special keys must remain routed through the UI local_key facade")
    require("s_shell_app.insert_physical_text(text, length)" in consumer,
            "physical text must be routed through the session, which owns the decision")
    require("s_shell_app.insert_modified_key(" in consumer,
            "a modified physical key must be routed through the session")
    # O evento fisico do Tab do A164 carrega AMBOS: texto ("\t", 1 byte) e
    # special_key ('\t'). A prioridade do ramo de texto sobre o fallback de
    # tecla especial e o que faz o Tab chegar a sessao (completacao); se a
    # ordem inverter, `local_key` consome a tecla e nada completa.
    tab_guard = "if (text != nullptr && text[0] != '\\0' && length != 0)"
    require(tab_guard in consumer, "the shell text branch must exist")
    text_branch = consumer.rindex(tab_guard)
    fallback = consumer.rindex("local_key(special_key)")
    require(fallback > text_branch,
            "physical text must win over the special-key fallback for the Tab alias")
    between = consumer[text_branch:fallback]
    require("s_shell_app.insert_physical_text(text, length)" in between,
            "the text branch must insert the 1-byte Tab before any special-key handling")
    require("else if (special_key)" in between,
            "the special-key fallback must be an else-if of the text branch")
    require("insert_physical(" not in consumer and "insert_virtual(" not in consumer,
            "the UI facade must not decide how text or a modified key is interpreted")
    session_source = (ROOT / "components/cyberdeck/src/apps/shell/cyberdeck_shell_session.cpp").read_text(encoding="utf-8")
    require("insert_physical_text" in session_source and
            "insert_modified_key" in session_source,
            "the session must implement both physical input paths")
    # The facade definition must delegate to the session key handler; the
    # forward declaration (which has no body) is skipped explicitly.
    local_key_def = function_body(ui, "void local_key(uint32_t key)")
    require("s_shell_app.handle_key(translate_session_key(key))" in local_key_def,
            "local_key must delegate to the extracted session key handler")

    terminal_changed = function_body(ui, "void terminal_changed(")
    require("local_key(LV_KEY_ENTER)" in terminal_changed,
            "virtual Enter must remain routed through local_key")
    session = SESSION.read_text(encoding="utf-8")
    for required in ("virtual_keyboard_changed", "terminal_insert", "service_ports::ssh_connect"):
        require(required in ui, f"existing UI input path missing: {required}")
    # The shell command and local execution moved to the extracted session; the
    # UI keeps only the SSH host seam.
    require("local_shell().execute(line)" in session and "cat_enqueue(" in session,
            "existing shell/local input path missing from the extracted session")

    # Seam do token fisico: o M5Stack A164 envia o NOME "tab", nao o byte 0x09.
    # O alias e estritamente o token exato "tab" -> 1 byte Tab; qualquer outro
    # token CHAR (inclusive "space") conserva o comportamento anterior (bytes
    # crus reconhecidos pelo keymap, sem normalizacao de caractere).
    keymap = KEYMAP.read_text(encoding="utf-8")
    tab_entry = next((line for line in keymap.splitlines()
                      if '"tab"' in line and "TAB5_KEY_CHAR" in line), "")
    require(tab_entry != "", "the M5Stack name variant 'tab' must exist in the keymap")
    require("'\\t'" in tab_entry,
            "the 'tab' name must map to the Tab character as a CHAR entry")
    keyboard = KEYBOARD.read_text(encoding="utf-8")
    emit = function_body(keyboard, "static void emit_event(")
    require('copy == 3 && strcmp(buf, "tab") == 0' in emit,
            "the physical alias must be limited to the exact 'tab' token")
    require("const char *text = buf" in emit and "size_t text_len = copy" in emit,
            "every other CHAR token must keep the raw token as callback text")
    require(emit.count("text = &") == 1 and emit.count("strcmp(") == 1,
            "there must be exactly one normalization site, keyed on the 'tab' token")
    require(re.findall(r'strcmp\(\s*buf\s*,\s*"([^"]*)"\s*\)', emit) == ["tab"],
            "the only normalized token must be the exact 'tab' literal")
    code_only = re.sub(r"/\*.*?\*/", "", emit, flags=re.S)
    require("char mapped" not in code_only and '"space"' not in code_only and
            '"\\t"' not in code_only,
            "no generic named-token normalization and no 'space' special case")
    require("s_event_callback(text, text_len, modifier, entry->ch)" in emit,
            "the callback must receive the normalized text for 'tab' and raw bytes otherwise")

    # TEST-INPUT-FENCE-ORIGIN (NEG-INPUT-FENCE-01..06): unforgeable per-event
    # origin, private physical entry with a single caller, remote wrappers and
    # the selective drain groundwork.
    dispatch_header = DISPATCH_H.read_text()
    physical_header = DISPATCH_PHYSICAL_H.read_text()
    require("enum class event_origin" in dispatch_header and
            "event_origin origin, void *context" in dispatch_header,
            "the dispatcher must carry a per-event origin to the async callback")
    require("event_origin_origin" not in dispatch_header, "invalid origin token")
    require(re.search(r"\bbool submit_physical\s*\(", dispatch_header) is None and
            re.search(r"\bbool submit_physical\s*\(", physical_header) is not None,
            "the physical origin entry must be declared in the private header only")
    require("drain_remote_pending" in dispatch_header and "pending_info" in dispatch_header and
            "drain_result" in dispatch_header,
            "the selective drain/metadata API must be public for the future fence")
    origin_parameters = re.findall(r"submit_reporting\(([^)]*)\)", dispatch_header)
    require(origin_parameters and "event_origin" not in origin_parameters[0],
            "the public submit API must never accept the origin from the caller")
    for field in ("origin = origin;", "origin == event_origin::physical",
                  "submit_event(event_origin::remote", "submit_event(event_origin::physical"):
        require(field in dispatch, f"the dispatcher must assign/handle the origin internally: {field}")
    require("origin, context);" in process,
            "the async consumer must forward the recorded origin to the handler")
    require("release_ticket(ticket)" in dispatch and "xSemaphoreGive(s_done)" in dispatch,
            "the selective drain must release tickets and complete reported deliveries")
    require("origin" in function_body(ui, "void on_keyboard_event("),
            "the UI handler must accept the per-event origin (fence comes later)")
    require("submit_physical" in function_body(ui, "extern \"C\" void cyberdeck_keyboard_input("),
            "the physical wrapper must be the single submit_physical caller")
    physical_callers = [path.name for path in
                        (ROOT / "components/cyberdeck/src").rglob("*.cpp")
                        if "submit_physical(" in path.read_text() and
                        path.name != "cyberdeck_keyboard_dispatch.cpp"]
    require(physical_callers == ["cyberdeck_ui.cpp"],
            f"submit_physical must have exactly one production caller, found {physical_callers}")
    physical_includers = {path.name for path in
                          (ROOT / "components/cyberdeck/src").rglob("*.cpp")
                          if "cyberdeck_keyboard_dispatch_physical.h" in path.read_text()}
    require(physical_includers == {"cyberdeck_keyboard_dispatch.cpp", "cyberdeck_ui.cpp"},
            f"the private physical header may be included only by the defining TU and the physical wrapper, "
            f"found {sorted(physical_includers)}")
    serial = (ROOT / "components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp").read_text()
    control = (ROOT / "components/cyberdeck/src/apps/control/cyberdeck_control_server.cpp").read_text()
    require("submit_physical" not in serial and "submit_physical" not in control,
            "remote callers must never use the physical origin entry")
    require("cyberdeck_keyboard_submit_token" in serial and
            "cyberdeck_keyboard_submit_reporting(" not in serial,
            "the serial ingress migrated to the token API (D1-08)")
    # D1-08 lifetime: the serial injection session must outlive a single call,
    # otherwise a timeout token is retained in a temporary session and can never
    # be released by the reaper (bounded backlog becomes meaningless).
    require(not re.search(r"cyberdeck_serial_keyboard::session\s+serial_keyboard_session\s*\(", serial),
            "serial_keyboard_session must not return a fresh session by value")
    require(re.search(r"static\s+cyberdeck_serial_keyboard::session", serial) is not None,
            "the bridge must own one persistent serial keyboard session")
    require("auto flow = serial_keyboard_session();" not in serial,
            "injection flows must bind the shared session by reference, not copy it")
    require("cyberdeck_keyboard_submit_token_ex" in control and
            "cyberdeck_keyboard_submit_reporting(" not in control,
            "the HTTP worker migrated to its own token session")
    # The physical wrapper itself must not be a public entry point: serial and
    # /control include cyberdeck_ui.h, so a public cyberdeck_keyboard_input
    # would let any remote TU forge event_origin::physical.
    ui_header = (ROOT / "components/cyberdeck/include/platform/display/cyberdeck_ui.h").read_text()
    require("cyberdeck_keyboard_input" not in ui_header,
            "the physical-origin wrapper must not be declared in the public UI header")
    for remote in (ROOT / "components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp",
                   ROOT / "components/cyberdeck/src/apps/control/cyberdeck_control_server.cpp"):
        require("cyberdeck_keyboard_input(" not in remote.read_text(),
                f"remote ingress must not call the physical wrapper: {remote.name}")

    # NEG-INPUT-FENCE-03: the physical wrapper declaration lives ONLY in the
    # private header, and only the physical hardware caller (app_main) includes
    # it.  No other header declares it, so a remote TU cannot forge the origin.
    physical_ingress_header = (ROOT / "components/cyberdeck/include/platform/input/"
                               "cyberdeck_keyboard_physical_input.h")
    require(physical_ingress_header.is_file(),
            "the physical keyboard ingress must have a private header")
    ingress_text = physical_ingress_header.read_text()
    require(re.search(r"void\s+cyberdeck_keyboard_input\s*\(", ingress_text) is not None,
            "the private header must declare the physical keyboard ingress")
    declaring_headers = [path.as_posix() for base in
                         (ROOT / "components/cyberdeck/include", ROOT / "main")
                         for path in base.rglob("*.h")
                         if re.search(r"void\s+cyberdeck_keyboard_input\s*\(", path.read_text())]
    require(declaring_headers == [physical_ingress_header.as_posix()],
            f"only the private header may declare the physical ingress, found {declaring_headers}")
    including_tus = [path.as_posix() for path in
                     (ROOT / "components/cyberdeck/src").rglob("*.cpp")]
    including_tus += [path.as_posix() for path in (ROOT / "main").rglob("*.cpp")]
    including_tus = [path for path in including_tus
                     if "cyberdeck_keyboard_physical_input.h" in Path(path).read_text()]
    require(including_tus == [(ROOT / "main/app_main.cpp").as_posix()],
            f"only the physical hardware caller may include the private header, found {including_tus}")
    def references_physical_wrapper(path: Path) -> bool:
        text = path.read_text()
        # A TU that only declares/defines the wrapper is not a caller, but a TU
        # that declares it AND calls it (hand-declared extern "C" symbol) is.
        occurrences = len(re.findall(r"\bcyberdeck_keyboard_input\b", text))
        declarations = len(re.findall(r"void\s+cyberdeck_keyboard_input\s*\(", text))
        return occurrences - declarations > 0

    wrapper_callers = [path.as_posix() for path in
                       (ROOT / "components/cyberdeck/src").rglob("*.cpp")]
    wrapper_callers += [path.as_posix() for path in (ROOT / "main").rglob("*.cpp")]
    wrapper_callers = [path for path in wrapper_callers
                       if references_physical_wrapper(Path(path))]
    require(wrapper_callers == [(ROOT / "main/app_main.cpp").as_posix()],
            f"the physical wrapper must have a unique production caller, found {wrapper_callers}")
    for remote in (ROOT / "components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp",
                   ROOT / "components/cyberdeck/src/apps/control/cyberdeck_control_server.cpp",
                   ROOT / "components/cyberdeck/src/platform/power/cyberdeck_poweroff.cpp"):
        remote_text = remote.read_text()
        require("cyberdeck_keyboard_physical_input.h" not in remote_text and
                "cyberdeck_keyboard_input(" not in remote_text,
                f"remote/adjacent TU must not include or call the physical ingress: {remote.name}")

    print("PASS: keyboard async-dispatch contract")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (AssertionError, OSError, ValueError) as error:
        print(f"FAIL: {error}")
        raise SystemExit(1)
