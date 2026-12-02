/* TEST-PORTAL-FAULT-01..06: the diagnostics-only close-fault injection.
 *
 * The hook exists so the pending-close recovery can be exercised on the device
 * (P5/AC-PORTAL-07), which cannot be triggered from outside. It must stay
 * inert unless explicitly armed, affect only the armed gate, and disarm itself
 * after the requested failures so a diagnostic run cannot leak into the next
 * close. */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>

#include "apps/portal/cyberdeck_portal_fault_injection.h"

namespace {

using cyberdeck_portal::fault_injection::arm;
using cyberdeck_portal::fault_injection::gate;
using cyberdeck_portal::fault_injection::gate_name;
using cyberdeck_portal::fault_injection::parse_count;
using cyberdeck_portal::fault_injection::parse_gate;
using cyberdeck_portal::fault_injection::state;
using cyberdeck_portal::fault_injection::take;

int g_checks = 0;
int g_failures = 0;

void check(bool condition, const char *what) {
    ++g_checks;
    if (condition)
        return;
    ++g_failures;
    std::printf("FAIL: %s\n", what);
}

/* TEST-PORTAL-FAULT-01: only the documented tokens parse. */
void test_parse() {
    gate out = gate::none;
    check(parse_gate("listener", out) && out == gate::listener, "listener parses");
    check(parse_gate("gate", out) && out == gate::gate, "gate parses");
    check(parse_gate("restore", out) && out == gate::restore, "restore parses");
    check(parse_gate("surface", out) && out == gate::surface, "surface parses");
    check(!parse_gate("", out), "an empty token is refused");
    check(!parse_gate("Surface", out), "the token is case sensitive");
    check(!parse_gate("none", out), "the inert state is not addressable");
    check(!parse_gate(nullptr, out), "a null token is refused");
}

/* TEST-PORTAL-FAULT-02: an unarmed state never reports a failure. */
void test_inert_by_default() {
    state s{};
    check(s.armed == gate::none && s.remaining == 0, "the default state is inert");
    for (gate g : {gate::listener, gate::gate, gate::restore, gate::surface})
        check(!take(s, g), "an unarmed state never forces a failure");
}

/* TEST-PORTAL-FAULT-03: only the armed gate fails, exactly `count` times. */
void test_only_armed_gate_and_budget() {
    state s{};
    arm(s, gate::surface, 2);
    check(take(s, gate::listener) == false, "another gate is untouched");
    check(take(s, gate::gate) == false, "another gate is untouched");
    check(take(s, gate::restore) == false, "another gate is untouched");
    check(take(s, gate::surface), "the armed gate fails");
    check(take(s, gate::surface), "the second armed failure fails");
    check(!take(s, gate::surface), "the budget is exhausted");
}

/* TEST-PORTAL-FAULT-04: the injection disarms itself after the last failure. */
void test_self_disarm() {
    state s{};
    arm(s, gate::gate, 1);
    check(take(s, gate::gate), "the single armed failure is taken");
    check(s.armed == gate::none && s.remaining == 0, "the injection disarms itself");
    check(!take(s, gate::gate), "a self-disarmed injection cannot leak into the next close");
}

/* TEST-PORTAL-FAULT-05: count 0 and an invalid gate disarm. */
void test_disarm() {
    state s{};
    arm(s, gate::restore, 3);
    arm(s, gate::restore, 0);
    check(s.armed == gate::none && s.remaining == 0, "count zero disarms");
    check(!take(s, gate::restore), "a disarmed injection does nothing");
    arm(s, gate::listener, 5);
    arm(s, gate::none, 5);
    check(s.armed == gate::none && s.remaining == 0, "an invalid target disarms");
    arm(s, gate::surface, 4);
    arm(s, gate::gate, 1);
    check(s.armed == gate::gate && s.remaining == 1, "re-arming replaces the previous target");
}

/* TEST-PORTAL-FAULT-06: the count argument is strict decimal.
 *
 * The bridge's JSON number literal also accepts -1 / 1.5 / 1e3; feeding those to
 * a naive strtoul turned -1 into UINT32_MAX and truncated the others to 1, which
 * could park the portal in the pending state for an impractical number of
 * attempts. Only ASCII digits, the whole text and <= k_max_count are accepted. */
void test_count_parser_accepts_only_plain_decimals() {
    std::uint32_t value = 0;
    const auto accepts = [&value](const char *text) {
        value = 0xFFFFFFFFu;
        return parse_count(text, std::strlen(text), value);
    };
    check(accepts("0") && value == 0, "zero is valid (it disarms)");
    check(accepts("1") && value == 1, "a simple count is valid");
    check(accepts("2") && value == 2, "the documented example is valid");
    check(accepts("999999") && value == 999999, "the upper bound is inclusive");
    check(!accepts("1000000"), "one above the bound is refused");
    check(!accepts("9999999"), "a longer number is refused");
    check(!accepts("99999999999"), "an overflowing number is refused");
    check(!accepts("-1"), "a negative value is refused instead of wrapping");
    check(!accepts("+1"), "an explicit sign is refused");
    check(!accepts("1.5"), "a fraction is refused instead of truncating");
    check(!accepts("1e3"), "an exponent is refused instead of truncating");
    check(!accepts("1 "), "a trailing space is refused");
    check(!accepts(" 1"), "a leading space is refused");
    check(!accepts("1x"), "a suffix is refused");
    check(!accepts("0x10"), "a hex literal is refused");
    check(!accepts(""), "an empty value is refused");
    check(!parse_count(nullptr, 3, value), "a null pointer is refused");
    check(parse_count("12", 1, value) && value == 1, "the length bounds the read");
    value = 123;
    check(!parse_count("1.5", 3, value) && value == 123, "a refused parse never rewrites the output");
}

/* TEST-PORTAL-FAULT-07: every gate round-trips through its name. */
void test_gate_name() {
    check(std::string(gate_name(gate::listener)) == "listener", "listener name");
    check(std::string(gate_name(gate::gate)) == "gate", "gate name");
    check(std::string(gate_name(gate::restore)) == "restore", "restore name");
    check(std::string(gate_name(gate::surface)) == "surface", "surface name");
    check(std::string(gate_name(gate::none)) == "none", "the inert gate reports none");
    for (gate g : {gate::listener, gate::gate, gate::restore, gate::surface}) {
        gate parsed = gate::none;
        check(parse_gate(gate_name(g), parsed) && parsed == g, "name and token round-trip");
    }
}

} // namespace

int main() {
    test_parse();
    test_inert_by_default();
    test_only_armed_gate_and_budget();
    test_self_disarm();
    test_disarm();
    test_count_parser_accepts_only_plain_decimals();
    test_gate_name();
    std::printf("%s: portal fault injection (%d checks)\n", g_failures == 0 ? "PASS" : "FAIL", g_checks);
    return g_failures == 0 ? 0 : 1;
}
