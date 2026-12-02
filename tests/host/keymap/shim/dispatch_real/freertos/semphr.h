#pragma once
#include "FreeRTOS.h"
#include <chrono>
#include <condition_variable>
#include <mutex>

struct dispatch_real_semaphore {
    bool binary{false};
    std::timed_mutex mutex{};
    std::mutex state_mutex{};
    std::condition_variable state_changed{};
    bool available{false};
};
using SemaphoreHandle_t = dispatch_real_semaphore *;

inline SemaphoreHandle_t xSemaphoreCreateMutex() {
    auto *value = new dispatch_real_semaphore{};
    value->binary = false;
    return value;
}
inline SemaphoreHandle_t xSemaphoreCreateBinary() {
    auto *value = new dispatch_real_semaphore{};
    value->binary = true;
    value->available = false;
    return value;
}
inline BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t ticks) {
    if (semaphore == nullptr) return pdFALSE;
    if (!semaphore->binary) {
        if (ticks == portMAX_DELAY) {
            semaphore->mutex.lock();
            return pdTRUE;
        }
        return semaphore->mutex.try_lock_for(std::chrono::milliseconds(ticks)) ? pdTRUE : pdFALSE;
    }
    std::unique_lock<std::mutex> lock(semaphore->state_mutex);
    if (!semaphore->available) {
        if (ticks == 0) return pdFALSE;
        if (ticks == portMAX_DELAY) {
            semaphore->state_changed.wait(lock, [semaphore] { return semaphore->available; });
        } else if (!semaphore->state_changed.wait_for(lock, std::chrono::milliseconds(ticks),
                                                     [semaphore] { return semaphore->available; })) {
            return pdFALSE;
        }
    }
    semaphore->available = false;
    return pdTRUE;
}
inline BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore) {
    if (semaphore == nullptr) return pdFALSE;
    if (!semaphore->binary) {
        semaphore->mutex.unlock();
        return pdTRUE;
    }
    {
        std::lock_guard<std::mutex> lock(semaphore->state_mutex);
        semaphore->available = true;
    }
    semaphore->state_changed.notify_one();
    return pdTRUE;
}
inline void vSemaphoreDelete(SemaphoreHandle_t semaphore) { delete semaphore; }
