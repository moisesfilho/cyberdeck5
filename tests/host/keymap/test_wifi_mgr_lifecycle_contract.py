#!/usr/bin/env python3
"""Structural contract for the complete Wi-Fi manager lifecycle."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
SOURCE = ROOT / "components/cyberdeck/src/apps/wifi/wifi_mgr.cpp"
SYSTEM = ROOT / "components/cyberdeck/src/apps/system/cyberdeck_system_apps.cpp"
HEADER = ROOT / "components/cyberdeck/include/apps/wifi/wifi_mgr.h"


def main() -> int:
    source = SOURCE.read_text(encoding="utf-8")
    system = SYSTEM.read_text(encoding="utf-8")
    header = HEADER.read_text(encoding="utf-8")
    defaults = (ROOT / "sdkconfig.defaults").read_text(encoding="utf-8")
    stop_runner = (ROOT / "components/cyberdeck/src/apps/wifi/"
                   "cyberdeck_wifi_stop_runner.cpp").read_text(encoding="utf-8")
    start_runner = (ROOT / "components/cyberdeck/src/apps/wifi/"
                    "cyberdeck_wifi_start_runner.cpp").read_text(encoding="utf-8")
    hosted_helper = source.index(
        "static esp_err_t wifi_mgr_hosted_transport_prepare_bounded(std::uint32_t budget_ms) {"
    )
    prepare = source[hosted_helper : source.index("esp_err_t wifi_mgr_start")]
    start = source[source.index("esp_err_t wifi_mgr_start") :]
    start_ports_begin = source.index("start_ports make_start_ports()")
    start_ports = source[
        start_ports_begin : source.index(
            "\nstatic esp_err_t wifi_mgr_hosted_transport_prepare_bounded(std::uint32_t budget_ms) {",
            start_ports_begin,
        )
    ]
    stop = source[source.index("esp_err_t wifi_mgr_stop") : source.index("esp_err_t wifi_mgr_start")]
    worker = source[source.index("static void net_worker") : source.index("bool wifi_mgr_is_enabled")]

    assert "wifi_mgr_stop(uint32_t timeout_ms)" in header
    # A maquina de fases agora vive no seam puro; o manager so delega.
    seam = (ROOT / "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_stop_lifecycle.cpp").read_text(encoding="utf-8")
    seam_header = (ROOT / "components/cyberdeck/include/apps/wifi/"
                   "cyberdeck_wifi_stop_lifecycle.h").read_text(encoding="utf-8")
    for state in ("stopped", "starting", "running", "stopping", "quarantined"):
        assert state in seam_header
    for call in ("begin_stop(", "on_join(", "on_quiesce(", "finish_stop("):
        assert call in stop_runner, f"stop runner must delegate {call} to the real seam"
    for call in ("begin_start(", "on_resume(", "on_rollback_join("):
        assert call in start_runner, f"start runner must delegate {call} to the real seam"
    # Sem maquina local: nenhuma atribuicao de fase e nenhum enum proprio.
    assert "lifecycle_state::" not in source and "stop_phase::" not in source
    for assignment in ("s_lifecycle = ", "s_stop_pending = "):
        assert assignment not in source.replace("s_lifecycle == ", "").replace("s_stop_pending == ", "")
    assert "worker_join_pending" in seam_header and "listener_quiesce_pending" in seam_header
    for name in ("net_worker_wake", "net_worker_quiesced", "net_stop_requested"):
        assert name in source
    assert "cyberdeck_wifi_runner::run(" in stop
    assert "s_wifi_event_stop_requested.store(true" in source
    assert "s_net_stop_requested.store(true" in source
    assert "s_connection_token.fetch_add" in source
    assert "++s_scan_generation" in source
    assert stop_runner.index("p.stop_timers(p.context)") < stop_runner.index("p.join_event(p.context")
    assert stop_runner.index("p.join_event(p.context") < stop_runner.index("p.wipe_sensitive(p.context)")
    assert "vTaskDelete(s_net_worker)" not in source
    assert "vTaskDelete(s_wifi_event_worker)" not in source
    assert "xSemaphoreGive(s_net_worker_quiesced)" in worker
    assert worker.index("xSemaphoreGive(s_net_worker_quiesced)") < worker.index("vTaskDelete(NULL)")
    assert "wifi_mgr_stop(k_wifi_lifecycle_timeout_ms)" in system
    assert "start_wifi, stop_wifi, true" in system
    assert "k_wifi_lifecycle_timeout_ms = 8000" in system
    assert "CONFIG_ESP_HOSTED_AUTO_CALL_INIT_BEFORE_APP_MAIN=n" in defaults
    power_on = prepare.index("bsp_feature_enable(BSP_FEATURE_WIFI, true)")
    hosted_init = prepare.index("esp_hosted_init()")
    hosted_connect = prepare.index("esp_hosted_connect_to_slave()")
    wifi_init = start_ports.index("esp_wifi_init(&cfg)")
    assert power_on < hosted_init
    assert "vTaskDelay(pdMS_TO_TICKS(kWifiHostedRailSettleMs))" in prepare[power_on:hosted_init]
    assert hosted_init < hosted_connect
    assert start_ports.index("wifi_mgr_hosted_transport_prepare_bounded(budget_ms)") < wifi_init
    assert "esp_hosted_init failed" in prepare
    assert "esp_hosted_connect_to_slave failed" in prepare
    assert "s_hosted_transport_ready" in prepare
    assert "wifi_mgr_hosted_transport_prepare_bounded(budget_ms)" in start_ports
    assert "stop_remaining_ms() < kWifiHostedRailSettleMs" in prepare

    hosted_stages = (
        (prepare, "power_enable", "bsp_feature_enable(BSP_FEATURE_WIFI, true)"),
        (prepare, "esp_hosted_init", "esp_hosted_init()"),
        (prepare, "connect_to_slave", "esp_hosted_connect_to_slave()"),
        (start_ports, "esp_wifi_init", "esp_wifi_init(&cfg)"),
        (start_ports, "esp_wifi_start", "esp_wifi_start()"),
    )
    for function, stage, invocation in hosted_stages:
        begin = function.index(f"HOSTED_DIAG {'hosted' if function is prepare else 'wifi'} stage={stage} begin")
        call = function.index(invocation)
        end = function.index(f"HOSTED_DIAG {'hosted' if function is prepare else 'wifi'} stage={stage} end")
        assert begin < call < end, f"TEST-DIAG-WIFI-{stage}: logs must bracket the existing API call"
        assert function.count(invocation) == 1, f"TEST-DIAG-WIFI-{stage}: instrumentation must not duplicate the API call"
        assert "result=%s" in function[end : end + 220]
        assert "duration_ms=%lld" in function[end : end + 220] or stage == "power_enable"

    set_config = source[source.index("esp_err_t config_err = esp_wifi_set_config") - 400:
                        source.index("if (config_err != ESP_OK)")]
    assert set_config.count("esp_wifi_set_config(WIFI_IF_STA, &wcfg)") == 1
    assert set_config.index("esp_timer_get_time()") < set_config.index("esp_wifi_set_config")
    assert set_config.index("esp_wifi_set_config") < set_config.index("HOSTED_DIAG wifi stage=set_config")
    assert "result=%s duration_ms=%lld" in set_config
    diagnostic_lines = [line for line in source.splitlines() if "HOSTED_DIAG" in line]
    assert all("password" not in line.lower() and "ssid" not in line.lower()
               for line in diagnostic_lines), "TEST-DIAG-PRIVACY: diagnostic messages must not name credentials"
    assert "esp_wifi_set_config(WIFI_IF_STA, &wcfg);" in source
    # --- Portal SD handoff (NEG-OWNER-WIFI-01..04) -------------------------
    assert "wifi_mgr_quiesce_sd_for_portal(unsigned timeout_ms)" in header
    assert "wifi_mgr_portal_sd_writes_closed(void)" in header
    assert "wifi_mgr_portal_external_sd_writes_blocked(void)" in header
    assert "s_wifi_sink_write_active" not in source
    assert "cyberdeck_wifi_storage_admission" not in source
    assert "sink_scope" not in source
    assert "cyberdeck_wifi_test::portal_predrain portal_predrain;" in source
    assert "std::atomic<bool> connected{false};" in source
    assert "std::atomic<bool> has_ip{false};" in source
    handoff_start = source.index("esp_err_t wifi_mgr_quiesce_sd_for_portal(")
    handoff = source[handoff_start:source.index("\n}", handoff_start)]
    assert handoff.index("xSemaphoreTake(s_wifi_event_mutex") < handoff.index("s_portal_predrain.begin(")
    assert "s_portal_predrain.begin(s_network_epoch.load" in handoff
    assert "s_connected.load" in handoff and "s_has_ip.load" in handoff
    assert handoff.count("s_portal_predrain.observe(") == 2
    assert "portal_predrain_deadline_expired(" in handoff
    assert "ESP_ERR_TIMEOUT" in handoff and "ESP_ERR_INVALID_STATE" in handoff
    for forbidden in ("wifi_mgr_stop(", "esp_wifi_stop(", "bsp_feature_enable", "wipe_sensitive_state("):
        assert forbidden not in handoff, f"handoff must not call {forbidden}"
    worker_body = source[source.index("static void wifi_event_worker"):source.index("static void net_worker")]
    assert "s_portal_predrain.pumps_allowed()" in worker_body
    freeze_guard = worker_body[worker_body.index("s_portal_predrain.pumps_allowed()"):]
    assert freeze_guard.index("pump_producer()") < 400 and freeze_guard.index("pump_persistence()") < 600
    assert "request_ui_notify" in worker_body or "notify_state" in worker_body
    connected_event = source[source.index("case WIFI_EVENT_STA_CONNECTED"):source.index("case WIFI_EVENT_STA_DISCONNECTED")]
    assert "s_network_epoch.fetch_add" in connected_event
    assert "s_portal_predrain.fenced()" in connected_event
    assert connected_event.index("s_portal_predrain.fenced()") < connected_event.index("on_connected(")
    lost_ip = source[source.index("if (event_id == IP_EVENT_STA_LOST_IP)"):]
    lost_ip = lost_ip[:lost_ip.index("static void wifi_event_handler")]
    assert "s_network_epoch.fetch_add" in lost_ip
    assert "s_portal_predrain.note_network_change()" in lost_ip
    got_ip = source[source.index("if (event_id == IP_EVENT_STA_GOT_IP)"):source.index("if (event_id == IP_EVENT_STA_LOST_IP)")]
    assert "s_network_epoch.fetch_add" in got_ip
    guarded = got_ip[got_ip.index("if (!s_portal_predrain.fenced())"):]
    assert guarded.index("admit_got_ip(") < 200, "the GOT_IP producer must stay guarded by the fence"
    assert "admission_result::full" in guarded, "full admission must be diagnosed without claiming acceptance"
    connected_start = source.index("case WIFI_EVENT_STA_CONNECTED:")
    connected = source[connected_start:source.index("case WIFI_EVENT_STA_DISCONNECTED", connected_start)]
    assert "if (!s_portal_predrain.fenced())" in connected, "STA_CONNECTED must guard on_connected by the fence"
    assert connected.index("if (!s_portal_predrain.fenced())") < connected.index("on_connected(")
    # B1 reentry: the freeze is sticky and a repeated call never waits/clears it.
    assert "const bool repeated = !s_portal_predrain.begin(" in handoff
    repeat_branch = handoff[handoff.index("if (repeated)"):]
    assert "s_portal_predrain.observe(" in repeat_branch
    assert "ESP_ERR_INVALID_STATE" in repeat_branch
    # B1: on_retry_timer is also gated by the freeze, not only the pumps.
    retry_pos = worker_body.index("on_retry_timer(")
    retry_guard = worker_body[:retry_pos]
    assert "s_portal_predrain.pumps_allowed() &&" in retry_guard, \
        "on_retry_timer must be guarded by the pump freeze"
    retry_lock = worker_body.rfind("if (xSemaphoreTake(s_wifi_event_mutex", 0, retry_pos)
    retry_critical = worker_body[retry_lock:retry_pos]
    assert "s_portal_predrain.pumps_allowed()" in retry_critical or "s_portal_predrain.fenced()" in retry_critical, \
        "on_retry_timer must re-check freeze/fence inside the event lock"
    rollback_pos = worker_body.index("rollback()")
    rollback_lock = worker_body.rfind("if (xSemaphoreTake(s_wifi_event_mutex", 0, rollback_pos)
    rollback_critical = worker_body[rollback_lock:rollback_pos]
    assert "s_portal_predrain.fenced()" in rollback_critical or "s_portal_predrain.pumps_allowed()" in rollback_critical, \
        "rollback must re-check fence inside the event lock"
    # Every producer/worker entry point listed by NEG-WIFI-B1-01 is fenced or frozen.
    for entry in ("on_connected(", "admit_got_ip(", "pump_producer(", "pump_persistence(", "rollback()"):
        assert entry in source
    connect_body = source[source.index("esp_err_t wifi_mgr_connect("):source.index("esp_err_t wifi_mgr_scan(")]
    assert "s_portal_predrain.fenced()" in connect_body
    external = source[source.index("bool wifi_mgr_portal_external_sd_writes_blocked"):source.index("bool wifi_mgr_portal_network_changed")]
    assert "cyberdeck_sd_io::global_fenced()" in external
    storage = (ROOT / "components/cyberdeck/src/apps/wifi/wifi_storage.cpp").read_text(encoding="utf-8")
    assert "wifi_storage_internal" not in storage and "storage_admission" not in storage
    assert "cyberdeck_sd_io::acquire_global(cyberdeck_sd_io::access::write)" in storage
    assert "cyberdeck_sd_io::acquire_global(cyberdeck_sd_io::access::read)" in storage
    assert "wifi_storage_save_all" in storage and "ESP_ERR_INVALID_STATE" in storage
    print("PASS: TEST-DIAG-WIFI stage order, timing/results, call cardinality and credential-safe logs")
    print("PASS: Wi-Fi manager lifecycle contract")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
