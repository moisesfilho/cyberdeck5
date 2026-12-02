#!/usr/bin/env python3
"""Behavioral tests for the fail-closed production coverage scope guard."""
from __future__ import annotations

import contextlib
import io
import json
import subprocess
import tempfile
from pathlib import Path
import runpy
import importlib.util
import sys

ROOT = Path(__file__).resolve().parents[3]
GUARD = ROOT / "tools/coverage_scope_guard.py"
_GUARD_SOURCE = runpy.run_path(str(GUARD))
ALLOWLIST = _GUARD_SOURCE["ALLOWLIST"]
FORBIDDEN_ALLOWLIST = _GUARD_SOURCE["FORBIDDEN_ALLOWLIST"]
# Production source root used by the CI invocation of the guard
# (.github/workflows/quality-gate.yml: --source-root components/cyberdeck/src).
SOURCE_ROOT = ROOT / "components/cyberdeck/src"

# The hardware/ESP-IDF adapters allowlisted before this change.  They stay
# allowlisted; this list only pins what must NOT disappear silently.
PRE_EXISTING_ALLOWLIST = frozenset({
    "components/cyberdeck/src/apps/bluetooth/ble_mgr.cpp",
    "components/cyberdeck/src/apps/screenshot/screenshot_server.cpp",
    "components/cyberdeck/src/apps/ssh/ssh_client.cpp",
    "components/cyberdeck/src/apps/wifi/wifi_mgr.cpp",
    "components/cyberdeck/src/apps/wifi/wifi_storage.cpp",
    "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp",
    "components/cyberdeck/src/platform/display/screen_off.cpp",
    "components/cyberdeck/src/platform/input/tab5_keyboard.cpp",
    "components/cyberdeck/src/platform/sensors/battery_protection.cpp",
    "components/cyberdeck/src/platform/sensors/imu_reader.cpp",
    "components/cyberdeck/src/platform/sensors/ina226_reader.cpp",
})

# Adapters with no host build; the recovery adapter now has a host runtime test.
NEWLY_ALLOWLISTED = frozenset({
    "components/cyberdeck/src/apps/ota/cyberdeck_ota.cpp",
    "components/cyberdeck/src/apps/system/cyberdeck_service_ports.cpp",
    "components/cyberdeck/src/apps/system/cyberdeck_system_apps.cpp",
    "components/cyberdeck/src/platform/display/cyberdeck_display_port.cpp",
    "components/cyberdeck/src/apps/editor/cyberdeck_editor_app.cpp",
    "components/cyberdeck/src/platform/display/cyberdeck_lvgl_dispatch.cpp",
    "components/cyberdeck/src/platform/sensors/cyberdeck_expander_device.cpp",
    "components/cyberdeck/src/apps/control/cyberdeck_control_server.cpp",
    "components/cyberdeck/src/apps/image/cyberdeck_image_app.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_launch_esp.cpp",
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_lifecycle.cpp",
    # esp_http_server/LWIP/FreeRTOS adapter; its fence, session/CSRF, no-clobber
    # and verified-upload wiring is pinned by test_portal_http_contract.py.
    "components/cyberdeck/src/apps/portal/cyberdeck_portal_http.cpp",
    "components/cyberdeck/src/platform/display/cyberdeck_serial_click_injector.cpp",
})

# The pre-existing USB Host/UAC hardware adapter. It is the single TU covered
# by the narrow, user-authorized exception of 2026-11-07: it includes BSP,
# esp_err/esp_timer, FreeRTOS and usb_host/uac_host and cannot link on the host.
USB_AUDIO_HOST = "components/cyberdeck/src/platform/usb/cyberdeck_usb_audio_host.cpp"
USB_AUDIO_JSON = "components/cyberdeck/src/platform/usb/cyberdeck_usb_audio_json.cpp"
USB_AUDIO_ALLOWLIST = frozenset({USB_AUDIO_HOST})

