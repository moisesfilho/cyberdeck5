#pragma once
/* Real-semantics FreeRTOS subset for the keyboard dispatcher host target only.
 * Included BEFORE shim/full, so a no-op semaphore cannot hide mutex bugs. */
#include <cstddef>
#include <cstdint>

typedef std::uint32_t TickType_t;
typedef int BaseType_t;
typedef unsigned int UBaseType_t;
typedef void (*TaskFunction_t)(void *);

#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdFAIL 0
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(x) (x)
