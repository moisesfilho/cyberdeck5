#!/usr/bin/env python3
"""Structural contract of the production portal lifecycle wiring.

The pure handoff orchestrator guarantees step order; this contract covers what
only the glue can get wrong: every injected port is wired to a real owner,
close runs the listener stop before the SD reopen, restoration happens only
after the gate reopened, the UI ports keep LVGL out of the worker, and the
one-shot handoff is not offered twice.
"""

from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[3]
LIFECYCLE = ROOT / "components/cyberdeck/src/apps/portal/cyberdeck_portal_lifecycle.cpp"
HEADER = ROOT / "components/cyberdeck/include/apps/portal/cyberdeck_portal_lifecycle.h"
UI = ROOT / "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp"
APP = ROOT / "components/cyberdeck/src/apps/portal/cyberdeck_portal_app.cpp"


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def body(source: str, marker: str) -> str:
    start = source.find(marker)
    require(start >= 0, f"missing {marker}")
    opening = source.find("{", start)
    require(opening >= 0, f"missing body for {marker}")
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening : index + 1]
    raise AssertionError(f"unterminated body for {marker}")


def before(source: str, first: str, second: str, message: str) -> None:
    require(first in source, f"missing {first!r}")
    require(second in source, f"missing {second!r}")
    require(source.index(first) < source.index(second), message)


Fault_gate = "#if CONFIG_CYBERDECK_PORTAL_FAULT_INJECTION"


def fault_blocks(source: str) -> list[str]:
    """Bodies of every `#if CONFIG_CYBERDECK_PORTAL_FAULT_INJECTION` block."""
    blocks: list[str] = []
    index = 0
    while True:
        start = source.find(Fault_gate, index)
        if start < 0:
            return blocks
        end = source.find("#endif", start)
        require(end >= 0, "an injection block without its #endif")
        blocks.append(source[start:end])
        index = end


