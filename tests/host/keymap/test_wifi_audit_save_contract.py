#!/usr/bin/env python3
"""RED structural contract for the simplified Wi-Fi audit save flow.

The firmware UI and its local-clock path are not host-linkable.  This contract
therefore checks the real sources for the seams that the behavioral C++ test
cannot execute, while preserving the existing passive-audit and durable-write
safety requirements.  It deliberately checks behavior/order rather than a
particular private helper name.
"""
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[3]
SHELL = ROOT / "components/cyberdeck/src/apps/shell/cyberdeck_shell_utils.cpp"
SHELL_HEADER = ROOT / "components/cyberdeck/include/apps/shell/cyberdeck_shell_utils.h"
UI = ROOT / "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp"
SESSION = ROOT / "components/cyberdeck/src/apps/shell/cyberdeck_shell_session.cpp"
CONSOLE = ROOT / "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_console.cpp"
SESSION_HEADER = ROOT / "components/cyberdeck/include/apps/shell/cyberdeck_shell_session.h"
AUDIT = ROOT / "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_audit.cpp"
PERSISTENCE = ROOT / "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_audit_persistence.cpp"
PERSISTENCE_HEADER = ROOT / "components/cyberdeck/include/apps/wifi/cyberdeck_wifi_audit_persistence.h"
SERIAL = ROOT / "components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp"
MAKEFILE = ROOT / "tests/host/keymap/Makefile"
CODEMAP = ROOT / "code-map.md"


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def without_comments(source: str) -> str:
    source = re.sub(r"/\*.*?\*/", "", source, flags=re.S)
    return re.sub(r"//[^\n]*", "", source)


def function_body(source: str, signature: str) -> str:
    """Return one function body, skipping a forward declaration."""
    start = 0
    while True:
        marker = source.find(signature, start)
        require(marker >= 0, f"missing function {signature}")
        opening = source.find("{", marker)
        semicolon = source.find(";", marker)
        if semicolon >= 0 and semicolon < opening:
            start = semicolon + 1
            continue
        require(opening >= 0, f"missing body for {signature}")
        depth = 0
        for index in range(opening, len(source)):
            if source[index] == "{":
                depth += 1
            elif source[index] == "}":
                depth -= 1
                if depth == 0:
                    return source[opening + 1:index]
        raise AssertionError(f"unterminated function {signature}")


def block_after(source: str, marker: str) -> str:
    start = source.find(marker)
    require(start >= 0, f"missing marker {marker!r}")
    opening = source.find("{", start + len(marker))
    require(opening >= 0, f"marker {marker!r} is not followed by a block")
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening:index + 1]
    raise AssertionError(f"unterminated block after {marker!r}")


def require_before(body: str, first: str, second: str, message: str) -> None:
    require(first in body and second in body, message)
    require(body.index(first) < body.index(second), message)


def require_absent(body: str, tokens: tuple[str, ...], message: str) -> None:
    for token in tokens:
        require(token not in body, f"{message}: found {token!r}")


def first_index_any(body: str, tokens: tuple[str, ...]) -> int:
    positions = [body.find(token) for token in tokens]
    positions = [position for position in positions if position >= 0]
    return min(positions) if positions else -1


def check_parser(shell: str, audit: str, header: str, console: str) -> None:
    audit_body = without_comments(function_body(audit, "command_line parse_command("))
    require('"wifi audit save"' in audit_body,
            "the audit controller parser must recognize the explicit save command")
    require('"wifi audit export"' not in audit_body,
            "the audit controller parser must not retain the retired export command")
    require('"wifi audit"' in audit_body,
            "the audit controller parser must retain the ordinary audit command")

    shell_body = without_comments(function_body(shell, "cyberdeck_cmd_t cyberdeck_parse_command("))
    require("wifi" not in shell_body,
            "the migrated wifi verb must leave the legacy shell parser")

    console_body = without_comments(console)
    require('verb == "audit"' in console_body,
            "the wifi console must retain the ordinary audit command")
    require('verb == "audit save"' in console_body,
            "the wifi console must recognize the explicit save command")
    require('"wifi audit export"' not in console_body,
            "the wifi console must not resurrect the retired export command")


