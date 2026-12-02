#!/usr/bin/env python3
"""PRES (A1): presenca tri-state por recurso no failure de cyberdeck_ui_init."""

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
UI = ROOT / "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp"
HDR = ROOT / "components/cyberdeck/include/platform/display/cyberdeck_ui.h"
PORTS_H = ROOT / "components/cyberdeck/include/apps/system/cyberdeck_service_ports.h"
PORTS_CPP = ROOT / "components/cyberdeck/src/apps/system/cyberdeck_service_ports.cpp"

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


def main():
    ui = UI.read_text(encoding="utf-8")
    hdr = HDR.read_text(encoding="utf-8")
    ports_h = PORTS_H.read_text(encoding="utf-8")
    ports_cpp = PORTS_CPP.read_text(encoding="utf-8")

    # PRES-01..03: API minima read-only e tri-state no header publico.
    require(
        "enum class ui_resource_presence" in hdr
        and all(v in hdr for v in ("absent", "present", "unknown")),
        "PRES-01: runtime must expose absent/present/unknown",
    )
    require(
        "struct ui_resource_presence_snapshot" in hdr
        and all(
            f in hdr
            for f in (
                "wifi_listener",
                "keyboard_dispatcher",
                "cat_worker",
                "completion_worker",
            )
        ),
        "PRES-02: snapshot must cover W/K/cat/completion",
    )
    require(
        "bool cyberdeck_ui_resource_presence(ui_resource_presence_snapshot *out);"
        in hdr,
        "PRES-03: read-only snapshot getter must be declared",
    )

    # PRES-04..06: W wrapper tipado, chamando o add real, sem mudar o caller.
    require(
        "esp_err_t wifi_set_state_callback(wifi_state_cb_t callback, void *context);"
        in ports_h,
        "PRES-04: W register wrapper must return esp_err_t",
    )
    require(
        "return wifi_mgr_add_state_callback(callback, context);" in ports_cpp,
        "PRES-05: wrapper must forward the real add result",
    )
    require(
        "wifi_mgr_set_state_callback(callback, context);" not in ports_cpp,
        "PRES-06: wrapper must not use the void/legacy path",
    )

    # PRES-07..10: attempted ANTES e presenca por resultado nos 4 recursos.
    for flag, presence, site in (
        (
            "s_wifi_listener_attempted = true;",
            "s_wifi_listener_presence",
            "wifi_set_state_callback(on_wifi_state, nullptr)",
        ),
        (
            "s_keyboard_attempted = true;",
            "s_keyboard_presence",
            "s_keyboard_dispatch.start(on_keyboard_event, nullptr)",
        ),
        ("s_cat_attempted = true;", "s_cat_presence", "cyberdeck_cat_worker_start("),
        (
            "s_completion_attempted = true;",
            "s_completion_presence",
            "cyberdeck_completion_worker::start(",
        ),
    ):
        require(flag in ui, f"PRES-07: {flag} must exist")
        require(
            ui.index(flag) < ui.index(site),
            f"PRES-08: {flag} must be set BEFORE {site}",
        )
        require(
            presence in ui[ui.index(site) : ui.index(site) + 400],
            f"PRES-09: {presence} must be set at {site}",
        )
    require(
        ui.count("ui_resource_presence::unknown") >= 3,
        "PRES-10: partial-failure stages must publish unknown",
    )

    # PRES-11..14: nunca absent por *_ready=false; snapshot congelado no helper.
    failed = body(ui, "esp_err_t ui_init_failed(esp_err_t error)")
    for field in (
        "s_failure_presence.wifi_listener =",
        "s_failure_presence.keyboard_dispatcher =",
        "s_failure_presence.cat_worker =",
        "s_failure_presence.completion_worker =",
        "s_failure_presence.wifi_listener_attempted =",
        "s_failure_presence.cat_worker_attempted =",
    ):
        require(field in failed, f"PRES-11: ui_init_failed must freeze {field}")
    require(
        "ui_resource_presence::absent"
        not in body(ui, "esp_err_t ui_init_failed(esp_err_t error)"),
        "PRES-12: the failure helper must not classify anything absent",
    )

    # PRES-15..18: nenhum stop/quiesce/deinit/destroy sob o display lock.
    init = body(ui, 'extern "C" esp_err_t cyberdeck_ui_init(void)')
    for forbidden in (
        "destroy_ui_resource_handles(",
        "s_keyboard_dispatch.stop(",
        "cyberdeck_cat_worker_teardown(",
        "cyberdeck_cat_worker_quiesce(",
        "cyberdeck_ui_deinit(",
        "cyberdeck_ui_failure::run(",
    ):
        require(forbidden not in init, f"PRES-15: init must not call {forbidden}")

    # PRES-19..22: semantica de boot preservada (W nao cria exit; K falha; C nao falha init).
    require(
        init.count("return ui_init_failed(") == 14,
        "PRES-19: the 14 signed init exits must remain unchanged",
    )
    wifi_slice = init[init.index("s_wifi_listener_attempted = true;") :]
    wifi_slice = wifi_slice[: wifi_slice.index("}")]
    require(
        "ui_init_failed(" not in wifi_slice,
        "PRES-20: a W register failure must not create a new init exit",
    )
    require(
        "return ui_init_failed(ESP_ERR_NO_MEM);"
        in init[init.index("s_keyboard_attempted = true;") :][:400],
        "PRES-21: a keyboard start failure must still fail the init",
    )
    require(
        "s_cat_worker_ready" in init
        and "ui_init_failed("
        not in init[init.index("s_cat_attempted = true;") :][:400],
        "PRES-22: a false cat/completion start must keep the previous behavior",
    )

    # PRES-23..27: getter copia o snapshot congelado, sem lock/espera.
    getter = body(
        ui,
        'extern "C" bool cyberdeck_ui_resource_presence(ui_resource_presence_snapshot *out)',
    )
    require(
        "*out = s_failure_presence;" in getter and "if (out == nullptr)" in getter,
        "PRES-23: getter must copy the frozen snapshot and reject null",
    )
    for forbidden in ("bsp_display_lock", "xSemaphoreTake", "vTaskDelay", "lv_"):
        require(
            forbidden not in getter,
            f"PRES-24: getter must not block/touch LVGL ({forbidden})",
        )
    require(
        "s_ui_init_failed" in ui and "s_ui_ready = false" in failed,
        "PRES-25: sticky failure flag preserved",
    )
    require(
        re.search(r"if \(!ui_ingress_open\(\)\)", ui) is not None,
        "PRES-26: ingress gate preserved",
    )
    require(
        "ui_resource_presence_snapshot s_failure_presence{};" in ui,
        "PRES-27: frozen snapshot storage must be default-absent",
    )

    # PRES-28: the frozen snapshot is a plain struct copied by a lock-free
    # getter. A reader on another task has no happens-before edge with the
    # writer, and a pre-failure read sees default-absent. Require either an
    # explicit same-task/after-failure contract or atomic publication.
    presence_region = (
        hdr
        + body(ui, 'extern "C" bool cyberdeck_ui_resource_presence')
        + body(ui, "esp_err_t ui_init_failed(esp_err_t error)")
    )
    contract = re.search(
        r"(same task|mesma task|task que executou|task that ran|after (?:the )?(?:init )?failure|apos (?:a )?falha)",
        presence_region,
        re.I,
    )
    atomic = re.search(r"(std::atomic|atomic_flag|published)", presence_region)
    require(
        contract is not None or atomic is not None,
        "PRES-28: failure snapshot needs a same-task/after-failure contract or atomic publication",
    )
    getter = body(ui, 'extern "C" bool cyberdeck_ui_resource_presence')
    require(
        ("s_ui_init_failed" in getter or "published" in getter)
        and "return false;" in getter,
        "PRES-28b: getter must fail closed before the init-error snapshot",
    )
    if contract is not None:
        require(
            re.search(r"cross-task", hdr, re.I) is not None,
            "PRES-28c: the same-task contract must explicitly reject cross-task readers",
        )

    # PRES-29..32: a failed start/register must publish `unknown`, never
    # `absent` (partial ownership is possible; no false absence).
    wifi_at = init.index("s_wifi_listener_attempted = true;")
    wifi_branch = init[wifi_at : wifi_at + 600]
    require(
        "wifi_register == ESP_OK ? ui_resource_presence::present : ui_resource_presence::unknown"
        in wifi_branch,
        "PRES-29: failed W registration must be unknown, not absent",
    )
    keyboard_at = init.index("s_keyboard_attempted = true;")
    keyboard_branch = init[keyboard_at : keyboard_at + 600]
    keyboard_false = keyboard_branch[
        keyboard_branch.index("s_keyboard_dispatch.start") :
    ]
    keyboard_false = keyboard_false[: keyboard_false.index("return ui_init_failed")]
    require(
        "ui_resource_presence::unknown" in keyboard_false,
        "PRES-30: failed keyboard start must be unknown, not absent",
    )
    cat_at = init.index("s_cat_attempted = true;")
    cat_branch = init[cat_at : cat_at + 400]
    require(
        "s_cat_worker_ready ? ui_resource_presence::present : ui_resource_presence::unknown"
        in cat_branch,
        "PRES-31: failed cat start must be unknown, not absent",
    )
    completion_at = init.index("s_completion_attempted = true;")
    completion_branch = init[completion_at : completion_at + 400]
    require(
        "s_completion_worker_ready ? ui_resource_presence::present : ui_resource_presence::unknown"
        in completion_branch,
        "PRES-32: failed completion start must be unknown, not absent",
    )


main()
if failures:
    for failure in failures:
        print(f"FAIL: {failure}")
    raise SystemExit(1)
print("PASS: ui resource presence contract (PRES-01..27)")
