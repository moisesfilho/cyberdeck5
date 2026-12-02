#ifdef ESP_PLATFORM

#include "apps/portal/cyberdeck_portal_launch_esp.h"

#include <cstdint>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace cyberdeck_portal::handoff {
namespace {

constexpr const char *k_tag = "portal_launch";
constexpr const char *k_task_name = "portal_handoff";

/* `portMAX_DELAY` means "wait forever" when task suspension is enabled, so the
 * bounded join clamps to the largest finite tick count. */
constexpr TickType_t k_max_wait_ticks = static_cast<TickType_t>(portMAX_DELAY - 1);

void *sem_create_binary(void * /*context*/) {
    return static_cast<void *>(xSemaphoreCreateBinary());
}

bool sem_take(void * /*context*/, void *sem, std::uint64_t timeout_us) {
    /* Round up so a sub-tick remainder still waits; the overshoot is bounded by
     * one tick (1 ms at CONFIG_FREERTOS_HZ=1000) and never by a new window. */
    const std::uint64_t tick_us = static_cast<std::uint64_t>(portTICK_PERIOD_MS) * 1000ULL;
    const std::uint64_t ticks = (timeout_us + tick_us - 1) / tick_us;
    const TickType_t bounded =
        ticks > static_cast<std::uint64_t>(k_max_wait_ticks) ? k_max_wait_ticks : static_cast<TickType_t>(ticks);
    return xSemaphoreTake(static_cast<SemaphoreHandle_t>(sem), bounded) == pdTRUE;
}

void sem_give(void * /*context*/, void *sem) {
    (void)xSemaphoreGive(static_cast<SemaphoreHandle_t>(sem));
}

void sem_delete(void * /*context*/, void *sem) {
    vSemaphoreDelete(static_cast<SemaphoreHandle_t>(sem));
}

bool task_create(void * /*context*/, worker_entry thunk, void *arg, std::uint32_t stack_bytes, unsigned priority,
                 void **handle) {
    if (handle == nullptr)
        return false;
    TaskHandle_t created = nullptr;
    const BaseType_t result =
        xTaskCreate(thunk, k_task_name, stack_bytes, arg, static_cast<UBaseType_t>(priority), &created);
    if (result != pdPASS || created == nullptr)
        return false;
    *handle = static_cast<void *>(created);
    return true;
}

void self_delete(void * /*context*/) {
    vTaskDelete(nullptr);
}

void report_worker_exit(void * /*context*/) {
    const UBaseType_t words = uxTaskGetStackHighWaterMark(nullptr);
    ESP_LOGI(k_tag, "worker exit: stack high water %u bytes", static_cast<unsigned>(words * sizeof(StackType_t)));
}

std::uint64_t now_us(void * /*context*/) {
    return static_cast<std::uint64_t>(esp_timer_get_time());
}

} // namespace

const rtos_ops &esp_portal_launch_rtos() {
    static const rtos_ops ops{
        .context = nullptr,
        .sem_create_binary = sem_create_binary,
        .sem_take = sem_take,
        .sem_give = sem_give,
        .sem_delete = sem_delete,
        .task_create = task_create,
        .self_delete = self_delete,
        .report_worker_exit = report_worker_exit,
        .now_us = now_us,
    };
    return ops;
}

} // namespace cyberdeck_portal::handoff

#endif