# The reviewed allowlist as a whole.  The counterfactual fixtures below build
# their tree from this set instead of the live ALLOWLIST so each scenario
# exercises the guard itself and cannot be masked by allowlist drift (drift is
# the exclusive job of TEST-COV-001..005).
REVIEWED_ALLOWLIST = {path: f"fixture stub for {path}"
                      for path in PRE_EXISTING_ALLOWLIST | NEWLY_ALLOWLISTED
                      | USB_AUDIO_ALLOWLIST}

# TUs that must never be allowlisted, whatever else changes.
REQUIRED_FORBIDDEN = frozenset({
    "components/cyberdeck/src/apps/bluetooth/cyberdeck_ble_background.cpp",
    "components/cyberdeck/src/apps/shell/cyberdeck_cat_worker.cpp",
    "components/cyberdeck/src/platform/input/cyberdeck_keyboard_dispatch.cpp",
    "components/cyberdeck/src/platform/display/cyberdeck_header_view.cpp",
    "components/cyberdeck/src/platform/display/cyberdeck_terminal_view.cpp",
})

# Host-linkable translation units covered by the host suite: they must always
# be reported by gcovr, never allowlisted.
DEMO_APP = "components/cyberdeck/src/apps/demo/cyberdeck_demo_app.cpp"
EDITOR_VIEW = "components/cyberdeck/src/platform/display/cyberdeck_editor_view.cpp"
MUSIC_VIEW = "components/cyberdeck/src/platform/display/cyberdeck_music_view.cpp"
ELIGIBLE = "components/cyberdeck/src/apps/pure.cpp"
NETDIAG_APP = "components/cyberdeck/src/apps/network/cyberdeck_netdiag_app.cpp"
WIFI_START_RUNNER = "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_start_runner.cpp"
REQUIRED_COVERED = frozenset({
    NETDIAG_APP,
    "components/cyberdeck/src/apps/network/cyberdeck_netdiag_controller.cpp",
    "components/cyberdeck/src/apps/network/cyberdeck_netdiag_dns_adapter.cpp",
    "components/cyberdeck/src/apps/network/cyberdeck_netdiag_tcp_adapter.cpp",
    "components/cyberdeck/src/apps/network/cyberdeck_netdiag_https_adapter.cpp",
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
    "components/cyberdeck/src/apps/image/cyberdeck_image_bmp.cpp",
    "components/cyberdeck/src/apps/image/cyberdeck_image_fit.cpp",
    "components/cyberdeck/src/apps/image/cyberdeck_image_decode.cpp",
    "components/cyberdeck/src/apps/image/cyberdeck_image_list.cpp",
    "components/cyberdeck/src/apps/image/cyberdeck_image_worker_state.cpp",
    "components/cyberdeck/src/platform/display/cyberdeck_image_view.cpp",
    "components/cyberdeck/src/apps/control/cyberdeck_control_upload.cpp",
})


def run(root: Path, source_root: Path, report: Path) -> int:
    return subprocess.run(
        ["python3", str(GUARD), "--root", str(root), "--source-root",
         str(source_root), "--gcovr-json", str(report)], check=False,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True).returncode


def load_guard():
    """Load a private copy of the guard module so ALLOWLIST can be replaced."""
    spec = importlib.util.spec_from_file_location("coverage_scope_guard_test", GUARD)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


def run_with_forbidden_allowlist(root: Path, source_root: Path, report: Path,
                                forbidden: str) -> int:
    module = load_guard()
    module.ALLOWLIST = dict(module.ALLOWLIST)
    module.ALLOWLIST[forbidden] = "must never be allowlisted"
    old = sys.argv
    sys.argv = [str(GUARD), "--root", str(root), "--source-root", str(source_root),
                "--gcovr-json", str(report)]
    try:
        return module.main()
    finally:
        sys.argv = old


