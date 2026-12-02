#!/usr/bin/env python3
"""Fail closed when gcovr scope drifts from production C++ sources."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys


# These adapters require ESP-IDF/BSP/FreeRTOS services and have no host
# implementation.  Every other production translation unit must appear in the
# gcovr JSON.  Keep this list deliberately small and review each addition.
ALLOWLIST = {
    "components/cyberdeck/src/apps/bluetooth/ble_mgr.cpp":
        "NimBLE/ESP-Hosted and FreeRTOS adapter",
    "components/cyberdeck/src/apps/wifi/wifi_mgr.cpp":
        "ESP-IDF Wi-Fi/event/NVS adapter",
    "components/cyberdeck/src/apps/wifi/wifi_storage.cpp":
        "BSP/SD-card storage adapter",
    "components/cyberdeck/src/apps/screenshot/screenshot_server.cpp":
        "ESP HTTP server/LVGL adapter",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_launch_esp.cpp":
        "FreeRTOS rtos_ops for the portal launch adapter (semaphores, xTaskCreate, "
        "vTaskDelete(NULL), esp_timer); compiled only under ESP_PLATFORM, so the "
        "host suite exercises the same launch/join/gate logic through the injected "
        "seam in the host-covered cyberdeck_portal_launch_adapter.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_http.cpp":
        "ESP-IDF HTTP server adapter (esp_http_server/esp_random/esp_timer/mbedtls, "
        "LWIP peers, FreeRTOS task): no host implementation. The decisions it calls "
        "live in host-covered pure TUs (cyberdeck_portal_policy, _fat, _upload, "
        "_names, _mdelete) and the route/HTML wiring is pinned by "
        "test_portal_http_contract.py (fence, session/CSRF, no-clobber, verified upload, route table, secret wiping) plus Tab5 validation",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_lifecycle.cpp":
        "ESP-only portal lifecycle worker: FreeRTOS queue/task, esp_timer deadline, "
        "BSP SD mount probe and the 20 owner adapters (serial bridge, HTTP, OTA, "
        "workers, SSH, Wi-Fi, logger, coordinator). Its wiring, ordering and "
        "fail-closed rules are pinned by test_portal_lifecycle_contract.py and the "
        "portal open/close cycle was validated on the Tab5",
    "components/cyberdeck/src/apps/control/cyberdeck_control_server.cpp":
        "ESP HTTP server/NVS/FreeRTOS/LVGL command adapter; the pure protocol "
        "(nonce/HMAC/message/plan) is covered by test_control_protocol and the "
        "wiring by test_control_http_contract.py plus Tab5 validation",
    "components/cyberdeck/src/apps/ota/cyberdeck_ota.cpp":
        "ESP HTTP server/OTA/NVS/FreeRTOS adapter; structural OTA contract and Tab5 tests",
    "components/cyberdeck/src/apps/ssh/ssh_client.cpp":
        "libssh session with ESP-IDF/BSP/FreeRTOS integration",
    "components/cyberdeck/src/apps/system/cyberdeck_service_ports.cpp":
        "thin forwarding to the wifi_mgr/ssh_client/ble_mgr/serial bridge adapters",
    "components/cyberdeck/src/apps/system/cyberdeck_system_apps.cpp":
        "system app composition/lifecycle bound to hardware services; covered by "
        "structural Python contracts (test_system_apps_contract.py, "
        "test_shell_app_contract.py, test_serial_lifecycle_contract.py)",
    "components/cyberdeck/src/apps/editor/cyberdeck_editor_app.cpp":
        "SDK/LVGL application composition; exercised by the editor runtime "
        "structural contract and not host-linkable",
    "components/cyberdeck/src/platform/display/cyberdeck_display_port.cpp":
        "BSP/LVGL capture adapter (bsp_display_lock, lv_snapshot_take); no host build",
    "components/cyberdeck/src/platform/display/cyberdeck_lvgl_dispatch.cpp":
        "BSP/LVGL/FreeRTOS async dispatch adapter (bsp_display_lock, lv_async_call, "
        "FreeRTOS semaphores); the admission ownership machine itself lives in the "
        "host-tested cyberdeck_lvgl_dispatch_state.cpp and the adapter is pinned "
        "structurally by test_display_lock_contract.py plus device validation",
    "components/cyberdeck/src/apps/image/cyberdeck_image_app.cpp":
        "foreground image viewer composition bound to FreeRTOS task/semaphore "
        "lifecycle and the confined storage facade; not host-linkable. The pure "
        "envelope/placement/listing/decode modules and the LVGL view are "
        "host-covered, and test_image_viewer_contract.py pins the manifest, the "
        "registry capacity and the worker/publication rules",
    "components/cyberdeck/src/platform/display/cyberdeck_serial_click_injector.cpp":
        "LVGL display adapter: owns the display lock, widget lookup, click job/delete-event "
        "lifetime and the synthetic LV_EVENT_CLICKED; the app/serial side only passes "
        "coordinates/text and receives a typed result. Host TU is empty (#ifdef ESP_PLATFORM)",
    "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp":
        "LVGL/BSP/FreeRTOS composition adapter; behavior is in host-tested models",
    "components/cyberdeck/src/platform/display/screen_off.cpp":
        "BSP/LVGL/NVS/FreeRTOS adapter",
    "components/cyberdeck/src/platform/input/tab5_keyboard.cpp":
        "BSP/I2C/GPIO/FreeRTOS adapter",
    "components/cyberdeck/src/platform/sensors/imu_reader.cpp":
        "BSP/FreeRTOS sensor adapter",
    "components/cyberdeck/src/platform/sensors/ina226_reader.cpp":
        "BSP/I2C/FreeRTOS sensor adapter",
    "components/cyberdeck/src/platform/sensors/battery_protection.cpp":
        "BSP/expander/NVS adapter",
    "components/cyberdeck/src/platform/sensors/cyberdeck_expander_device.cpp":
        "BSP/esp_io_expander/I2C device owner (bsp_io_expander1_init, "
        "i2c_master_bus_add_device); no host build, pinned structurally by "
        "test_battery_protection_contract.py and behaviorally for the broker "
        "lease by test_expander_broker.cpp",
    "components/cyberdeck/src/platform/usb/cyberdeck_usb_audio_host.cpp":
        "BSP ESP32-P4 USB Host + espressif/usb_host_uac + FreeRTOS adapter "
        "(bsp_usb_host_start, usb_host_*, uac_host_*); no host build or link. "
        "Narrow exception authorized by the user on 2026-11-07 for this "
        "pre-existing TU only: the pure serializer "
        "cyberdeck_usb_audio_json.cpp stays host-covered and "
        "test_usb_audio_host_contract.py pins the wiring, while the UAC "
        "behavior was accepted on the Tab5",
}

FORBIDDEN_ALLOWLIST = {
    "components/cyberdeck/src/apps/bluetooth/cyberdeck_ble_background.cpp",
    "components/cyberdeck/src/apps/shell/cyberdeck_cat_worker.cpp",
    "components/cyberdeck/src/platform/input/cyberdeck_keyboard_dispatch.cpp",
    "components/cyberdeck/src/platform/display/cyberdeck_header_view.cpp",
    "components/cyberdeck/src/platform/display/cyberdeck_terminal_view.cpp",
}

# The app and adapters are exercised by host harnesses linking their real TUs.
# Keep them explicitly required so a lost test target cannot be hidden by a
# coincidental change to source discovery or allowlisting.
REQUIRED_COVERED = {
    "components/cyberdeck/src/apps/image/cyberdeck_image_bmp.cpp",
    "components/cyberdeck/src/apps/image/cyberdeck_image_fit.cpp",
    "components/cyberdeck/src/apps/image/cyberdeck_image_decode.cpp",
    "components/cyberdeck/src/apps/image/cyberdeck_image_list.cpp",
    "components/cyberdeck/src/apps/image/cyberdeck_image_worker_state.cpp",
    "components/cyberdeck/src/platform/display/cyberdeck_image_view.cpp",
    "components/cyberdeck/src/apps/control/cyberdeck_control_upload.cpp",
    "components/cyberdeck/src/apps/control/cyberdeck_control_protocol.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_policy.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_fs.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_names.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_fat.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_mdelete.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_upload.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_handoff.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_close_runner.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_fault_injection.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_launch_adapter.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_input_fence.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_click_gate.cpp",
    "components/cyberdeck/src/apps/serial/cyberdeck_serial_keyboard.cpp",
    "components/cyberdeck/src/apps/control/cyberdeck_control_input.cpp",
    "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_survey_export_lifecycle.cpp",
    "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_state_listener_registry.cpp",
    "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_stop_lifecycle.cpp",
    "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_start_runner.cpp",
    "components/cyberdeck/src/apps/runtime/cyberdeck_deinit_coordinator.cpp",
    "components/cyberdeck/src/apps/runtime/cyberdeck_ui_failure_ack.cpp",
    "components/cyberdeck/src/apps/network/cyberdeck_netdiag_app.cpp",
    "components/cyberdeck/src/apps/network/cyberdeck_netdiag_controller.cpp",
    "components/cyberdeck/src/apps/network/cyberdeck_netdiag_dns_adapter.cpp",
    "components/cyberdeck/src/apps/network/cyberdeck_netdiag_tcp_adapter.cpp",
    "components/cyberdeck/src/apps/network/cyberdeck_netdiag_https_adapter.cpp",
}


def relative_source(path: str, root: Path) -> str:
    candidate = Path(path)
    if not candidate.is_absolute():
        candidate = root / candidate
    return candidate.resolve().relative_to(root.resolve()).as_posix()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--source-root", type=Path, required=True)
    parser.add_argument("--gcovr-json", type=Path, required=True)
    args = parser.parse_args()

    root = args.root.resolve()
    source_root = args.source_root.resolve()
    if not source_root.is_relative_to(root):
        print("coverage scope error: source root is outside repository", file=sys.stderr)
        return 1

    production = {
        path.relative_to(root).as_posix()
        for path in source_root.rglob("*.cpp")
    }
    invalid_allowlist = set(ALLOWLIST) & FORBIDDEN_ALLOWLIST
    outside_allowlist = set(ALLOWLIST) - production
    if invalid_allowlist or outside_allowlist:
        print("coverage scope error: invalid allowlist", file=sys.stderr)
        for path in sorted(invalid_allowlist):
            print(f"  forbidden eligible TU: {path}", file=sys.stderr)
        for path in sorted(outside_allowlist):
            print(f"  outside production source root: {path}", file=sys.stderr)
        return 1

    try:
        report = json.loads(args.gcovr_json.read_text(encoding="utf-8"))
        report_files = report["files"]
        covered = {
            relative_source(entry["file"], root)
            for entry in report_files
        }
    except (OSError, KeyError, TypeError, ValueError, json.JSONDecodeError) as error:
        print(f"coverage scope error: invalid gcovr JSON: {error}", file=sys.stderr)
        return 1

    outside = covered - production
    if outside:
        print("coverage scope error: gcovr JSON contains files outside production scope:", file=sys.stderr)
        for path in sorted(outside):
            print(f"  {path}", file=sys.stderr)
        return 1

    missing = production - covered - set(ALLOWLIST)
    missing_required = REQUIRED_COVERED - covered
    allowlisted_and_covered = set(ALLOWLIST) & covered
    if allowlisted_and_covered:
        print("coverage scope error: allowlisted TUs are covered and must be removed from allowlist:", file=sys.stderr)
        for path in sorted(allowlisted_and_covered):
            print(f"  {path}: {ALLOWLIST[path]}", file=sys.stderr)
        return 1
    if missing or missing_required:
        print("coverage scope error: production TUs missing from gcovr JSON:", file=sys.stderr)
        for path in sorted(missing | missing_required):
            print(f"  {path}", file=sys.stderr)
        return 1

    print(f"coverage scope OK: {len(covered)} covered, {len(ALLOWLIST)} hardware allowlisted")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
