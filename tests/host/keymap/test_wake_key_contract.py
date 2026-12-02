#!/usr/bin/env python3
"""Structural contract for REQ-WAKE-KEY-01/02 / AC-WAKE-KEY-01/02/03.

When the screen is off, any physical key must wake it WITHOUT executing the
key's normal action.  When the screen is active, the key must flow through
the normal UI path unchanged.

The UI is not linkable on host (LVGL/BSP/NVS/FreeRTOS); this contract inspects
the real production source and verifies the guard clause is present, ordered,
and returns before any action dispatch.
"""
from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[3]
UI = ROOT / "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp"


def function_body(source: str, signature: str) -> str:
    """Return the body of a function, skipping forward declarations."""
    start = source.find(signature)
    if start < 0:
        raise AssertionError(f"missing function: {signature}")
    opening = source.find("{", start)
    semicolon = source.find(";", start)
    if semicolon >= 0 and semicolon < opening:
        # Forward declaration; find the next occurrence
        next_start = source.find(signature, semicolon)
        if next_start < 0:
            raise AssertionError(f"no body for: {signature}")
        opening = source.find("{", next_start)
        start = next_start
    if opening < 0:
        raise AssertionError(f"missing body for: {signature}")
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening + 1:index]
    raise AssertionError(f"unclosed function: {signature}")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def validate(ui: str) -> None:
    consumer = function_body(ui, "void on_keyboard_event(")

    # Partial/closed UI: the fail-closed ingress guard is the FIRST actionable
    # statement and returns immediately, so no origin (remote or physical) can
    # reach the wake block or the normal dispatch behind a half-built UI.
    ingress = consumer.find("if (!ui_ingress_open())")
    require(ingress >= 0,
            "on_keyboard_event must fail closed when UI ingress is closed")
    require(re.search(r"if \(!ui_ingress_open\(\)\)\s*return;", consumer) is not None,
            "the ingress guard must return immediately (fail-closed)")
    require("origin" not in consumer[ingress:consumer.index(";", ingress)],
            "the ingress fail-closed guard must not depend on the event origin")
    prefix = strip_comments(consumer[:ingress]).strip()
    require(prefix == "",
            "ui_ingress_open() must be the first actionable statement")

    # READY UI: the screen-off wake is the first actionable behavior.  Only
    # comments and the explicit unused-origin marker may precede it.
    wake = consumer.find("if (screen_off_is_active())")
    require(wake >= 0, "on_keyboard_event must check screen_off_is_active()")
    require(wake > ingress, "wake check must follow the ingress guard")
    ingress_end = consumer.index(";", ingress) + 1
    between = strip_comments(consumer[ingress_end:wake])
    between = re.sub(r"\(void\)origin\s*;", "", between).strip()
    require(between == "",
            "screen_off_is_active() must be the first actionable behavior after "
            "the ingress guard")

    # AC-WAKE-KEY-01: any key wakes the screen when it is off.
    require("screen_off_turn_on()" in consumer,
            "screen_off_turn_on() must be called when screen is off")

    # AC-WAKE-KEY-02: the key must NOT execute its normal action.  The wake
    # return must precede every dispatch/fence that could consume the key.
    wake_block = block_after(consumer, "if (screen_off_is_active())")
    require("origin" not in wake_block,
            "the wake block must not branch on the event origin")
    return_pos = consumer.find("return", wake)
    require(return_pos >= 0,
            "wake guard must return without dispatching the key")
    for marker in ("local_key(", "insert_physical_text(", "portal_input_allowed(",
                   "if (s_ota_visible)"):
        position = consumer.find(marker, wake)
        require(position < 0 or return_pos < position,
                f"wake return must precede {marker} dispatch")
        require(position < 0 or wake < position,
                f"{marker} must stay behind the wake check")

    # AC-WAKE-KEY-03: the normal path remains after the wake guard.
    normal_section = consumer[wake:]
    require("local_key(" in normal_section or "insert_physical_text(" in normal_section,
            "normal key dispatch must remain after the wake guard")

    # No remote/physical bypass: the origin-based fence is after the wake check
    # and still gates the normal path.
    require("portal_input_allowed(" in normal_section,
            "the origin-based input fence must remain after the wake check")
    require("event_origin::physical" in consumer and
            "input_fence::source::physical" in consumer and
            "input_fence::source::remote" in consumer,
            "the origin-based fence must keep the physical/remote distinction")


def block_after(source: str, marker: str) -> str:
    start = source.find(marker)
    require(start >= 0, f"missing block: {marker}")
    opening = source.find("{", start)
    require(opening >= 0, f"missing body for: {marker}")
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening + 1:index]
    raise AssertionError(f"unclosed block: {marker}")


def expect_rejected(ui: str, label: str) -> None:
    try:
        validate(ui)
    except AssertionError:
        return
    raise AssertionError(f"negative control accepted: {label}")


def negative_controls(ui: str) -> None:
    consumer = function_body(ui, "void on_keyboard_event(")

    # Removing the fail-closed ingress return must be rejected.
    without_ingress = re.sub(
        r"\s*if \(!ui_ingress_open\(\)\)\s*return;", "", consumer, count=1)
    require(without_ingress != consumer,
            "negative control could not remove the ingress guard")
    expect_rejected(ui.replace(consumer, without_ingress, 1),
                    "removed the ingress fail-closed return")

    # Moving wake behind a key dispatch must be rejected.
    moved_wake = consumer.replace(
        "if (screen_off_is_active()) {",
        "local_key(special_key);\n    if (screen_off_is_active()) {", 1)
    require(moved_wake != consumer,
            "negative control could not move the wake guard")
    expect_rejected(ui.replace(consumer, moved_wake, 1),
                    "moved wake behind the key dispatch")


def main() -> int:
    ui = UI.read_text(encoding="utf-8")
    validate(ui)
    negative_controls(ui)
    print("PASS: wake-key guard contract (REQ-WAKE-KEY-01/02)")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (AssertionError, OSError) as error:
        print(f"FAIL: {error}")
        raise SystemExit(1)
