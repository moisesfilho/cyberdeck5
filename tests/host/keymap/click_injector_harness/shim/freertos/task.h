#pragma once

#include "freertos/FreeRTOS.h"
#include "esp_timer.h"

inline void vTaskDelay(TickType_t ticks) {
    g_fake_now_us += static_cast<std::int64_t>(ticks) * 1000;
}
