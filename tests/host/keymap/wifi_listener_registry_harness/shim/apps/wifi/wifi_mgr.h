#pragma once

#include <cstdint>

/* Host type shim for the real pure listener registry; the registry TU itself
 * is compiled unchanged.  No ESP/FreeRTOS API is provided here. */
struct wifi_status_t {
    int value{};
};
using wifi_state_cb_t = void (*)(const wifi_status_t *status, bool enabled, void *ctx);
