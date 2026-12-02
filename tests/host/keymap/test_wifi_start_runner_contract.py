#!/usr/bin/env python3
"""Structural binding and policy contract for the Wi-Fi start runner."""

from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[3]
MGR = ROOT / "components/cyberdeck/src/apps/wifi/wifi_mgr.cpp"
RUNNER_CPP = ROOT / "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_start_runner.cpp"
RUNNER_H = ROOT / "components/cyberdeck/include/apps/wifi/cyberdeck_wifi_start_runner.h"
RUNNER_COMMON_H = (
    ROOT / "components/cyberdeck/include/apps/wifi/cyberdeck_wifi_runner_common.h"
)
STOP_RUNNER_CPP = (
    ROOT / "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_stop_runner.cpp"
)
WIFI_DOC = ROOT / "docs/WIFI.md"
ARCH_DOC = ROOT / "docs/ARCHITECTURE.pt-BR.md"

failures = []


def require(condition: bool, message: str) -> None:
    if not condition:
        failures.append(message)


def body(source: str, signature: str) -> str:
    begin = source.index(signature)
    opening = source.index("{", begin)
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening + 1 : index]
    raise AssertionError(f"unclosed body: {signature}")


mgr = MGR.read_text(encoding="utf-8")
runner = RUNNER_CPP.read_text(encoding="utf-8")
runner_h = RUNNER_H.read_text(encoding="utf-8")
runner_common_h = RUNNER_COMMON_H.read_text(encoding="utf-8")
budget_match = re.search(
    r"inline constexpr std::uint32_t k_max_budget_ms = (\d+);", runner_common_h
)
require(
    budget_match is not None,
    "START-03: shared budget constant must exist in runner_common.h",
)
budget_ms = int(budget_match.group(1)) if budget_match else 0
budget_doc = f"{budget_ms:,}".replace(",", ".")
stop_runner = STOP_RUNNER_CPP.read_text(encoding="utf-8")
docs = WIFI_DOC.read_text(encoding="utf-8") + ARCH_DOC.read_text(encoding="utf-8")

start = body(mgr, "esp_err_t wifi_mgr_start(void) {")
require(
    start.count("cyberdeck_wifi_runner::run_start(") == 1,
    "START-26: manager start must call run_start exactly once",
)
require(
    "make_start_ports()" in start,
    "START-26: manager start must bind the production ports",
)
require(
    "seam.begin_start(" not in start
    and "seam.on_resume(" not in start
    and "static esp_err_t rollback_start(" not in mgr,
    "START-26: manager must not duplicate lifecycle orchestration",
)
require(
    mgr.count("cyberdeck_wifi_runner::run_start(") == 1,
    "START-26: exactly one production start-runner call site",
)
require(
    "run_start(" not in stop_runner,
    "START-26: stop runner must not duplicate the start path",
)

for symbol in (
    "seam.begin_start(",
    "seam.on_resume(",
    "seam.on_rollback_join(",
    "seam.on_rollback_cleanup(",
    "seam.take_discard_before_resume()",
    "seam.take_publish_after_resume()",
):
    require(
        symbol in runner,
        f"START-26: lifecycle transition must use the shared seam ({symbol})",
    )
require(
    "enum class phase" not in runner_h + runner,
    "START-26: runner must not define a second lifecycle phase machine",
)
require(
    "cyberdeck_wifi_runner::k_max_budget_ms" in start,
    "START-03: production start must use the signed runner budget",
)
require(
    "k_max_budget_ms" in runner and "remaining()" in runner,
    "START-03: runner must clamp and consume the shared remaining budget",
)
require(
    "p.join_event(p.context, remaining())" in runner
    and "p.join_net(p.context, remaining())" in runner,
    "START-03/START-10: rollback joins must consume the shared remaining budget",
)
require(
    "join_event(p.context, 1000)" not in runner
    and "join_net(p.context, 1000)" not in runner,
    "START-03/START-10: rollback joins must not use a fixed 1000 ms budget",
)
require(
    "p.discard_snapshot(p.context)" in runner
    and "xQueueReset(s_state_callback_queue) == pdPASS" in mgr,
    "START-04: queue reset belongs to the checked production port",
)
require(
    "discard_snapshot" in runner
    and runner.index("discard_snapshot")
    < runner.index("resume_admission")
    < runner.index("publish_state"),
    "START-04/05: reset, resume, notify order",
)
require(
    "discard != discard_result::done && discard != discard_result::not_created"
    in runner,
    "START-04: reset failure must abort before resume/notify",
)
require(
    "p.publish_state(p.context)" in runner and "take_publish_after_resume" in runner,
    "START-05/09: notification must be coalesced after successful resume",
)
require(
    runner.count("run_start(") == 1,
    "START-22: runner must not retry a failed start automatically",
)
require(
    "portMAX_DELAY" not in runner and "vTaskDelay(pdMS_TO_TICKS(500))" not in runner,
    "START-03/16: runner must not use unbounded/fixed waits",
)
require(
    "kWifiHostedRailSettleMs" in mgr and "budget_ms < kWifiHostedRailSettleMs" in mgr,
    "START-16: rail settle must be charged to the remaining budget",
)
require(
    "stop_remaining_ms() < kWifiHostedRailSettleMs" in mgr,
    "START-16: rail settle must recheck the shared saldo after power-enable",
)
require(
    mgr.index("stop_remaining_ms() < kWifiHostedRailSettleMs")
    < mgr.index("vTaskDelay(pdMS_TO_TICKS(kWifiHostedRailSettleMs))"),
    "START-16: fail before settling if the shared deadline has expired",
)
require(
    "rollback" in runner_h.lower() and "quarentena" in runner_h.lower(),
    "START-11..15: failure and quarantine policy must be documented in the runner contract",
)
require(
    "B5" in runner_h and "esp_hosted_init" in runner_h and "esp_wifi_start" in runner_h,
    "START-16: unbounded ESP APIs must be explicitly excluded from the deadline claim",
)
require(
    "wifi_mgr_start" in docs
    and "rollback" in docs.lower()
    and f"{budget_doc} ms" in docs,
    "START docs must describe the start/rollback budget and failure behavior",
)

if failures:
    for failure in failures:
        print(f"FAIL: {failure}")
    raise SystemExit(1)
print("PASS: wifi start runner binding and policy contract (START-03..26)")
