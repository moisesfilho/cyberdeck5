#include "apps/shell/cyberdeck_cat_worker.h"

cyberdeck_local_shell_result cyberdeck_cat_worker_process_request(const char *host_root, const char *cwd,
                                                                  const char *command) {
    return cyberdeck_local_shell_cat(host_root, cwd, command);
}

namespace {
cyberdeck_sd_io::coordinator *s_sd_io_coordinator = nullptr;
}

void cyberdeck_cat_worker_bind_sd_io(cyberdeck_sd_io::coordinator &coordinator) {
    s_sd_io_coordinator = &coordinator;
}

#if defined(ESP_PLATFORM)
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"
#include <cstring>
#include <cstdint>
#include <atomic>
#include <fcntl.h>
#include <new>
#include <string>

namespace {
constexpr UBaseType_t k_cat_work_queue_capacity = 8;
constexpr size_t k_cat_field_bytes = 512;
constexpr size_t k_cat_worker_stack_size = 6144;
struct cat_request { char cwd[k_cat_field_bytes]; char command[k_cat_field_bytes]; };
struct cat_result { std::string output; bool accepted; std::uint64_t generation; };
QueueHandle_t s_queue = nullptr;
TaskHandle_t s_task = nullptr;
SemaphoreHandle_t s_lifecycle_mutex = nullptr;
SemaphoreHandle_t s_stopped = nullptr;
bool s_closing = false;
std::atomic<bool> s_shutdown{false};
std::atomic<bool> s_portal_paused{false};
std::atomic<bool> s_delivery_disabled{false};
char s_host_root[k_cat_field_bytes] = {};
cyberdeck_cat_result_callback s_callback = nullptr;
void *s_context = nullptr;
std::uint64_t s_generation = 0;

void deliver_cat_result(void *data)
{
    cat_result *result = static_cast<cat_result *>(data);
    if (result != nullptr && s_lifecycle_mutex != nullptr &&
        xSemaphoreTake(s_lifecycle_mutex, portMAX_DELAY) == pdTRUE) {
        /* Teardown invalidates already queued LVGL callbacks.  Keep the lock
         * across the call so teardown cannot destroy the callback context
         * while LVGL is delivering it. */
        if (!s_closing && !s_delivery_disabled.load(std::memory_order_acquire) &&
            result->generation == s_generation && s_callback != nullptr)
            s_callback(result->output.data(), result->output.size(), result->accepted, s_context);
        xSemaphoreGive(s_lifecycle_mutex);
    }
    delete result;
}

void cat_worker_task(void *)
{
    cat_request request = {};
    for (;;) {
        if (xQueueReceive(s_queue, &request, pdMS_TO_TICKS(100)) != pdTRUE) {
            if (ulTaskNotifyTake(pdTRUE, 0) > 0) break;
            if (s_lifecycle_mutex != nullptr &&
                xSemaphoreTake(s_lifecycle_mutex, portMAX_DELAY) == pdTRUE) {
                const bool closing = s_closing;
                xSemaphoreGive(s_lifecycle_mutex);
                if (closing) break;
            }
            continue;
        }
        if (s_lifecycle_mutex != nullptr &&
            xSemaphoreTake(s_lifecycle_mutex, portMAX_DELAY) == pdTRUE) {
            const bool closing = s_closing;
            xSemaphoreGive(s_lifecycle_mutex);
            if (closing) break;
        }
        cyberdeck_local_shell_result local{cyberdeck_local_shell_status::rejected, {}};
        if (s_sd_io_coordinator != nullptr) {
            auto cat_operation = [&local, &request]() {
                local = cyberdeck_cat_worker_process_request(s_host_root, request.cwd, request.command);
            };
            (void)cyberdeck_cat_worker::with_read_lease(*s_sd_io_coordinator, cat_operation);
        }
        cat_result *result = new (std::nothrow) cat_result{local.output,
            local.status == cyberdeck_local_shell_status::handled, s_generation};
        if (result == nullptr) continue;
        if (s_lifecycle_mutex == nullptr ||
            xSemaphoreTake(s_lifecycle_mutex, portMAX_DELAY) != pdTRUE) {
            delete result;
            continue;
        }
        const bool closing = s_closing || s_delivery_disabled.load(std::memory_order_acquire);
        const lv_result_t scheduled = closing ? LV_RESULT_INVALID : lv_async_call(deliver_cat_result, result);
        xSemaphoreGive(s_lifecycle_mutex);
        if (scheduled != LV_RESULT_OK) {
            delete result;
        } else {
            /* Async callbacks are queued for the LVGL task; wake it rather
             * than relying on the port polling period for terminal output. */
            (void)lvgl_port_task_wake(LVGL_PORT_EVENT_USER, nullptr);
        }
    }
    if (s_stopped != nullptr) xSemaphoreGive(s_stopped);
    vTaskDelete(nullptr);
}
} // namespace

