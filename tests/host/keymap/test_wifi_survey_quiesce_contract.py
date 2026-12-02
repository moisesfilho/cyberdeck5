#!/usr/bin/env python3
"""Structural wiring contract for the survey export owner quiesce slice.

Validates the REAL `cyberdeck_ui.cpp` / lifecycle seam paths (NEG-SURVEY-QUIESCE-01..11,
TEST-PORTAL-OWNER-SURVEY-01..04).  Every assertion is anchored to the current
production tokens, so deleting a line, moving the durable result after the
queue send, dropping a wake site or calling LVGL from the quiesce fails here.
"""

from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[3]
UI = ROOT / "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp"
LIFECYCLE = (
    ROOT
    / "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_survey_export_lifecycle.cpp"
)
LIFECYCLE_H = (
    ROOT
    / "components/cyberdeck/include/apps/wifi/cyberdeck_wifi_survey_export_lifecycle.h"
)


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


def if_branch(source: str, *fragments: str):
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
        require(closing != -1, "unbalanced if condition")
        condition = source[opening + 1 : closing]
        if not all(fragment in condition for fragment in fragments):
            continue
        body_start = closing + 1
        while body_start < len(source) and source[body_start] in " \t\r\n":
            body_start += 1
        if source[body_start] != "{":
            end = source.index(";", body_start)
            return match.start(), source[body_start : end + 1]
        depth = 0
        for index in range(body_start, len(source)):
            if source[index] == "{":
                depth += 1
            elif source[index] == "}":
                depth -= 1
                if depth == 0:
                    return match.start(), source[body_start + 1 : index]
    return None


