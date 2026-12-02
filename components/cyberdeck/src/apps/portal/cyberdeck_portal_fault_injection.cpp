#include "apps/portal/cyberdeck_portal_fault_injection.h"

#include <cstring>

namespace cyberdeck_portal::fault_injection {
namespace {

struct named_gate {
    const char *name;
    gate value;
};

constexpr named_gate k_gates[] = {
    {"listener", gate::listener},
    {"gate", gate::gate},
    {"restore", gate::restore},
    {"surface", gate::surface},
};

} // namespace

bool parse_gate(const char *name, gate &out) {
    if (name == nullptr)
        return false;
    for (const auto &entry : k_gates) {
        if (std::strcmp(name, entry.name) == 0) {
            out = entry.value;
            return true;
        }
    }
    return false;
}

const char *gate_name(gate value) {
    for (const auto &entry : k_gates) {
        if (entry.value == value)
            return entry.name;
    }
    return "none";
}

bool parse_count(const char *text, std::size_t length, std::uint32_t &out) {
    if (text == nullptr || length == 0 || length > 9)
        return false;
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < length; ++i) {
        const char c = text[i];
        if (c < '0' || c > '9')
            return false;
        value = value * 10u + static_cast<std::uint32_t>(c - '0');
        if (value > k_max_count)
            return false;
    }
    out = value;
    return true;
}

void arm(state &s, gate target, std::uint32_t count) {
    if (target == gate::none || count == 0) {
        s = state{};
        return;
    }
    s.armed = target;
    s.remaining = count;
}

bool take(state &s, gate target) {
    if (s.armed != target || s.remaining == 0)
        return false;
    if (--s.remaining == 0)
        s.armed = gate::none;
    return true;
}

} // namespace cyberdeck_portal::fault_injection