bool cyberdeck_cat_worker_start(const char *host_root,
                                cyberdeck_cat_result_callback callback,
                                void *context)
{
    if (host_root == nullptr || callback == nullptr) return false;
    if (s_shutdown.load(std::memory_order_acquire) || s_portal_paused.load(std::memory_order_acquire)) return false;
    if (std::strlen(host_root) >= sizeof(s_host_root)) return false;
    if (s_lifecycle_mutex == nullptr) s_lifecycle_mutex = xSemaphoreCreateMutex();
    if (s_stopped == nullptr) s_stopped = xSemaphoreCreateBinary();
    if (s_lifecycle_mutex == nullptr || s_stopped == nullptr) return false;
    if (xSemaphoreTake(s_lifecycle_mutex, portMAX_DELAY) != pdTRUE) return false;
    if (s_shutdown.load(std::memory_order_acquire) || s_portal_paused.load(std::memory_order_acquire)) {
        xSemaphoreGive(s_lifecycle_mutex);
        return false;
    }
    if (s_task != nullptr) {
        const bool running = !s_closing && !s_delivery_disabled.load(std::memory_order_acquire);
        xSemaphoreGive(s_lifecycle_mutex);
        return running;
    }

    /* A binary semaphore is a generation-local stop notification.  Consume
     * the previous worker's token before publishing a new task handle, or a
     * restart could join without observing the new worker. */
    (void)xSemaphoreTake(s_stopped, 0);
    ++s_generation;
    std::strcpy(s_host_root, host_root);
    s_callback = callback;
    s_context = context;
    s_closing = false;
    s_delivery_disabled.store(false, std::memory_order_release);
    s_queue = xQueueCreate(k_cat_work_queue_capacity, sizeof(cat_request));
    if (s_queue == nullptr || xTaskCreate(cat_worker_task, "cat_worker", k_cat_worker_stack_size, nullptr, 4, &s_task) != pdPASS) {
        if (s_queue != nullptr) vQueueDelete(s_queue);
        s_queue = nullptr;
        s_task = nullptr;
        s_closing = true;
        s_callback = nullptr;
        s_context = nullptr;
        std::memset(s_host_root, 0, sizeof(s_host_root));
        xSemaphoreGive(s_lifecycle_mutex);
        return false;
    }
    xSemaphoreGive(s_lifecycle_mutex);
    return true;
}

bool cyberdeck_cat_worker_enqueue(const char *cwd, const char *command)
{
    if (s_shutdown.load(std::memory_order_acquire) || s_portal_paused.load(std::memory_order_acquire) ||
        s_delivery_disabled.load(std::memory_order_acquire)) return false;
    if (s_lifecycle_mutex == nullptr || cwd == nullptr || command == nullptr ||
        std::strlen(cwd) >= k_cat_field_bytes || std::strlen(command) >= k_cat_field_bytes) return false;
    cat_request request = {};
    std::strcpy(request.cwd, cwd); std::strcpy(request.command, command);
    if (xSemaphoreTake(s_lifecycle_mutex, portMAX_DELAY) != pdTRUE) return false;
    const bool accepted = !s_closing && !s_shutdown.load(std::memory_order_acquire) &&
                          !s_portal_paused.load(std::memory_order_acquire) &&
                          !s_delivery_disabled.load(std::memory_order_acquire) &&
                          s_queue != nullptr && xQueueSend(s_queue, &request, 0) == pdTRUE;
    xSemaphoreGive(s_lifecycle_mutex);
    return accepted;
}