def main() -> int:
    lifecycle = LIFECYCLE.read_text(encoding="utf-8")
    header = HEADER.read_text(encoding="utf-8")
    ui = UI.read_text(encoding="utf-8")
    app = APP.read_text(encoding="utf-8")

    # --- header contract ---------------------------------------------------
    for name in (
        "show_preparing",
        "show_active",
        "show_failed",
        "finish_close",
        "local_address",
        "open_allowed",
        "report",
        "restore_normal",
    ):
        require(name in header, f"the ui_ports must declare {name}")
    require(
        "bool request_open();" in header and "bool request_close();" in header,
        "the lifecycle must expose the non-blocking commands",
    )

    # --- every handoff port is wired to a real owner -----------------------
    ports = body(lifecycle, "handoff::ports build_ports() {")
    expected = {
        "input_fence": "cyberdeck_ui_portal_input_fence(",
        "serial_stop": "cyberdeck_display_click::admission_paused(",
        "http_phase1_fence": "screenshot_server_close_normal_admission(",
        "http_phase2_stop": "screenshot_server_stop(",
        "ota_quiesce": "cyberdeck_ota::quiesce_for_portal(",
        "image_quiesce": "cyberdeck_image::global_application().quiesce(",
        "music_quiesce": "cyberdeck_music::global_application().poweroff_quiesce(",
        "cat_quiesce": "cyberdeck_cat_worker_pause_for_portal(",
        "completion_quiesce": "cyberdeck_completion_worker::pause_for_portal(",
        "survey_export_quiesce": "cyberdeck_ui_survey_export_quiesce(",
        "audit_save_drain": "cyberdeck_ui_audit_save_drain(",
        "audit_quiesce": "cyberdeck_ui_audit_quiesce(",
        "ssh_disconnect": "ssh_disconnect_and_wait(",
        "time_sync_stop": "cyberdeck_time_sync_stop(",
        "wifi_predrain": "wifi_mgr_quiesce_sd_for_portal(",
        "event_log_quiesce": "event_log_portal_pause(",
        "begin_close": "begin_close_global(",
        "drain": "drain_global(",
        "recheck": "bsp_sdcard_get_handle(",
        "now_us": "esp_timer_get_time(",
        "launch": "port_launch",
    }
    port_functions = {}
    for port, owner in expected.items():
        match = re.search(rf"ports\.{port} = (\w+);", ports)
        require(match is not None, f"port {port} must be assigned")
        port_functions[port] = match.group(1)
    for port, owner in expected.items():
        if port == "launch":
            continue  # the launch port is itself the owner symbol
        function = body(lifecycle, f"{port_functions[port]}(")
        require(owner in function, f"port {port} must call {owner}")

    # The recheck runs after the drain: it must see a mounted card and must not
    # treat a persistence failure as success.
    require(
        "persistence_failed_global()" in lifecycle,
        "the recheck must refuse a persistence failure",
    )

    # --- one global deadline and one sequence ------------------------------
    require(
        "k_open_budget_us" in lifecycle
        and "request(build_ports(), k_open_budget_us)" in lifecycle,
        "the handoff must use one explicit budget",
    )
    require(
        "remaining_ms(remaining_us)" in lifecycle,
        "ports must convert the remaining budget, never a new window",
    )
    request_open_body = body(lifecycle, "bool request_open() {")
    require(
        "s_ports.open_allowed(" in request_open_body,
        "the command must refuse before printing 'preparing' when the UI is busy",
    )
    require(
        's_ports.report(s_ports.context, "portal: feche o dialogo aberto' in lifecycle,
        "a post-preflight refusal must explain itself on the terminal",
    )
    require(
        "s_orchestrator.current_state() == handoff::state::running"
        in request_open_body,
        "a new open must be refused while a sequence is running",
    )
    require(
        "xQueueSend(s_queue, &value, 0)" in request_open_body,
        "request_open must only enqueue, never run the sequence inline",
    )
    rearm = body(lifecycle, "void rearm_sequence() {")
    require(
        "s_orchestrator.reset()" in rearm and "s_fence_owner = 0" in rearm,
        "a clean close must rearm exactly one more sequence",
    )
    require(
        "global_normal_access_ready()" in rearm,
        "rearming requires the normal SD gate reopened",
    )
    require(
        lifecycle.count("rearm_sequence()") == 3,
        "both close paths (success and rollback) must rearm",
    )

    # --- open finalization -------------------------------------------------
    finalize = body(lifecycle, "bool finalize_open() {")
    before(
        finalize,
        "issue_portal_grant_global(",
        "http::start(",
        "the grant must exist before the listener starts",
    )
    before(
        finalize,
        "http::start(",
        "s_ports.show_active",
        "the code may be shown only after the listener is live",
    )
    require(
        "std::memset(code, 0, sizeof(code))" in finalize,
        "the six-character code must be wiped after use",
    )

    # --- close ordering ----------------------------------------------------
    attempt = body(
        lifecycle,
        "close_policy::outcome attempt_close(bool rollback, bool announce = true) {",
    )
    before(
        attempt,
        "http::stop()",
        "reopen_gate()",
        "the portal listener must stop before the SD gate reopens",
    )
    before(
        attempt,
        "reopen_gate()",
        "restore_owners()",
        "owners may only be restored after the normal gate reopened",
    )
    require(
        "close_policy::evaluate(stopped, reopened, restored, surface)" in attempt,
        "the close outcome must come from the tested recovery policy",
    )
    require(
        "finish_surface_bounded()" in attempt,
        "the surface must be closed before the policy can complete",
    )
    # A persistent owner-restore failure must not write one detail line per
    # automatic retry: the report inside attempt_close is gated by `announce`.
    require(
        "if (announce && s_ports.report != nullptr)" in attempt,
        "the owner-detail report must be silenced on automatic retries",
    )
    surface = body(lifecycle, "bool finish_surface_bounded() {")
    require(
        "s_ports.finish_close(s_ports.context)" in surface
        and "for (int attempt" in surface,
        "the surface close must be attempted more than once",
    )
    require(
        "release_portal()" not in surface and "mark_closed" not in surface,
        "closing the surface must never release the app by itself",
    )
    close = body(lifecycle, "void close_portal(bool announce = true) {")
    require(
        "attempt_close(false, announce)" in close,
        "close_portal must forward its announce flag to the close attempt",
    )
    before(
        close,
        "if (action == close_runner::action::release)",
        "release_portal()",
        "a pending close must not finish the portal",
    )
    before(
        close,
        "if (action == close_runner::action::release)",
        "rearm_sequence()",
        "a pending close must never rearm a new sequence",
    )
    pending = close[close.index("if (action == close_runner::action::release)") :]
    require(
        "show_failed_bounded()" in pending and "retry_message" in pending,
        "a pending close must retry the surface transition and explain itself",
    )
    require(
        "if (s_ports.show_failed(s_ports.context))" in lifecycle,
        "the pending surface must be confirmed, not fire-and-forget",
    )
    require(
        "mark_closed" not in pending,
        "the app service must stay unreleased while the close is pending",
    )
    rollback = body(lifecycle, "void fail_and_close() {")
    before(
        rollback,
        "retry_message(outcome)",
        "return;",
        "a failed rollback must return before releasing the service",
    )
    require(
        "mark_closed" not in rollback and "release_portal()" in rollback,
        "the rollback path releases the service only through release_portal",
    )
    release = body(lifecycle, "void release_portal() {")
    require(
        "mark_closed()" in release and "s_portal_active.store(false" in release,
        "release_portal is the single point that releases the portal",
    )
    require(
        "finish_close(s_ports.context)" not in release,
        "the surface is closed before the app is released, never as part of it",
    )

    reopen = body(lifecycle, "bool reopen_gate() {")
    before(
        reopen,
        "reopen_after_portal_global(",
        "abort_portal_close_global(",
        "the revoked-grant path must be tried before the pre-grant rollback",
    )

    restore = body(lifecycle, "bool restore_owners() {")
    require(
        "global_normal_access_ready()" in restore,
        "restoration must prove the gate is OPEN first",
    )
    require(
        "s_quiesced.load() & k_quiesced_log" in restore
        and "s_quiesced.load() & k_quiesced_cat" in restore,
        "restoration must act only on owners that were actually stopped",
    )
    require(
        "event_log_portal_resume(k_log_resume_timeout_ms)" in restore
        and "k_log_resume_attempts" in lifecycle,
        "the persistent log must retry the resume call itself, not only its file open",
    )
    require(
        "resume(k_quiesced_log, logged" in restore,
        "a paused logger keeps the close pending: only this call turns logging back on",
    )
    require(
        "if (complete)" in restore and "return complete;" in restore,
        "an incomplete restoration must report itself and keep its bookkeeping",
    )
    require(
        restore.count("resume(k_quiesced_") >= 5 and "resume_confirmed(" in restore,
        "every required owner must be confirmed before the close completes",
    )
    before(
        restore,
        "event_log_portal_resume(",
        "wifi_mgr_resume_sd_after_portal(",
        "the logger resumes before the Wi-Fi pump reuses the SD",
    )
    before(
        restore,
        "cyberdeck_ota::resume_after_portal()",
        "screenshot_server_reopen_normal_admission(",
        "OTA resumes before the normal HTTP listener",
    )
    before(
        restore,
        "s_ports.restore_normal",
        "cyberdeck_display_click::resume_after_serial_start()",
        "the synthetic click admission reopens last",
    )
    require(
        "bridge_start" not in restore and "bridge_stop" not in lifecycle,
        "the USB bridge must stay alive: it is the out-of-band recovery channel",
    )

    # A failed handoff must roll back through the same confirmed close path.
    failed = body(lifecycle, "void fail_and_close() {")
    require(
        "attempt_close(true)" in failed,
        "a failed handoff must roll back through the shared close attempt",
    )
    require(
        "release_portal()" in failed,
        "the rollback releases the app service only through the confirmed finish",
    )

    # --- worker task owns the sequence, never the LVGL task ----------------
    task = body(lifecycle, "void lifecycle_task(void *) {")
    require(
        "open_portal()" in task and "close_portal()" in task,
        "the worker must be the only caller of the sequences",
    )
    require(
        "s_close_runner.due(now_ms())" in task,
        "a pending close must be retried by the worker on idle ticks",
    )
    retry = task[task.index("s_close_runner.due(") :]
    require(
        "close_portal(false);" in retry,
        "the idle retry must run the same close sequence, without re-announcing it",
    )
    require(
        "close_portal(true)" in lifecycle or "close_portal();" in lifecycle,
        "an explicit close must keep announcing its failure",
    )
    # --- diagnostics fault injection stays out of a release build ----------
    kconfig = (ROOT / "components/cyberdeck/Kconfig").read_text(encoding="utf-8")
    require(
        "config CYBERDECK_PORTAL_FAULT_INJECTION" in kconfig,
        "the close-fault injection must be a Kconfig option",
    )
    option = kconfig[kconfig.index("config CYBERDECK_PORTAL_FAULT_INJECTION") :]
    option = option[: option.index("endmenu") if "endmenu" in option else len(option)]
    require(
        "default n" in option,
        "the injection must default to off: a release build cannot expose it",
    )
    attempt_hooks = [
        b
        for b in fault_blocks(lifecycle)
        if all(token in b for token in ("gate::listener", "gate::surface"))
    ]
    require(
        len(attempt_hooks) == 1,
        "the gate override must live in exactly one guarded block",
    )
    for expected in ("gate::listener", "gate::gate", "gate::restore", "gate::surface"):
        require(
            expected in attempt_hooks[0],
            f"the injection must be able to fail every gate ({expected})",
        )
    require(
        any("debug_arm_close_fault(" in b for b in fault_blocks(header)),
        "the diagnostics entry point must be guarded in the header too",
    )
    bridge = (
        ROOT / "components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp"
    ).read_text(encoding="utf-8")
    require(
        any('"portal.debug_fail"' in b for b in fault_blocks(bridge)),
        "the serial command must exist only inside the guarded block",
    )
    require(
        bridge.count('"portal.debug_fail"') == 2,
        "the serial command needs exactly one allowlist entry and one handler",
    )
    require(
        "s_close_runner.publish(outcome" in lifecycle,
        "every close attempt must publish its outcome for the retry decision",
    )
    # The outcome must be published on BOTH paths of a close, before the branch:
    # a retry that finally confirms has to clear the pending state, otherwise the
    # worker keeps retrying and can close the next portal opened in this boot.
    for marker in (
        "void close_portal(bool announce = true) {",
        "void fail_and_close() {",
    ):
        publish = body(lifecycle, marker)
        before(
            publish,
            "s_close_runner.publish(outcome",
            "if (",
            f"{marker} must publish its outcome before branching",
        )
        require(
            publish.count("s_close_runner.publish(outcome") == 1,
            f"{marker} must publish the outcome exactly once",
        )
        require(
            "close_policy::outcome::complete" not in publish,
            f"{marker} must publish the real outcome, never a hardcoded complete",
        )
    opened = body(lifecycle, "bool finalize_open() {")
    require(
        "s_close_runner.clear(now_ms())" in opened,
        "an active portal must not inherit a pending close from a previous session",
    )
    require("s_stopping.load" in task, "the worker must honor the deinit fence")
    code = re.sub(r"/\*.*?\*/", "", lifecycle, flags=re.S)
    for forbidden in ("lv_", "esp_lvgl_port", "lvgl.h"):
        require(
            forbidden not in code, f"the lifecycle must stay free of LVGL ({forbidden})"
        )

    start = body(lifecycle, "bool start(const ui_ports &ports) {")
    require(
        "show_preparing == nullptr" in start and "restore_normal == nullptr" in start,
        "start must refuse a partial port set",
    )

    stop = body(lifecycle, "void stop() {")
    require(
        "s_portal_active.load" in stop and "s_open_in_flight.load" in stop,
        "deinit must refuse to tear down a running portal",
    )
    require("3000" in stop, "the deinit join must stay bounded")

    # --- UI integration ----------------------------------------------------
    allowed = body(ui, "bool portal_open_allowed(void *)")
    require(
        "s_ota_visible" in allowed
        and "s_portal_visible" in allowed
        and "s_menu" in allowed,
        "the preflight must see the OTA modal, an open portal and the content root",
    )
    require(
        "cyberdeck_portal::lifecycle::start(s_portal_lifecycle_ports)" in ui,
        "the UI must start the lifecycle with its ports",
    )
    require(
        "bind_open(&cyberdeck_portal::lifecycle::request_open)" in ui,
        "the app command must reach the lifecycle queue",
    )
    require(
        "view_ui::bind_close(&cyberdeck_portal::lifecycle::request_close)" in ui,
        "the physical Fechar must reach the lifecycle queue",
    )
    for lock, signature in (
        ("portal_show_preparing", "bool portal_show_preparing(void *)"),
        ("portal_show_active", "bool portal_show_active(void *, const char *address"),
        ("portal_finish_close", "bool portal_finish_close(void *)"),
    ):
        callback = body(ui, signature)
        require(
            "bsp_display_lock" in callback and "bsp_display_unlock()" in callback,
            f"{lock} must own the display lock",
        )
    restore_ui = body(ui, "bool portal_restore_normal(void *)")
    require(
        "cyberdeck_cat_worker_start(" in restore_ui
        and "cyberdeck_completion_worker::start(" in restore_ui,
        "the UI must restart both shell workers",
    )
    before(
        restore_ui,
        "s_cat_worker_ready = cyberdeck_cat_worker_start(",
        "resume_after_restore(",
        "the input fence may release only after the workers restart",
    )
    require(
        "cyberdeck_portal::lifecycle::stop()"
        in body(ui, 'extern "C" void cyberdeck_ui_deinit(void) {'),
        "deinit must stop the lifecycle",
    )

    # --- the app still owns the exclusivity flag ---------------------------
    require(
        "portal: exclusive SD handoff unavailable" in app,
        "the app must keep its typed refusal when no lifecycle exists",
    )

    print("PASS: portal lifecycle wiring contract")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
