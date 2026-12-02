#pragma once

#include <cstdint>

#include "apps/portal/cyberdeck_portal_handoff.h"

namespace cyberdeck_portal::handoff {

/* Injected RTOS seam of the portal launch adapter (NEG-LAUNCH-ESP-01..11).
 *
 * Host tests inject a deterministic fake; the firmware injects
 * `esp_portal_launch_rtos()` (FreeRTOS).  The adapter logic itself never
 * includes FreeRTOS, LVGL or ESP-IDF, so lifetime, gate and join behavior stay
 * host-testable.
 *
 * Contract:
 * - `sem_*` operate on a BINARY semaphore: a second `sem_give` never counts as
 *   a second token.
 * - `task_create` receives the stack in BYTES and an explicit priority; on
 *   failure it returns false and starts nothing.
 * - `self_delete` maps to `vTaskDelete(nullptr)` and must be the worker's LAST
 *   call.  The seam deliberately has no delete-by-handle operation, so the
 *   adapter can never delete a task it does not own.
 * - `report_worker_exit` runs before the give/self-delete; the ESP impl logs
 *   `uxTaskGetStackHighWaterMark(nullptr)`.
 * - `now_us` is monotonic and non-blocking. */
struct rtos_ops {
    void *context = nullptr;
    void *(*sem_create_binary)(void *context) = nullptr;
    /* Waits at most `timeout_us`; returns false on timeout. */
    bool (*sem_take)(void *context, void *sem, std::uint64_t timeout_us) = nullptr;
    void (*sem_give)(void *context, void *sem) = nullptr;
    void (*sem_delete)(void *context, void *sem) = nullptr;
    bool (*task_create)(void *context, worker_entry thunk, void *arg, std::uint32_t stack_bytes, unsigned priority,
                        void **handle) = nullptr;
    void (*self_delete)(void *context) = nullptr;
    void (*report_worker_exit)(void *context) = nullptr;
    std::uint64_t (*now_us)(void *context) = nullptr;
};

bool rtos_ops_complete(const rtos_ops &ops);

} // namespace cyberdeck_portal::handoff