static bool stop_cat_worker(unsigned timeout_ms)
{
    // Invalidate callback admission even if the lifecycle lock itself times out.
    s_delivery_disabled.store(true, std::memory_order_release);
    const TickType_t started = xTaskGetTickCount();
    const TickType_t budget = pdMS_TO_TICKS(timeout_ms);
    const auto remaining = [&]() {
        const TickType_t elapsed = xTaskGetTickCount() - started;
        return elapsed >= budget ? TickType_t{0} : budget - elapsed;
    };
    if (s_lifecycle_mutex == nullptr) return true;
    if (xSemaphoreTake(s_lifecycle_mutex, remaining()) != pdTRUE) return false;
    if (s_task == nullptr) {
        s_closing = true;
        s_callback = nullptr;
        s_context = nullptr;
        if (s_queue != nullptr) vQueueDelete(s_queue);
        s_queue = nullptr;
        std::memset(s_host_root, 0, sizeof(s_host_root));
        xSemaphoreGive(s_lifecycle_mutex);
        return true;
    }
    s_closing = true;
    s_callback = nullptr;
    s_context = nullptr;
    TaskHandle_t task = s_task;
    xSemaphoreGive(s_lifecycle_mutex);
    (void)xTaskNotifyGive(task);
    if (xSemaphoreTake(s_stopped, remaining()) != pdTRUE) return false;
    if (xSemaphoreTake(s_lifecycle_mutex, remaining()) == pdTRUE) {
        if (s_queue != nullptr) vQueueDelete(s_queue);
        s_queue = nullptr;
        s_task = nullptr;
        std::memset(s_host_root, 0, sizeof(s_host_root));
        xSemaphoreGive(s_lifecycle_mutex);
        return true;
    }
    // Preserve completion for a later lifecycle owner if lock reacquisition expired.
    (void)xSemaphoreGive(s_stopped);
    return false;
}

bool cyberdeck_cat_worker_quiesce(unsigned timeout_ms) {
    s_shutdown.store(true, std::memory_order_release);
    return stop_cat_worker(timeout_ms);
}

bool cyberdeck_cat_worker_pause_for_portal(unsigned timeout_ms) {
    s_portal_paused.store(true, std::memory_order_release);
    return stop_cat_worker(timeout_ms);
}

bool cyberdeck_cat_worker_resume_after_portal() {
    /* Nothing paused: idempotent success, so a close attempt that never reached
     * this owner is not reported as an incomplete restoration. */
    if (!s_portal_paused.load(std::memory_order_acquire))
        return true;
    if (s_shutdown.load(std::memory_order_acquire) || !cyberdeck_sd_io::global_normal_access_ready())
        return false;
    if (s_lifecycle_mutex == nullptr) {
        s_portal_paused.store(false, std::memory_order_release);
        return true;
    }
    if (xSemaphoreTake(s_lifecycle_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        return false;
    const bool stopped = s_task == nullptr && s_queue == nullptr && s_callback == nullptr &&
                         !s_shutdown.load(std::memory_order_acquire) &&
                         cyberdeck_sd_io::global_normal_access_ready();
    if (stopped)
        s_portal_paused.store(false, std::memory_order_release);
    xSemaphoreGive(s_lifecycle_mutex);
    return stopped;
}

void cyberdeck_cat_worker_teardown(void) {
    (void)stop_cat_worker(2000);
}
#else
#if !defined(CYBERDECK_CAT_CORE_ONLY)
bool cyberdeck_cat_worker_start(const char *, cyberdeck_cat_result_callback, void *) { return false; }
bool cyberdeck_cat_worker_enqueue(const char *, const char *) { return false; }
void cyberdeck_cat_worker_teardown(void) {}
bool cyberdeck_cat_worker_quiesce(unsigned) { return true; }
bool cyberdeck_cat_worker_pause_for_portal(unsigned) { return false; }
bool cyberdeck_cat_worker_resume_after_portal() { return false; }
#endif
#endif