def run_guard(root: Path, source_root: Path, report: Path,
              allowlist: dict[str, str]) -> tuple[int, str]:
    """Run the guard against `allowlist` and capture its diagnostics."""
    module = load_guard()
    module.ALLOWLIST = dict(allowlist)
    old = sys.argv
    sys.argv = [str(GUARD), "--root", str(root), "--source-root", str(source_root),
                "--gcovr-json", str(report)]
    output = io.StringIO()
    try:
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
            code = module.main()
    finally:
        sys.argv = old
    return code, output.getvalue()


def production_sources(root: Path, source_root: Path) -> set[str]:
    return {path.relative_to(root).as_posix() for path in source_root.rglob("*.cpp")}


def make_fixture(tmp: Path, allowlist) -> tuple[Path, Path, Path]:
    """Build a temporary repository whose production sources are exactly the
    allowlist entries plus one eligible TU, with a report covering that TU."""
    root = tmp
    source = root / "components/cyberdeck/src"
    source.mkdir(parents=True)
    for item in allowlist:
        path = root / item
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("int adapter() { return 0; }\n")
    (source / "apps").mkdir(exist_ok=True)
    (source / "apps/pure.cpp").write_text("int f() { return 1; }\n")
    for item in REQUIRED_COVERED:
        path = root / item
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("int required() { return 0; }\n")
    report = root / "coverage.json"
    write_report(report, [ELIGIBLE, *sorted(REQUIRED_COVERED)])
    return root, source, report


def write_report(report: Path, files) -> None:
    report.write_text(json.dumps({"files": [{"file": item} for item in files]}))


# --- TEST-COV-001..005: structural contract of the reviewed allowlist ---------

def test_allowlist_is_exactly_the_reviewed_set() -> None:
    """TEST-COV-001: compare with the independently reviewed adapter set."""
    expected = PRE_EXISTING_ALLOWLIST | NEWLY_ALLOWLISTED | USB_AUDIO_ALLOWLIST
    assert len(ALLOWLIST) == len(expected), \
        f"allowlist must hold exactly {len(expected)} entries, found {len(ALLOWLIST)}"
    assert set(ALLOWLIST) == expected, (
        "allowlist drifted from the reviewed set: "
        f"missing={sorted(expected - set(ALLOWLIST))} "
        f"unexpected={sorted(set(ALLOWLIST) - expected)}")
    for path, reason in ALLOWLIST.items():
        assert isinstance(path, str) and path, f"allowlist key must be a non-empty string: {path!r}"
        assert isinstance(reason, str) and reason.strip(), \
            f"allowlist entry {path} must carry a non-empty justification"


def test_new_entries_are_real_production_sources() -> None:
    """TEST-COV-002: newly reviewed entries exist under the real production root."""
    assert SOURCE_ROOT.is_dir(), f"production source root is missing: {SOURCE_ROOT}"
    production = production_sources(ROOT, SOURCE_ROOT)
    for path in sorted(NEWLY_ALLOWLISTED):
        assert path.startswith("components/cyberdeck/src/"), \
            f"{path} is outside the production source root"
        assert (ROOT / path).is_file(), f"{path} does not exist in the repository"
        assert path in production, f"{path} is not discovered by the production source scan"


def test_allowlist_never_intersects_forbidden() -> None:
    """TEST-COV-003: allowlist and forbidden allowlist stay disjoint."""
    overlap = set(ALLOWLIST) & set(FORBIDDEN_ALLOWLIST)
    assert not overlap, f"forbidden TUs must never be allowlisted: {sorted(overlap)}"
    for path in sorted(NEWLY_ALLOWLISTED):
        assert path not in FORBIDDEN_ALLOWLIST, \
            f"{path} is allowlisted and must not also be forbidden"


def test_forbidden_allowlist_keeps_its_members() -> None:
    """TEST-COV-004: the 5 forbidden TUs remain forbidden."""
    assert len(FORBIDDEN_ALLOWLIST) == 5, \
        f"forbidden allowlist must keep 5 entries, found {len(FORBIDDEN_ALLOWLIST)}"
    dropped = REQUIRED_FORBIDDEN - set(FORBIDDEN_ALLOWLIST)
    assert not dropped, f"forbidden TUs dropped from the guard: {sorted(dropped)}"