def check_direct_render(audit: str) -> None:
    render = without_comments(function_body(audit, "std::string render_ui("))
    for field in ("ssid", "bssid", "ip"):
        require(field in render,
                f"wifi audit UI must render the {field} field")
    require("<missing>" in render,
            "wifi audit UI must mark every unavailable field as <missing>")
    require("status" in render or "ready" in render or "error" in render,
            "wifi audit UI must render the snapshot status")
    require("safe_export" not in render,
            "ordinary wifi audit rendering must not become an export operation")
    # The state contract is intentionally checked in the real renderer: a
    # collecting snapshot has no user-visible snapshot/fields, while an error
    # carries only its status line.  The host C++ test exercises the exact
    # bytes; these structural checks keep the gate visible to reviewers.
    require(re.search(r"state::collecting", render) is not None,
            "render_ui must explicitly gate collecting state")
    require(re.search(r"state::error", render) is not None,
            "render_ui must explicitly gate error state")
    require("return" in render,
            "non-terminal renderer states must have an explicit empty-output path")
    require("wifi audit: status=error" in render,
            "error rendering must expose a status-only error path")


def check_standard_flow_has_no_io(console: str) -> None:
    """The ordinary audit request lives in the wifi console application."""
    body = without_comments(console)
    branch = body[body.index('verb == "audit"'):body.index('verb == "audit save"')]
    require_absent(
        branch,
        ("enqueue_export", "enqueue_save", "export_file", "open_exclusive",
         "write_all", "fsync", "rename(", "mkdir", "ensure_directory"),
        "ordinary wifi audit must not perform persistence or filesystem I/O")
    require("drain_export" not in branch and "drain_save" not in branch,
            "ordinary wifi audit must not wait for or drain a save completion")
    require("io.audit_begin()" in branch,
            "the audit command must start a versioned audit request through the port")
    require("return {};" in branch,
            "the ordinary audit command must publish nothing; the LVGL timer is the "
            "sole state-to-output gate")


def check_save_flow_is_explicit(console: str) -> None:
    body = without_comments(console)
    start = body.index('verb == "audit save"')
    save_branch = body[start:start + 400]
    require("io.audit_save()" in save_branch,
            "wifi audit save must hand off to the explicit save worker through the port")
    require("drain_save" not in save_branch and "drain_export" not in save_branch,
            "the command path must not synchronously wait for persistence")
    require_absent(
        save_branch,
        ("open_exclusive", "write_all", "fsync", "rename(", "export_file("),
        "the console save command must remain a non-blocking hand-off")
    require("wifi audit save requested" in save_branch and "wifi audit save unavailable" in save_branch,
            "save branch must retain the user-visible save command contract")


def check_process_wifi_audit_state_gate(ui: str) -> None:
    timer = without_comments(function_body(ui, "void process_wifi_audit("))
    require("snapshot_view" in timer,
            "the audit timer must inspect the versioned snapshot")
    require("render_ui" in timer and "append_line" in timer,
            "the audit timer must be the state-to-terminal renderer")
    require("s_wifi_audit_reported_token" in timer and
            "s_wifi_audit_reported_state" in timer,
            "the audit timer must retain token/state deduplication")
    require(re.search(r"s_wifi_audit_reported_state\s*=\s*value\.status", timer)
            is not None,
            "the timer must record the rendered state before output")
    require(re.search(r"value\.status\s*==\s*(?:cyberdeck_wifi_audit::)?state::ready", timer)
            is not None,
            "the timer must render ready only through an explicit ready-state gate")
    require(re.search(r"value\.status\s*==\s*(?:cyberdeck_wifi_audit::)?state::error", timer)
            is not None,
            "the timer must render error only through an explicit error-state gate")
    require(re.search(r"if\s*\(\s*value\.token\s*!=\s*0", timer) is not None,
            "the timer gate must ignore empty/unversioned snapshots")
    require("value.status != s_wifi_audit_reported_state" in timer,
            "the timer must suppress repeated terminal output for the same token")
    require_absent(
        timer,
        ('"wifi audit: status=collecting', '"ssid: <missing>"',
         '"bssid: <missing>"', '"ip: <missing>"'),
        "the timer must not synthesize collecting or missing-field lines")
    require_absent(
        timer,
        ('"wifi audit: status=collecting', '"ssid: <missing>"',
         '"bssid: <missing>"', '"ip: <missing>"'),
        "the timer must not synthesize collecting or missing-field lines")