def main() -> int:
    ui = UI.read_text()
    lifecycle = LIFECYCLE.read_text()
    lifecycle_h = LIFECYCLE_H.read_text()

    admit = function_body(ui, "admission_result admit(")
    commit = function_body(ui, "bool commit(std::uint32_t token) override")
    enqueue = function_body(ui, "bool enqueue(std::uint32_t token)")
    give_gate = function_body(ui, "bool give_gate(")
    worker = function_body(ui, "void wifi_survey_export_worker(")
    quiesce = function_body(ui, 'extern "C" bool cyberdeck_ui_survey_export_quiesce(')
    init = function_body(ui, "esp_err_t cyberdeck_ui_init(void)")
    wake = function_body(ui, "void survey_export_lifecycle_wake(")
    wait_exit = function_body(ui, "bool survey_export_lifecycle_wait_exit(")
    ops = function_body(ui, "lifecycle &wifi_survey_export_lifecycle() {")

    # --- TEST-PORTAL-OWNER-SURVEY-01: admission/fence live in the lifecycle -----
    require(
        "wifi_survey_export_lifecycle().admit(token)" in admit,
        "port admit must delegate to the lifecycle admission domain",
    )
    require(
        "xQueueSend(" not in admit,
        "port admit must not enqueue outside the lifecycle fence",
    )
    require(
        "wifi_survey_export_lifecycle().commit(token)" in commit,
        "port commit must delegate to the lifecycle fence",
    )
    require(
        "xSemaphoreGive" not in commit,
        "port commit must not give the gate outside the lifecycle fence",
    )
    require(
        "xQueueSend(s_wifi_survey_export_queue" in enqueue,
        "the lifecycle enqueue op must be the real queue producer",
    )
    require(
        "s_wifi_survey_export_port.enqueue("
        in function_body(ui, "bool survey_export_lifecycle_enqueue("),
        "lifecycle enqueue op must call the real port enqueue",
    )
    for op in (
        ".enqueue =",
        ".commit_gate =",
        ".cancel_gate =",
        ".wake_worker =",
        ".wait_worker_exit =",
        ".now_ms =",
    ):
        require(op in ops, f"lifecycle_ops aggregate must wire {op}")

    # --- TEST-PORTAL-OWNER-SURVEY-02: both worker wait points are woken --------
    require(
        "xQueueSend(s_wifi_survey_export_queue, &sentinel" in wake,
        "wake_worker must enqueue the receive sentinel",
    )
    require(
        "give_gate(token, true)"
        in function_body(ui, "bool survey_export_lifecycle_cancel_gate("),
        "cancel_gate must release the gated job with the cancel marker",
    )
    require(
        "xSemaphoreGive(job->start_gate)" in give_gate,
        "the start gate must be released by give_gate",
    )
    lifecycle_quiesce = function_body(lifecycle, "quiesce_result lifecycle::quiesce(")
    require(
        "ops_.cancel_gate" in lifecycle_quiesce
        and "ops_.wake_worker" in lifecycle_quiesce,
        "quiesce must wake both the gated start gate and the receive",
    )
    require(
        "timeout_ms == 0" in lifecycle_quiesce,
        "quiesce must deny a zero budget without touching resources",
    )
    require(
        lifecycle_quiesce.index("timeout_ms == 0")
        < lifecycle_quiesce.index("closed_ = true"),
        "the zero-budget denial must happen before closing the fence",
    )

    # --- TEST-PORTAL-OWNER-SURVEY-03: durable success, independent of the pump -
    require_before(
        worker,
        "lifecycle.persisted(token, result.ok);",
        "xQueueSend(s_wifi_survey_export_results",
        "the I/O ACK must be recorded before the UI result is queued",
    )
    full_queue = if_branch(worker, "xQueueSend(s_wifi_survey_export_results")
    require(full_queue is not None, "worker must handle a full result queue explicitly")
    require(
        "published=durable" in full_queue[1],
        "a full UI queue must keep the durable success visible",
    )
    ok_branch = if_branch(full_queue[1], "result.ok")
    require(
        ok_branch is not None,
        "the full-queue path must distinguish success from failure",
    )
    require(
        "s_wifi_survey_export_failed_token.store" not in ok_branch[1],
        "a durable success must never be converted into a failed token",
    )
    persisted = function_body(lifecycle, "void lifecycle::persisted(")
    require(
        "terminal_ == token_terminal::published" in persisted,
        "persisted must never downgrade a published token",
    )
    require(
        "terminal_ == token_terminal::cancelled" in persisted,
        "persisted must never publish a cancelled token",
    )
    require(
        persisted.index("terminal_ == token_terminal::published")
        < persisted.index("terminal_ = ok ?"),
        "the published guard must precede any new terminal transition",
    )

    # --- TEST-PORTAL-OWNER-SURVEY-03/06: done confirmation before self-delete --
    require_before(
        worker,
        "xSemaphoreGive(s_wifi_survey_export_done)",
        "vTaskDelete(nullptr)",
        "the worker must confirm exit before self-deleting",
    )
    require(
        "vTaskDelete" not in lifecycle_quiesce
        and "vTaskDelete(nullptr)" not in quiesce,
        "the quiesce must never delete the worker task",
    )
    require("vTaskDelete(nullptr)" in worker, "only the worker may self-delete")
    require_before(
        init,
        "xSemaphoreCreateBinary()",
        "xTaskCreate(wifi_survey_export_worker",
        "the done semaphore must exist before the worker task",
    )
    require_before(
        wait_exit,
        "xSemaphoreTake(s_wifi_survey_export_done",
        "s_wifi_survey_export_stopped.store",
        "the stop flag is latched only after the done confirmation",
    )

    # --- TEST-PORTAL-OWNER-SURVEY-04: reinit cannot reopen or duplicate --------
    stopped_guard = if_branch(init, "!s_wifi_survey_export_stopped")
    require(
        stopped_guard is not None,
        "init must guard worker creation with the sticky stopped fence",
    )
    require(
        "s_wifi_survey_export_task == nullptr" in stopped_guard[1]
        and "xTaskCreate(wifi_survey_export_worker" in stopped_guard[1],
        "init must not create a second worker after quiesce",
    )
    require(
        ".store(true, std::memory_order_release)" in wait_exit,
        "the stopped fence must be latched on the done confirmation",
    )
    require(
        "s_wifi_survey_export_stopped.store(false" not in ui,
        "nothing may reopen the stopped fence",
    )
    require(
        "closed_ = false" not in lifecycle,
        "the lifecycle fence is sticky and never reopens",
    )

    # --- NEG-SURVEY-QUIESCE-01/02/10: a commit refused by the fence is terminal ---
    controller = (
        ROOT / "components/cyberdeck/src/apps/wifi/"
        "cyberdeck_wifi_survey_export_controller.cpp"
    ).read_text()
    controller_h = (
        ROOT / "components/cyberdeck/include/apps/wifi/"
        "cyberdeck_wifi_survey_export_controller.h"
    ).read_text()
    confirm = function_body(controller, "admission_result controller::confirm(")
    require(
        "if (!output_.commit(token))" in confirm,
        "confirm must check the commit outcome instead of assuming acceptance",
    )
    require(
        "admission_result::cancelled" in confirm,
        "a refused commit must return the explicit cancelled admission",
    )
    require_before(
        confirm,
        "if (!output_.commit(token))",
        "active_ = true;",
        "the refused-commit branch must run before the token becomes active",
    )
    require(
        "active_ = false;" in confirm.split("if (!output_.commit(token))")[1],
        "a refused commit must reset active_ (never stuck)",
    )
    require(
        "virtual bool commit(std::uint32_t token) = 0;" in controller_h,
        "the port commit must return the gate outcome",
    )
    require(
        "bool commit(std::uint32_t token);" in lifecycle_h,
        "the lifecycle commit must return the gate outcome",
    )
    require(
        "return wifi_survey_export_lifecycle().commit(token);" in commit,
        "the UI commit port must forward the lifecycle outcome",
    )
    require(
        "bool lifecycle::commit(" in lifecycle,
        "the lifecycle commit must be able to refuse the gate",
    )
    require(
        '"fence_active"' in ui, "the shell must map the cancelled admission explicitly"
    )

    # --- boot safety: the done semaphore is created before its guard --------
    done_create = init.index("s_wifi_survey_export_done = xSemaphoreCreateBinary()")
    for match in re.finditer(r"s_wifi_survey_export_done\s*==\s*nullptr", init):
        if "return ESP_ERR_NO_MEM" in init[match.start() : match.start() + 160]:
            require(
                match.start() > done_create,
                "the done semaphore must be created before any fail-closed guard reads it",
            )

    # --- NEG-SURVEY-QUIESCE-05: no LVGL/radio/SD work inside the quiesce ------
    for forbidden in (
        "bsp_display_lock",
        "lv_",
        "render_terminal",
        "append_line",
        "wifi_mgr_stop",
        "xTaskDelete",
        "vTaskDelete",
    ):
        require(
            forbidden not in quiesce, f"the survey quiesce must not use {forbidden!r}"
        )
    require(
        "wifi_survey_export_lifecycle().quiesce(timeout_ms)" in quiesce,
        "the public quiesce must delegate to the lifecycle",
    )
    require(
        "quiesce_result::completed" in quiesce,
        "the public quiesce must report success only on a completed lifecycle quiesce",
    )

    # --- seam header contract ---------------------------------------------------
    for field in (
        "enqueue",
        "commit_gate",
        "cancel_gate",
        "wake_worker",
        "wait_worker_exit",
        "now_ms",
    ):
        require(field in lifecycle_h, f"the lifecycle seam must expose {field!r}")
    require(
        "admission::denied" in lifecycle,
        "admission after the fence must be denied explicitly",
    )
    commit_body = function_body(lifecycle, "bool lifecycle::commit(")
    require(
        "cancel_gate" in commit_body,
        "commit after the fence must wake the gated job with the cancel marker",
    )
    require(
        "commit_gate" not in commit_body.split("cancel_gate")[0],
        "commit after the fence must never give the start gate",
    )
    require(
        "timed_out_ = true" in lifecycle_quiesce, "a quiesce timeout must stay sticky"
    )

    print("wifi survey quiesce contract: PASS")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except AssertionError as error:
        print(f"FAIL: {error}")
        raise SystemExit(1)