def test_demo_app_is_not_allowlisted() -> None:
    """TEST-COV-005: the covered demo application is neither listed nor hidden."""
    assert (ROOT / DEMO_APP).is_file(), f"{DEMO_APP} must exist to be covered"
    assert DEMO_APP not in ALLOWLIST, \
        f"{DEMO_APP} is covered by the host binary test_demo_app and must not be allowlisted"
    assert DEMO_APP not in FORBIDDEN_ALLOWLIST, \
        f"{DEMO_APP} is host-linkable and must not be forbidden"
    assert DEMO_APP in production_sources(ROOT, SOURCE_ROOT), \
        f"{DEMO_APP} must be discovered by the production source scan"


def test_editor_view_is_host_covered_and_not_allowlisted() -> None:
    """TEST-COV-011: the editor view uses the real host display harness."""
    assert (ROOT / EDITOR_VIEW).is_file(), f"{EDITOR_VIEW} must exist"
    assert EDITOR_VIEW not in ALLOWLIST
    assert EDITOR_VIEW not in FORBIDDEN_ALLOWLIST
    assert EDITOR_VIEW in production_sources(ROOT, SOURCE_ROOT)
    makefile = (ROOT / "tests/host/keymap/Makefile").read_text()
    assert "test_display_views/editor_view.o: ../../../components/cyberdeck/src/platform/display/cyberdeck_editor_view.cpp Makefile" in makefile
    assert "test_display_views/editor_view.o" in makefile


def test_music_view_is_host_covered_and_not_allowlisted() -> None:
    """TEST-COV-012: the music view uses the real host display harness."""
    assert (ROOT / MUSIC_VIEW).is_file(), f"{MUSIC_VIEW} must exist"
    assert MUSIC_VIEW not in ALLOWLIST
    assert MUSIC_VIEW not in FORBIDDEN_ALLOWLIST
    assert MUSIC_VIEW in production_sources(ROOT, SOURCE_ROOT)
    makefile = (ROOT / "tests/host/keymap/Makefile").read_text()
    assert "test_display_views/music_view.o: ../../../components/cyberdeck/src/platform/display/cyberdeck_music_view.cpp" in makefile
    assert "test_display_views/music_view.o" in makefile


def test_netdiag_app_is_required_covered_and_not_allowlisted() -> None:
    """TEST-COV-ND-01: real app TU must be present in coverage, not allowlisted."""
    assert (ROOT / NETDIAG_APP).is_file()
    assert NETDIAG_APP not in ALLOWLIST
    assert NETDIAG_APP not in FORBIDDEN_ALLOWLIST
    assert NETDIAG_APP in production_sources(ROOT, SOURCE_ROOT)
    with tempfile.TemporaryDirectory() as tmp:
        root, source, report = make_fixture(Path(tmp), REVIEWED_ALLOWLIST)
        app = root / NETDIAG_APP
        app.parent.mkdir(parents=True, exist_ok=True)
        app.write_text("int netdiag_app() { return 0; }\\n")
        write_report(report, [ELIGIBLE, *(REQUIRED_COVERED - {NETDIAG_APP})])
        code, output = run_guard(root, source, report, REVIEWED_ALLOWLIST)
        assert code == 1, f"missing app TU must fail coverage guard: {output}"
        assert "production TUs missing from gcovr JSON" in output, output
        assert NETDIAG_APP in output, output


def test_required_covered_matches_the_guard_contract() -> None:
    """TEST-COV-015: the guard's required set and the reviewed set are identical.

    The guard is the CI gate; this module is its independent review pin. A TU
    added to only one side stays invisible to the other, so keep them in lockstep.
    """
    guard_required = set(_GUARD_SOURCE["REQUIRED_COVERED"])
    reviewed = set(REQUIRED_COVERED)
    assert guard_required == reviewed, (
        "guard REQUIRED_COVERED drifted from the reviewed set: "
        f"missing_in_guard={sorted(reviewed - guard_required)} "
        f"missing_in_review={sorted(guard_required - reviewed)}")


