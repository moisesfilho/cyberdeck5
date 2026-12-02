#pragma once

#include "platform/storage/cyberdeck_sd_io_coordinator.h"

#include "esp_err.h"

#include <cstddef>

namespace cyberdeck_portal::http {

// Never call from the LVGL task. The caller must first prove the normal SD
// owners drained and issue an exclusive portal grant. The six-character code
// is returned only to the physical UI, never to a network endpoint or log.
esp_err_t start(cyberdeck_sd_io::portal_grant &&grant, char *code, std::size_t capacity);

// Close admission before stopping the listener. On failure the grant remains
// held; callers must not reopen normal SD access.
esp_err_t stop();
bool active();

} // namespace cyberdeck_portal::http
