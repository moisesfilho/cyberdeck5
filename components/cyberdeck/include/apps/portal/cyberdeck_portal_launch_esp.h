#pragma once

#ifdef ESP_PLATFORM

#include "apps/portal/cyberdeck_portal_launch_rtos.h"

namespace cyberdeck_portal::handoff {

/* Production `rtos_ops` for `task_launcher` (FreeRTOS/ESP-IDF): binary `done`,
 * `xTaskCreate` with explicit stack/priority, `vTaskDelete(nullptr)` from the
 * worker and `esp_timer_get_time()` as the monotonic clock.
 *
 * Only the firmware build compiles this TU; the adapter logic is host-tested
 * through the injected seam. */
const rtos_ops &esp_portal_launch_rtos();

} // namespace cyberdeck_portal::handoff

#endif