def test_start_runner_survives_an_allowlist_attempt() -> None:
    """TEST-COV-016: the host-linked Wi-Fi start runner is demanded by the gate.

    Allowlisting the TU hides it from `production - covered`; the explicit
    REQUIRED_COVERED entry keeps the gate fail-closed for it.
    """
    assert (ROOT / WIFI_START_RUNNER).is_file(), f"{WIFI_START_RUNNER} must exist"
    assert WIFI_START_RUNNER not in ALLOWLIST
    assert WIFI_START_RUNNER not in FORBIDDEN_ALLOWLIST
    assert WIFI_START_RUNNER in production_sources(ROOT, SOURCE_ROOT), \
        f"{WIFI_START_RUNNER} must be discovered by the production source scan"
    with tempfile.TemporaryDirectory() as tmp:
        allowlist = dict(REVIEWED_ALLOWLIST)
        allowlist[WIFI_START_RUNNER] = "allowlist attempt must not hide the runner"
        root, source, report = make_fixture(Path(tmp), allowlist)
        write_report(report, [ELIGIBLE, *(REQUIRED_COVERED - {WIFI_START_RUNNER})])
        code, output = run_guard(root, source, report, allowlist)
        assert code == 1, \
            f"an allowlisted start runner must still be required: {output}"
        assert "production TUs missing from gcovr JSON" in output, output
        assert WIFI_START_RUNNER in output, output


def test_usb_audio_exception_is_exactly_the_hardware_tu() -> None:
    """TEST-COV-013: the user-authorized USB exception covers one exact TU.

    The exception exists only for the hardware adapter; every other production
    TU under platform/usb/ (the pure serializer) must stay host-covered.
    """
    usb_allowlisted = {path for path in ALLOWLIST
                       if path.startswith("components/cyberdeck/src/platform/usb/")}
    assert usb_allowlisted == set(USB_AUDIO_ALLOWLIST), (
        "the USB exception must cover exactly the reviewed set: "
        f"missing={sorted(set(USB_AUDIO_ALLOWLIST) - usb_allowlisted)} "
        f"unexpected={sorted(usb_allowlisted - set(USB_AUDIO_ALLOWLIST))}")
    production = production_sources(ROOT, SOURCE_ROOT)
    assert (ROOT / USB_AUDIO_HOST).is_file(), f"{USB_AUDIO_HOST} must exist"
    assert USB_AUDIO_HOST in production, \
        f"{USB_AUDIO_HOST} must be discovered by the production source scan"
    assert USB_AUDIO_HOST not in FORBIDDEN_ALLOWLIST
    # The pure serializer is built and covered by the host suite.
    assert USB_AUDIO_JSON not in ALLOWLIST, \
        f"{USB_AUDIO_JSON} is host-covered and must not be allowlisted"
    assert USB_AUDIO_JSON in production, f"{USB_AUDIO_JSON} must exist"
    makefile = (ROOT / "tests/host/keymap/Makefile").read_text()
    assert f"test_usb_audio_host_bin: test_usb_audio_host.cpp ../../../{USB_AUDIO_JSON}" in makefile, \
        "the host target must keep compiling the real serializer TU"
    reason = ALLOWLIST[USB_AUDIO_HOST]
    hardware_dependency = ("usb_host", "uac", "bsp", "freertos")
    assert any(token in reason.lower() for token in hardware_dependency), \
        f"the exception must justify the hardware dependency: {reason}"


# --- TEST-COV-006..010: fail-closed counterfactuals over temporary fixtures ----

