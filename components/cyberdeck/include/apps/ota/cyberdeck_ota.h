#pragma once

#include "esp_err.h"
#include <stddef.h>

namespace cyberdeck_ota {

enum class phase { idle, awaiting_confirmation, approved_upload, receiving, activating, failed };

struct snapshot {
    phase state;
    size_t received;
    size_t total;
    unsigned remaining_seconds;
    char version[33];
    char sha256[65];
    bool silent;
};

esp_err_t start();
esp_err_t stop(unsigned timeout_ms);
/* Internal orchestrator hook (portal handoff), never exposed by HTTP/serial/UI.
 * Fences new challenge/prepare/status/upload admissions, then waits up to
 * `timeout_ms` for an in-flight upload/activation to
 * finish WITHOUT cancelling it (no flash abort, no forced stop). Success means
 * the listener is provably stopped (`httpd_stop` returned OK, pointer null and
 * no handler in flight); a busy timeout returns ESP_ERR_TIMEOUT and a failed
 * stop raises a sticky fault and returns ESP_FAIL, both without any grant.
 * `start()` remains forbidden until verified portal restoration. */
esp_err_t quiesce_for_portal(unsigned timeout_ms);
/* Call only after the portal listener is stopped, its grant is revoked, the
 * normal SD gate reopened and ordinary owners restored. Does not start OTA:
 * the lifecycle owner must call start() after this returns ESP_OK. Refuses
 * pending physical approval, active transfers and any sticky failure. */
esp_err_t resume_after_portal();
snapshot status();
bool decide(bool accept);
void note_ui_refresh(unsigned duration_us);
// Only call from the USB Serial-JTAG bridge: never expose this through HTTP,
// the terminal, the screenshot or the persistent event log.
esp_err_t serial_key(char *hex, size_t capacity);
esp_err_t confirm_boot();
esp_err_t reject_pending_boot();

} // namespace cyberdeck_ota
