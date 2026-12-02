#pragma once
#include <cstdint>

#include "FreeRTOS.h"

/* Deterministic tick/delay for the host harness: `vTaskDelay` advances the
 * tick by the requested amount (at least one), so bounded polling waits in the
 * dispatcher terminate without real sleeps and without changing wall time. */
inline TickType_t &shim_task_ticks() {
    static TickType_t ticks = 0;
    return ticks;
}

inline TickType_t xTaskGetTickCount() {
    return shim_task_ticks();
}

inline void vTaskDelay(TickType_t ticks) {
    shim_task_ticks() += ticks == 0 ? 1 : ticks;
}