def check_directory_timestamp_and_collision(ui: str, audit: str, persistence: str) -> None:
    combined = "\n".join((ui, audit, persistence))
    clean_combined = without_comments(combined)
    require("/sdcard/wifi-audit/" in clean_combined,
            "save target and sidecars must be confined below /sdcard/wifi-audit/")
    require("wifi-audit-" in clean_combined and ".txt" in clean_combined,
            "save must use the timestamped wifi-audit-YYYYMMDD-HHMMSS.txt name")
    require("%H%M%S" in clean_combined or "HHMMSS" in clean_combined,
            "save filename must encode HHMMSS")
    require("CYBERDECK_CLOCK_GMT_MINUS_3_OFFSET_MIN" in clean_combined or
            "-180" in clean_combined or "cyberdeck_clock_from_utc" in clean_combined,
            "save timestamp must use the fixed GMT-3 offset")
    require("localtime_r" not in without_comments(ui) + without_comments(audit),
            "save timestamp must not depend on the process timezone")
    require(any(token in clean_combined for token in
                ("mkdir", "ensure_directory", "create_directories", "make_directory")),
            "the default wifi-audit directory must be created by the save flow")
    require("O_EXCL" in clean_combined,
            "candidate creation must remain exclusive")
    require("has_existing" in clean_combined or "collision" in clean_combined or
            "existing" in clean_combined,
            "save flow must explicitly handle an existing target/collision")
    require("return false;" in clean_combined or "failed" in clean_combined,
            "a collision or invalid target must fail closed")

    for suffix in (".tmp", ".bak"):
        require(suffix in persistence,
                f"durable transaction must retain {suffix} sidecars")
    persistence_clean = without_comments(persistence)
    require("/sdcard/wifi-audit/" in persistence_clean or
            "wifi-audit/" in persistence_clean,
            "persistence sidecar paths must be rooted in the default directory")
    require("/sdcard/wifi-audit.txt" not in persistence_clean,
            "the retired root-level target must not remain the save destination")
    require("O_EXCL" in persistence_clean and "fsync" in persistence_clean and
            "rename" in persistence_clean and "rollback" in persistence_clean.lower(),
            "durable save contract must retain exclusive write/fsync/rename/rollback")


def check_ack_order(ui: str, persistence: str) -> None:
    timer = function_body(ui, "void process_wifi_audit(")
    drain = first_index_any(timer, ("drain_save", "drain_export", "drain_persistence"))
    ack = first_index_any(timer, ("persisted", "saved", "save failed"))
    require(drain >= 0 and ack >= 0,
            "UI timer must drain a save completion and render an ACK")
    require(drain < ack, "save ACK must be rendered only after completion drain")
    require(re.search(r"if\s*\(\s*(?:exported|saved|result)\.ok", timer) is not None,
            "save success ACK must be gated by a successful completion")

    transaction = function_body(persistence, "completion run_transaction(")
    require_before(transaction, "write_all(operations", "operations.fsync(fd)",
                   "write must precede fsync")
    require_before(transaction, "operations.fsync(fd)", "operations.close(fd)",
                   "fsync must precede close")
    require_before(transaction, "operations.close(fd)", "operations.rename(",
                   "close must precede publication")
    require_before(transaction, "operations.rename(", "result.data = request.data;",
                   "payload/ACK data must follow durable publication")
    require("publish(result)" in function_body(persistence,
                                               "bool audit_persistence::pump_one()"),
            "persistence pump must publish the completion")


def check_serial_ui_compatibility(serial: str) -> None:
    require('"ui.type"' in serial,
            "serial bridge must retain the host-testable UI text command")
    require("exec_ui_type" in serial,
            "serial UI text must be forwarded to the UI executor")

    # The executor is allowed to keep the keyboard seam behind the bounded
    # injection helpers.  Verify the transitive path instead of requiring an
    # artificial direct cyberdeck_keyboard_input call in exec_ui_type.
    executor = without_comments(function_body(serial, "dispatch_error exec_ui_type("))
    text_injector = without_comments(
        function_body(serial, "cyberdeck_serial_keyboard::status inject_text_segmented("))
    enter_injector = without_comments(
        function_body(serial, "cyberdeck_serial_keyboard::status inject_enter("))
    text_helper = without_comments(
        function_body(serial, "cyberdeck_serial_keyboard::status inject_text("))
    submit = without_comments(
        function_body(serial, "cyberdeck_serial_keyboard::submit_result serial_keyboard_submit("))
    wait = without_comments(
        function_body(serial, "cyberdeck_serial_keyboard::delivery serial_keyboard_wait("))

    require("inject_text_segmented" in executor and "inject_enter" in executor,
            "serial UI text must use segmented text injection and submit with Enter")
    require("dispatch_error::none" in executor and
            "dispatch_error::fenced" in executor and
            "dispatch_error::internal" in executor,
            "exec_ui_type must preserve the typed dispatch result (none/fenced/internal)")
    require("const auto type_error = exec_ui_type(f.s);" in serial and
            "type_error != dispatch_error::none" in serial and
            '"keyboard input fenced"' in serial,
            "ui.type must propagate the typed exec_ui_type result instead of "
            "dropping the fenced/error outcome")
    require("flow.type_segments" in text_injector and
            "flow.type_segments" in text_helper and
            "inject_special(LV_KEY_ENTER)" in enter_injector,
            "serial text/Enter injection must use the confirmed keyboard session")
    require("cyberdeck_keyboard_submit_token_ex" in submit and
            "cyberdeck_serial_keyboard::submit_result::rejected_fenced" in submit and
            "cyberdeck_serial_keyboard::submit_result::rejected_invalid" in submit,
            "serial submission must keep the typed queued/fenced/invalid result")
    require("cyberdeck_keyboard_wait_token" in wait and
            "cyberdeck_serial_keyboard::delivery::timeout" in wait,
            "serial delivery must wait for the keyboard token and keep timeout typed")
    require("inject_special(LV_KEY_ENTER)" in enter_injector,
            "serial Enter must use the confirmed special-key path")
    require("cyberdeck_keyboard_submit_reporting" not in serial or
            "cyberdeck_keyboard_wait_delivered" not in serial,
            "the retired reporting/wait helpers must not be reintroduced next to "
            "the token-confirmed session path")
    require("wifi audit export" not in without_comments(serial),
            "serial bridge must not reintroduce the retired export command")


