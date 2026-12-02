#pragma once

#include <cstddef>
#include <cstdint>

namespace cyberdeck_portal::fault_injection {

/* Gates of a portal close, in the order the lifecycle evaluates them. */
enum class gate : std::uint8_t { none, listener, gate, restore, surface };

struct state {
    gate armed = gate::none;
    std::uint32_t remaining = 0;
};

/* Diagnostics only: maps the token accepted by `portal.debug_fail`. */
bool parse_gate(const char *name, gate &out);
const char *gate_name(gate value);

/* Upper bound accepted by the serial command: keeps a diagnostic run from
 * parking the portal in the pending state for an impractical number of
 * attempts. */
constexpr std::uint32_t k_max_count = 999999;

/* Strict decimal parser for the `count` argument: only ASCII digits, the whole
 * text, no sign, no fraction, no exponent, no suffix, and at most k_max_count.
 * Deliberately stricter than the bridge's JSON number literal, which also
 * accepts -1 / 1.5 / 1e3 and would otherwise become UINT32_MAX or be silently
 * truncated. */
bool parse_count(const char *text, std::size_t length, std::uint32_t &out);

/* Arms `count` forced failures of `target`; 0 disarms and leaves the state
 * inert. Re-arming replaces the previous target. */
void arm(state &s, gate target, std::uint32_t count);

/* Consumes one forced failure of `target`; returns true when this attempt must
 * pretend the gate failed. Only the armed gate is affected, and the injection
 * disarms itself after the last failure so a diagnostic run cannot leak into
 * the next close. */
bool take(state &s, gate target);

} // namespace cyberdeck_portal::fault_injection
