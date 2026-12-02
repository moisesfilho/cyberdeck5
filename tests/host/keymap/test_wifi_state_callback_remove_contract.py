#!/usr/bin/env python3
"""Structural contract for bounded Wi-Fi listener removal and runner handoff."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
MGR_PATH = ROOT / "components/cyberdeck/src/apps/wifi/wifi_mgr.cpp"
REG_HDR_PATH = (
    ROOT
    / "components/cyberdeck/include/apps/wifi/cyberdeck_wifi_state_listener_registry.h"
)
REG_PATH = (
    ROOT
    / "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_state_listener_registry.cpp"
)
HDR_PATH = ROOT / "components/cyberdeck/include/apps/wifi/wifi_mgr.h"
PORTS_PATH = ROOT / "components/cyberdeck/src/apps/system/cyberdeck_service_ports.cpp"
UI_PATH = ROOT / "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp"
STOP_RUNNER_PATH = (
    ROOT / "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_stop_runner.cpp"
)
START_RUNNER_PATH = (
    ROOT / "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_start_runner.cpp"
)

MGR = MGR_PATH.read_text(encoding="utf-8")
REG = REG_PATH.read_text(encoding="utf-8")
REG_HDR = REG_HDR_PATH.read_text(encoding="utf-8")
HDR = HDR_PATH.read_text(encoding="utf-8")
PORTS = PORTS_PATH.read_text(encoding="utf-8")
UI = UI_PATH.read_text(encoding="utf-8")
STOP_RUNNER = STOP_RUNNER_PATH.read_text(encoding="utf-8")
START_RUNNER = START_RUNNER_PATH.read_text(encoding="utf-8")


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


def main() -> int:
    require(
        "wifi_mgr_remove_state_callback_bounded(wifi_state_cb_t cb, void *ctx, uint32_t timeout_ms);"
        in HDR,
        "the bounded remove API must be declared",
    )
    for call in (
        "listeners().add(",
        "listeners().remove_bounded(",
        "listeners().dispatch(",
        "listeners().quiesce_dispatch(",
        "listeners().resume_dispatch()",
    ):
        require(
            call in MGR,
            f"wifi_mgr must delegate to the extracted listener registry: {call}",
        )

    remove = function_body(REG, "remove_result registry::remove_bounded(")
    require(
        "ops_.lock(ops_.context, timeout_ms)" in remove
        and "return remove_result::timeout;" in remove,
        "timeout must return without removing the listener",
    )
    require(
        "dispatch_task_.load(std::memory_order_acquire) == current" in remove
        and "return remove_result::reentrant;" in remove,
        "reentrant removal must fail before taking the nonrecursive lock",
    )
    require(
        remove.index("dispatch_task_.load(std::memory_order_acquire)")
        < remove.index("ops_.lock(ops_.context, timeout_ms)"),
        "reentrancy guard must precede the listener lock",
    )
    require(
        remove.index("ops_.lock(ops_.context, timeout_ms)")
        < remove.index("entry = {};"),
        "listener entry may only be cleared while holding the lock",
    )
    dispatch = function_body(REG, "dispatch_result registry::dispatch(")
    require(
        "dispatch_task_.load(std::memory_order_acquire) == current" in dispatch
        and "dispatch_result::reentrant" in dispatch,
        "nested dispatch must return before taking the registry lock",
    )
    require(
        "std::atomic<void *> dispatch_task_{nullptr};" in REG_HDR,
        "dispatch marker must be atomic",
    )
    require(
        "static constexpr std::size_t capacity = 4;" in REG_HDR,
        "registry capacity must remain four subscribers",
    )
    require(
        "listeners().reset(" not in MGR, "start/stop must preserve registered listeners"
    )

    dispatch_body = function_body(MGR, "void wifi_mgr_process_state_callbacks(void) {")
    require(
        "listeners().dispatching_on_current_task()" in dispatch_body,
        "callback pump must reject recursive dispatch",
    )
    require(
        dispatch_body.index("dispatching_on_current_task()")
        < dispatch_body.index("xQueueReceive("),
        "recursive dispatch guard must run before consuming the coalesced queue",
    )

    stop = function_body(MGR, "esp_err_t wifi_mgr_stop(uint32_t timeout_ms) {")
    start = function_body(MGR, "esp_err_t wifi_mgr_start(void) {")
    require(
        "cyberdeck_wifi_runner::run(" in stop
        and "cyberdeck_wifi_runner::run_start(" in start,
        "manager lifecycle must delegate to the real stop/start runners",
    )
    require(
        "seam.on_quiesce(" in STOP_RUNNER and "seam.finish_stop()" in STOP_RUNNER,
        "stop runner must publish listener ACK and stopped through the shared seam",
    )
    require(
        "p.quiesce_listeners(p.context, remaining_for_quiesce)" in STOP_RUNNER,
        "listener quiesce must receive the shared remaining deadline",
    )
    require(
        STOP_RUNNER.index("seam.on_quiesce(")
        < STOP_RUNNER.index("p.wipe_sensitive(p.context)"),
        "wipe/teardown must follow successful listener quiesce",
    )
    require(
        "p.resume_admission(p.context)" in START_RUNNER
        and START_RUNNER.index("p.discard_snapshot(p.context)")
        < START_RUNNER.index("p.resume_admission(p.context)")
        < START_RUNNER.index("p.publish_state(p.context)"),
        "start must discard stale snapshot before resume and publish after",
    )
    require(
        "rollback(start_outcome::invalid_state, false)" in START_RUNNER,
        "a blocked resume must enter the observed rollback path",
    )

    require(
        "vSemaphoreDelete(s_state_listener_mutex)" not in MGR,
        "the listener mutex must be retained while registry hooks reference it",
    )
    require(
        "vQueueDelete(s_state_callback_queue)" not in MGR,
        "the coalesced listener queue must survive Wi-Fi stop/start",
    )
    require(
        "wifi_mgr_remove_state_callback_bounded(callback, context, timeout_ms);"
        in PORTS,
        "service port must forward the bounded removal",
    )
    require(
        "wifi_set_state_callback(nullptr, nullptr)" not in UI,
        "UI teardown must not use add-as-remove",
    )
    require(
        "wifi_remove_state_callback_bounded(on_wifi_state, nullptr, 0)" in UI,
        "UI teardown must call the real bounded remove",
    )
    teardown = function_body(UI, "bool destroy_ui_resource_handles() {")
    remove_at = teardown.index(
        "wifi_remove_state_callback_bounded(on_wifi_state, nullptr, 0)"
    )
    for marker in (
        "s_keyboard_dispatch.stop();",
        "cyberdeck_cat_worker_teardown();",
        "lv_timer_del(",
        "vQueueDelete(",
        "s_wifi_state_queue",
    ):
        require(
            marker in teardown and teardown.index(marker) > remove_at,
            f"UI teardown must wait for listener removal before {marker!r}",
        )
    require(
        "return false;" in teardown[: teardown.index("s_keyboard_dispatch.stop();")],
        "missing listener ACK must abort before destruction",
    )
    require(
        "wifi_set_state_callback(on_wifi_state, nullptr)" in UI,
        "the UI must register the callback it later removes",
    )

    system_apps = (
        ROOT / "components/cyberdeck/src/apps/system/cyberdeck_system_apps.cpp"
    ).read_text()
    start_wifi = function_body(system_apps, "bool start_wifi() {")
    require(
        "wifi_mgr_add_state_callback" not in start_wifi
        and "wifi_set_state_callback" not in start_wifi,
        "Wi-Fi-only restart must preserve existing listener slots without re-registering",
    )
    require(
        "listener_now_us" in MGR and "esp_timer_get_time()" in MGR,
        "production must bind the monotonic clock hook",
    )
    print("PASS: wifi state callback remove and lifecycle handoff contract")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (AssertionError, ValueError) as error:
        print(f"FAIL: {error}")
        raise SystemExit(1)
