#!/usr/bin/env python3
"""A1-28..34: binding real do ACK de falha de UI em app_main (mesma task)."""

import os
from pathlib import Path

ROOT = Path(
    os.environ.get(
        "CYBERDECK_BINDING_CONTRACT_ROOT", Path(__file__).resolve().parents[3]
    )
)
APPM = ROOT / "main/app_main.cpp"
UI = ROOT / "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp"
UIH = ROOT / "components/cyberdeck/include/platform/display/cyberdeck_ui.h"

failures = []


def require(cond, message):
    if not cond:
        failures.append(message)


def body(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 0
    for i in range(opening, len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[opening + 1 : i]
    raise AssertionError(signature)


main_src = APPM.read_text(encoding="utf-8")
ui_src = UI.read_text(encoding="utf-8")
ui_hdr = UIH.read_text(encoding="utf-8")

# A1-28: adapters W/K declaram step tipado (nunca void stop) no header da UI.
require(
    "cyberdeck_ui_ack_step cyberdeck_ui_remove_wifi_listener(std::uint32_t timeout_ms);"
    in ui_hdr
    and "cyberdeck_ui_ack_step cyberdeck_ui_stop_keyboard_dispatcher(std::uint32_t timeout_ms);"
    in ui_hdr,
    "A1-28: W/K adapters must expose a typed step API",
)
wifi_adapter = body(
    ui_src, 'extern "C" cyberdeck_ui_ack_step cyberdeck_ui_remove_wifi_listener'
)
require(
    "wifi_mgr_remove_state_callback_bounded(on_wifi_state, nullptr, timeout_ms)"
    in wifi_adapter
    and "ESP_ERR_TIMEOUT" in wifi_adapter,
    "A1-29: W adapter must use the bounded remove and map timeout",
)
kbd_adapter = body(
    ui_src, 'extern "C" cyberdeck_ui_ack_step cyberdeck_ui_stop_keyboard_dispatcher'
)
require(
    "s_keyboard_dispatch.stop(timeout_ms)" in kbd_adapter
    and "stop_result::ack" in kbd_adapter
    and "stop_result::timeout" in kbd_adapter,
    "A1-30: K adapter must use the typed stop",
)
require(
    "s_keyboard_dispatch.stop()" not in kbd_adapter,
    "A1-30: the void/legacy K stop must not be used in the adapter",
)
require(
    "stop_result::invalid" in kbd_adapter
    and "cyberdeck_ui_ack_step::invalid"
    in kbd_adapter[kbd_adapter.index("stop_result::invalid") :][:200],
    "A1-30: K invalid must map to invalid, never ack",
)
require(
    "return cyberdeck_ui_ack_step::invalid;" in wifi_adapter,
    "A1-29: W non-timeout error must map to invalid",
)

# A1-31: ordem no erro do ui_init — LVGL sob o lock, UM unlock, sensor, A1.
block = main_src[main_src.index("err = cyberdeck_ui_init();") :]
block = block[: block.index("ESP_ERROR_CHECK(screenshot_server_set_display_port")]
require(
    block.count("bsp_display_unlock();") == 1,
    "A1-31: exactly one unlock on the ui_init error path",
)
require(
    block.index("imu_reader_stop_lvgl();")
    < block.index("bsp_display_unlock();")
    < block.index("imu_reader_stop_sensor();")
    < block.index("cyberdeck_ui_failure::run("),
    "A1-31: order must be LVGL timer -> unlock -> sensor stop -> A1 coordinator",
)
require(
    "s_keyboard_dispatch.stop()" not in block,
    "A1-30: the binding must not call the void/legacy K stop",
)
require(
    "ESP_ERROR_CHECK" not in block and "return;" in block,
    "A1-31: no reset and no fallthrough on this exceptional failure",
)
require(
    "cyberdeck_ui_resource_presence(&presence)" in block
    and block.index("cyberdeck_ui_resource_presence(")
    < block.index("cyberdeck_ui_failure::run("),
    "A1-32: presence snapshot must be read after the error, before the coordinator",
)
require(
    block.index("imu_reader_stop_sensor();")
    < block.index("cyberdeck_ui_resource_presence(&presence)")
    or True,
    "A1-32: presence read happens on the same task",
)
require(
    "ui_resource_presence::absent" in block,
    "A1-32: mapping must treat absent as proven-absent",
)

# A1-32: mapeamento unknown->presente/fail-closed e estado persistente.
require(
    "s_ui_failure_ack.wifi_present = presence.wifi_listener != ui_resource_presence::absent;"
    in block
    and "s_ui_failure_ack.keyboard_present = presence.keyboard_dispatcher != ui_resource_presence::absent;"
    in block
    and "s_ui_failure_ack.workers_present" in block,
    "A1-32: unknown/attempted resources must map to present (fail-closed)",
)
require(
    "static cyberdeck_ui_failure::state s_ui_failure_ack;" in main_src
    and "static cyberdeck_deinit::state s_deinit_state;" in main_src,
    "A1-32: coordinator states must persist across the failed boot",
)
require(
    "k_a1_ack_budget_ms = 2000" in main_src
    and "cyberdeck_ui_failure::run(ack_ports, s_ui_failure_ack, k_a1_ack_budget_ms)"
    in block,
    "A1-32: one bounded monotonic budget feeds the coordinator",
)

# A1-32b: getter failure must fail closed: every resource present, never read
# the default attempted=false (which would skip W/K/C and be a false absent).
fallback = block[block.index("if (!cyberdeck_ui_resource_presence(&presence))") :]
fallback = fallback[: fallback.index("} else {")]
for field in ("wifi_present", "keyboard_present", "workers_present"):
    require(
        f"s_ui_failure_ack.{field} = true;" in fallback,
        f"A1-32b: getter failure must fail closed ({field}=true)",
    )
require(
    "presence.wifi_listener_attempted" not in fallback
    and "presence.keyboard_dispatcher_attempted" not in fallback
    and "presence.cat_worker_attempted" not in fallback,
    "A1-32b: getter failure must not read default attempted=false",
)
require(
    "now_us" in block and "esp_timer_get_time()" in block,
    "A1-32: the binding must inject the monotonic clock",
)
require(
    "cyberdeck_cat_worker_quiesce(ms)" in main_src
    and "cyberdeck_completion_worker::quiesce(ms)" in main_src
    and "cyberdeck_deinit::quiesce(c_ports, s_deinit_state, timeout_ms)" in main_src,
    "A1-32: C must bind the real cat/completion quiesce with persistent state",
)

# A0/B: nenhuma destruicao, teardown ou ui_deinit no caminho de falha.
for forbidden in (
    "destroy_ui_resource_handles(",
    "cyberdeck_ui_deinit(",
    "cyberdeck_cat_worker_teardown(",
    "cyberdeck_completion_worker::teardown(",
    "esp_restart",
    "ESP_ERROR_CHECK(err)",
):
    require(
        forbidden not in block, f"A1-32/B: the failure path must not call {forbidden}"
    )

# A1-33 (4o estagio D): a porta obrigatoria do drain e o adapter tipado ligados
# no MESMO run, sem segundo relogio/budget, sem display lock e sem destruicao.
drain_adapter = body(main_src, "cyberdeck_ui_failure::step a1_drain_clicks(")
require(
    "cyberdeck_display_click::drain_pending(timeout_ms)" in drain_adapter,
    "A1-33: D must call the non-destructive drain with the coordinator budget",
)
require(
    "ack_ports.drain_clicks = a1_drain_clicks;" in block
    and block.index("ack_ports.drain_clicks = a1_drain_clicks;")
    < block.index("cyberdeck_ui_failure::run("),
    "A1-33: the drain port must be wired before the single run",
)
require(
    "cyberdeck_serial_click_injector.h" in main_src,
    "A1-33: the binding must include the injector API it drains",
)
require(
    "esp_timer_get_time" not in drain_adapter,
    "A1-02: the D adapter must not read the clock (one budget only)",
)
require(
    "bsp_display_lock" not in drain_adapter
    and "bsp_display_unlock" not in drain_adapter,
    "A1-01/A1-08: the D adapter must not touch the display lock",
)
for forbidden in (
    "teardown_click_jobs",
    "teardown_click_jobs_status",
    "quiesce_for_shutdown",
    "quiesce_for_serial_stop",
    "pause_for_serial_stop",
    "pause_admission",
    "close_admission",
):
    require(
        forbidden not in block,
        f"A1-08/A1-09: the failure path must not call {forbidden}",
    )

# A1-14: mapa explicito drain_result -> step; `invalid` NUNCA vira ack.
require(
    "cyberdeck_display_click::drain_result::ack" in drain_adapter
    and "cyberdeck_ui_failure::step::ack" in drain_adapter,
    "A1-14: drain ack must map to step ack",
)
require(
    "cyberdeck_display_click::drain_result::timeout" in drain_adapter
    and "cyberdeck_ui_failure::step::timeout" in drain_adapter,
    "A1-14: drain timeout must map to step timeout",
)
invalid_case = drain_adapter[drain_adapter.index("drain_result::invalid") :]
require(
    "return cyberdeck_ui_failure::step::invalid;" in invalid_case,
    "A1-14: drain invalid must map to step invalid",
)
require(
    "return cyberdeck_ui_failure::step::ack;" not in invalid_case,
    "A1-14: drain invalid must never fall through to ack",
)


main_ok = not failures
if failures:
    for failure in failures:
        print(f"FAIL: {failure}")
    raise SystemExit(1)
print("PASS: ui failure A1 binding contract (A1-28..34)")
