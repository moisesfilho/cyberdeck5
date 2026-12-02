#pragma once
#include "FreeRTOS.h"
#include <atomic>
#include <chrono>
#include <thread>

namespace dispatch_real_shim {
inline std::atomic<TickType_t> &tick() {
    static std::atomic<TickType_t> value{1};
    return value;
}
inline void reset_tick() { tick().store(1); }
} // namespace dispatch_real_shim

inline void vTaskDelay(TickType_t ticks) {
    if (ticks != 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(ticks));
    dispatch_real_shim::tick().fetch_add(ticks);
}

inline TickType_t xTaskGetTickCount() { return dispatch_real_shim::tick().load(); }
