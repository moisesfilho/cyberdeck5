#pragma once
#include "FreeRTOS.h"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>

struct dispatch_real_queue {
    std::mutex mutex{};
    std::condition_variable changed{};
    std::deque<void *> values{};
    UBaseType_t capacity{0};
};
using QueueHandle_t = dispatch_real_queue *;

inline QueueHandle_t xQueueCreate(UBaseType_t count, std::size_t) {
    auto *value = new dispatch_real_queue{};
    value->capacity = count;
    return value;
}
inline BaseType_t xQueueSend(QueueHandle_t queue, void *item, TickType_t) {
    if (queue == nullptr) return pdFALSE;
    std::lock_guard<std::mutex> lock(queue->mutex);
    if (queue->values.size() >= queue->capacity) return pdFALSE;
    queue->values.push_back(*static_cast<void **>(item));
    queue->changed.notify_one();
    return pdTRUE;
}
inline BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t ticks) {
    if (queue == nullptr) return pdFALSE;
    std::unique_lock<std::mutex> lock(queue->mutex);
    if (queue->values.empty()) {
        if (ticks == 0) return pdFALSE;
        if (ticks == portMAX_DELAY) {
            queue->changed.wait(lock, [queue] { return !queue->values.empty(); });
        } else if (!queue->changed.wait_for(lock, std::chrono::milliseconds(ticks),
                                            [queue] { return !queue->values.empty(); })) {
            return pdFALSE;
        }
    }
    *static_cast<void **>(item) = queue->values.front();
    queue->values.pop_front();
    return pdTRUE;
}
inline void vQueueDelete(QueueHandle_t queue) { delete queue; }