def test_allowlisted_and_covered_is_rejected() -> None:
    """TEST-COV-006: covering every new adapter fails closed."""
    with tempfile.TemporaryDirectory() as tmp:
        root, source, report = make_fixture(Path(tmp), REVIEWED_ALLOWLIST)
        write_report(report, [ELIGIBLE, *sorted(NEWLY_ALLOWLISTED), *sorted(REQUIRED_COVERED)])
        code, output = run_guard(root, source, report, REVIEWED_ALLOWLIST)
        assert code == 1, f"a covered allowlisted TU must fail closed, got {code}"
        assert "allowlisted TUs are covered and must be removed from allowlist" in output, output
        for path in sorted(NEWLY_ALLOWLISTED):
            assert path in output, f"the diagnostic must name {path}: {output}"


def test_allowlist_typo_outside_source_root_is_rejected() -> None:
    """TEST-COV-007: a misspelled allowlist entry is not a real production TU."""
    typo = "components/cyberdeck/src/apps/system/cyberdeck_system_app.cpp"
    with tempfile.TemporaryDirectory() as tmp:
        root, source, report = make_fixture(Path(tmp), REVIEWED_ALLOWLIST)
        broken = dict(REVIEWED_ALLOWLIST)
        broken[typo] = "misspelled adapter that does not exist"
        code, output = run_guard(root, source, report, broken)
        assert code == 1, f"an allowlist entry outside the production root must fail, got {code}"
        assert "outside production source root" in output, output
        assert typo in output, f"the diagnostic must name the offending entry: {output}"


def test_removing_an_allowlist_entry_is_rejected() -> None:
    """TEST-COV-008: dropping one of the new entries makes the guard demand
    coverage for a TU that no host binary builds."""
    for removed in sorted(NEWLY_ALLOWLISTED | USB_AUDIO_ALLOWLIST):
        with tempfile.TemporaryDirectory() as tmp:
            root, source, report = make_fixture(Path(tmp), REVIEWED_ALLOWLIST)
            reduced = {path: reason for path, reason in REVIEWED_ALLOWLIST.items()
                        if path != removed}
            code, output = run_guard(root, source, report, reduced)
            assert code == 1, \
                f"dropping {removed} from the allowlist must fail closed, got {code}"
            assert "production TUs missing from gcovr JSON" in output, output
            assert removed in output, f"the diagnostic must name {removed}: {output}"


def test_demo_app_is_a_required_covered_tu() -> None:
    """TEST-COV-009: a covered demo app passes as an ordinary eligible TU."""
    with tempfile.TemporaryDirectory() as tmp:
        root, source, report = make_fixture(Path(tmp), REVIEWED_ALLOWLIST)
        demo = root / DEMO_APP
        demo.parent.mkdir(parents=True, exist_ok=True)
        demo.write_text("int demo_app() { return 0; }\n")
        write_report(report, [ELIGIBLE, DEMO_APP, *sorted(REQUIRED_COVERED)])
        code, output = run_guard(root, source, report, REVIEWED_ALLOWLIST)
        assert code == 0, f"a covered demo app must pass the guard, got {code}: {output}"


def test_allowlisting_the_covered_demo_app_is_rejected() -> None:
    """TEST-COV-010: allowlisting the now-covered demo app fails closed."""
    with tempfile.TemporaryDirectory() as tmp:
        root, source, report = make_fixture(Path(tmp), REVIEWED_ALLOWLIST)
        demo = root / DEMO_APP
        demo.parent.mkdir(parents=True, exist_ok=True)
        demo.write_text("int demo_app() { return 0; }\n")
        broken = dict(REVIEWED_ALLOWLIST)
        broken[DEMO_APP] = "host-linkable demo application"
        write_report(report, [ELIGIBLE, DEMO_APP, *sorted(REQUIRED_COVERED)])
        code, output = run_guard(root, source, report, broken)
        assert code == 1, f"allowlisting a covered TU must fail closed, got {code}"
        assert "allowlisted TUs are covered and must be removed from allowlist" in output, output
        assert DEMO_APP in output, f"the diagnostic must name {DEMO_APP}: {output}"


