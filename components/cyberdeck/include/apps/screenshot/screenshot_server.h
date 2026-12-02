#pragma once

#include "esp_err.h"
#include "apps/wifi/wifi_mgr.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int width;
    int height;
    size_t stride;
    uint8_t *data;
} screenshot_frame_t;

typedef esp_err_t (*screenshot_capture_fn)(void *context, screenshot_frame_t *out);
typedef void (*screenshot_release_fn)(void *context, screenshot_frame_t *frame);

esp_err_t screenshot_server_init(void);
esp_err_t screenshot_server_start(void);
esp_err_t screenshot_server_stop(uint32_t timeout_ms);
esp_err_t screenshot_server_set_display_port(screenshot_capture_fn capture,
                                              screenshot_release_fn release,
                                              void *context);
void screenshot_server_wifi_state(const wifi_status_t *status, bool enabled, void *ctx);

/* Internal orchestration only (never exposed by HTTP, serial commands or UI):
 * PHASE 1 of the portal handoff. Closes normal HTTP admission and stops the
 * normal listener. Until a verified restoration no
 * `screenshot_server_start` or Wi-Fi callback may bring the listener back.
 *
 * PHASE 2 is mandatory and NOT performed here: the orchestrator MUST then call
 * `screenshot_server_stop` and wait for a verified absence of both listener and
 * worker before issuing the portal grant. ACTIVE is forbidden while phase 2 has
 * not returned ESP_OK; a sticky failure/quarantine means no portal handoff.
 *
 * Returns ESP_FAIL if the listener could not be stopped and the resources are
 * flagged sticky, ESP_ERR_INVALID_STATE if the service is quarantined. */
esp_err_t screenshot_server_close_normal_admission(void);
bool screenshot_server_normal_admission_closed(void);
/* Restore only after the portal listener and operations are gone, its grant
 * revoked, the SD gate reopened, and the normal owners resumed. The call
 * verifies the HTTP worker/listener are absent and the SD gate is healthy;
 * the lifecycle owner must subsequently call screenshot_server_start() and
 * publish the current Wi-Fi snapshot. Never called from an HTTP handler. */
esp_err_t screenshot_server_reopen_normal_admission(void);

#ifdef __cplusplus
}
#endif