def check_wiring() -> None:
    makefile = MAKEFILE.read_text(encoding="utf-8")
    codemap = CODEMAP.read_text(encoding="utf-8")
    require("test_wifi_audit_save.cpp" in makefile,
            "Makefile must register the new behavioral save test")
    require("test_wifi_audit_save_contract.py" in makefile,
            "Makefile must register the structural save contract")
    require("test_wifi_audit_save.cpp" in codemap,
            "code-map.md must map the new save behavioral test")
    require("test_wifi_audit_save_contract.py" in codemap,
            "code-map.md must map the new save structural contract")
    require("process_wifi_audit" in codemap,
            "code-map.md must map the UI audit state gate")
    # The host-test ignore rule targets the extensionless compiled binaries;
    # the source extensions are re-included, so a new test is trackable without
    # a per-file exception.  Assert the real behavior instead of literals.
    # --no-index is required: an already-tracked file is never reported as
    # ignored, so without it these checks would be no-ops.
    for source in ("test_wifi_audit_save.cpp", "test_wifi_audit_save_contract.py"):
        visible = subprocess.run(
            ["git", "check-ignore", "-q", "--no-index", f"tests/host/keymap/{source}"],
            cwd=str(ROOT), capture_output=True).returncode
        require(visible != 0,
                f"new test sources must be trackable despite the host test ignore rule: {source}")
    for artifact in ("test_wifi_audit_save", "test_wifi_audit_save_contract"):
        ignored = subprocess.run(
            ["git", "check-ignore", "-q", "--no-index", f"tests/host/keymap/{artifact}"],
            cwd=str(ROOT), capture_output=True).returncode
        require(ignored == 0,
                f"compiled host-test artifacts must stay ignored: {artifact}")


def main() -> int:
    shell = SHELL.read_text(encoding="utf-8")
    header = SHELL_HEADER.read_text(encoding="utf-8")
    ui = UI.read_text(encoding="utf-8")
    session = SESSION.read_text(encoding="utf-8")
    console = CONSOLE.read_text(encoding="utf-8")
    audit = AUDIT.read_text(encoding="utf-8")
    persistence = PERSISTENCE.read_text(encoding="utf-8")
    persistence_header = PERSISTENCE_HEADER.read_text(encoding="utf-8")
    serial = SERIAL.read_text(encoding="utf-8")
    require("class audit_persistence" in persistence_header,
            "production persistence header must remain the host-testable seam")
    require("cyberdeck_shell_session.h" in ui,
            "the UI facade must include the extracted shell session")
    require("class session" in SESSION_HEADER.read_text(encoding="utf-8"),
            "the session header must declare the host-testable session seam")
    check_parser(shell, audit, header, console)
    check_direct_render(audit)
    check_standard_flow_has_no_io(console)
    check_save_flow_is_explicit(console)
    check_process_wifi_audit_state_gate(ui)
    check_directory_timestamp_and_collision(ui + "\n" + session, audit, persistence)
    check_ack_order(ui, persistence)
    check_serial_ui_compatibility(serial)
    check_wiring()
    print("PASS: simplified Wi-Fi audit save structural contract")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (AssertionError, OSError, UnicodeError) as error:
        print(f"FAIL: {error}")
        raise SystemExit(1)
