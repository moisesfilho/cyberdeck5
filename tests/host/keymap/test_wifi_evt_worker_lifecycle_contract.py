#!/usr/bin/env python3
"""Structural contract for the safe Wi-Fi start rollback slice."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[3]
SOURCE = ROOT / "components/cyberdeck/src/apps/wifi/wifi_mgr.cpp"
START_RUNNER = ROOT / "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_start_runner.cpp"


def main() -> int:
    source = SOURCE.read_text(encoding="utf-8")
    runner = START_RUNNER.read_text(encoding="utf-8")
    worker = source[source.index("static void wifi_event_worker"):source.index("/* The coordinator is fed")]
    start = source[source.index("esp_err_t wifi_mgr_start"):]
    start_ports_begin = source.index("start_ports make_start_ports()")
    start_ports = source[
        start_ports_begin : source.index(
            "\nstatic esp_err_t wifi_mgr_hosted_transport_prepare_bounded(std::uint32_t budget_ms) {",
            start_ports_begin,
        )
    ]

    assert "wifi_event_worker_wake" in source
    assert "wifi_event_worker_quiesced" in source
    assert "wifi_event_stop_requested" in source
    assert "p.join_event(p.context, remaining())" in runner
    assert "event != join_result::joined" in runner
    assert "seam.on_rollback_join(false)" in runner
    assert "p.join_event = shared.join_event" in start_ports
    assert "return !s_wifi_event_worker_quarantined && s_wifi_event_worker == NULL" in start_ports
    assert "vTaskDelete(s_wifi_event_worker)" not in source
    assert "if (s_wifi_event_stop_requested.load" in worker
    assert "xSemaphoreGive(s_wifi_event_worker_quiesced)" in worker
    assert worker.index("xSemaphoreGive(s_wifi_event_worker_quiesced)") < worker.index("vTaskDelete(NULL)")
    assert "cyberdeck_wifi_runner::run_start(" in start
    assert "rollback_start(" not in start

    print("PASS: Wi-Fi event worker rollback join/quarantine contract")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
