#pragma once

#include <cstdint>

/* Controllable display lock for the click injector host harness. */
inline bool g_display_lock_available = true;
inline bool g_display_lock_held = false;

inline bool bsp_display_lock(std::uint32_t) {
    if (!g_display_lock_available)
        return false;
    g_display_lock_held = true;
    return true;
}

inline void bsp_display_unlock() {
    g_display_lock_held = false;
}