def test_allowlisting_the_covered_usb_serializer_is_rejected() -> None:
    """TEST-COV-014: the pure USB serializer must stay host-covered, so adding
    it to the USB exception fails closed instead of shipping silently."""
    with tempfile.TemporaryDirectory() as tmp:
        root, source, report = make_fixture(Path(tmp), REVIEWED_ALLOWLIST)
        serializer = root / USB_AUDIO_JSON
        serializer.parent.mkdir(parents=True, exist_ok=True)
        serializer.write_text("int state_name() { return 0; }\n")
        broken = dict(REVIEWED_ALLOWLIST)
        broken[USB_AUDIO_JSON] = "pure serializer already covered on the host"
        write_report(report, [ELIGIBLE, USB_AUDIO_JSON, *sorted(REQUIRED_COVERED)])
        code, output = run_guard(root, source, report, broken)
        assert code == 1, \
            f"allowlisting the covered serializer must fail closed, got {code}: {output}"
        assert "allowlisted TUs are covered and must be removed from allowlist" in output, output
        assert USB_AUDIO_JSON in output, f"the diagnostic must name {USB_AUDIO_JSON}: {output}"


def allowlist_membership_scenarios() -> None:
    test_allowlist_is_exactly_the_reviewed_set()
    test_new_entries_are_real_production_sources()
    test_allowlist_never_intersects_forbidden()
    test_forbidden_allowlist_keeps_its_members()
    test_demo_app_is_not_allowlisted()
    test_editor_view_is_host_covered_and_not_allowlisted()
    test_netdiag_app_is_required_covered_and_not_allowlisted()
    test_usb_audio_exception_is_exactly_the_hardware_tu()


def allowlist_counterfactual_scenarios() -> None:
    test_allowlisted_and_covered_is_rejected()
    test_allowlist_typo_outside_source_root_is_rejected()
    test_removing_an_allowlist_entry_is_rejected()
    test_demo_app_is_a_required_covered_tu()
    test_allowlisting_the_covered_demo_app_is_rejected()
    test_allowlisting_the_covered_usb_serializer_is_rejected()


def required_covered_scenarios() -> None:
    test_required_covered_matches_the_guard_contract()
    test_start_runner_survives_an_allowlist_attempt()


def main() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        source = root / "components/cyberdeck/src"
        source.mkdir(parents=True)
        for item in ALLOWLIST:
            path = root / item
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("int adapter() { return 0; }\n")
        required = "components/cyberdeck/src/apps/pure.cpp"
        (source / "features").mkdir(exist_ok=True)
        (source / "apps/pure.cpp").write_text("int f() { return 1; }\n")
        for item in REQUIRED_COVERED:
            path = root / item
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("int required() { return 0; }\n")
        report = root / "coverage.json"

        def check(files, expected):
            report.write_text(json.dumps({"files": [{"file": f} for f in files]}))
            assert run(root, source, report) == expected

        check([required, *sorted(REQUIRED_COVERED)], 0)
        check([], 1)                         # missing TU
        check(["/outside/not-production.cpp"], 1)  # outside source
        report.write_text("not-json")
        assert run(root, source, report) == 1
        # Existing hardware allowlist entries are rejected when covered.
        (source / "apps/bluetooth").mkdir(exist_ok=True)
        allowlisted = "components/cyberdeck/src/apps/bluetooth/ble_mgr.cpp"
        (source / "apps/bluetooth/ble_mgr.cpp").write_text("int g() {}\n")
        check([required, allowlisted], 1)
        # Every eligible TU must be represented; forbidden allowlists fail closed.
        forbidden = "components/cyberdeck/src/apps/shell/cyberdeck_cat_worker.cpp"
        (source / "apps/shell").mkdir(exist_ok=True)
        (source / "apps/shell/cyberdeck_cat_worker.cpp").write_text("int h() {}\n")
        check([required, allowlisted, forbidden], 1)
        assert run_with_forbidden_allowlist(root, source, report, forbidden) == 1
    allowlist_membership_scenarios()
    allowlist_counterfactual_scenarios()
    required_covered_scenarios()
    print("coverage scope guard tests passed")


if __name__ == "__main__":
    main()
