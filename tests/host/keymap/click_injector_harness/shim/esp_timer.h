#pragma once

#include <atomic>
#include <cstdint>

/* Deterministic monotonic clock for timeout/poll tests.  Atomic: the drain
 * harness reads it from concurrent drainers, and a plain global would make the
 * shim itself the only TSan race (the production code under test never races). */
inline std::atomic<std::int64_t> g_fake_now_us{0};
/* Test-only: when the countdown reaches 0, make the next read go backwards
 * once. -1 disables it.  Only touched by single-threaded scenarios. */
inline int g_fake_regress_countdown = -1;

inline std::int64_t esp_timer_get_time() {
    std::int64_t now = g_fake_now_us.load(std::memory_order_relaxed);
    if (g_fake_regress_countdown == 0) {
        g_fake_regress_countdown = -1;
        now -= 100000;
    } else if (g_fake_regress_countdown > 0) {
        --g_fake_regress_countdown;
    }
    now += 10;
    g_fake_now_us.store(now, std::memory_order_relaxed);
    return now;
}
