#pragma once

#include <cstdint>

#include "apps/portal/cyberdeck_portal_close_policy.h"

namespace cyberdeck_portal::close_runner {

/* What the caller must do after one close attempt. */
enum class action : std::uint8_t {
    release,          /* every gate confirmed: the app may be released */
    pending_announce, /* still pending and the close was requested explicitly */
    pending_silent,   /* still pending after an automatic retry */
};

constexpr std::uint32_t k_default_period_ms = 1000;

/* Owns the two decisions of a close that would otherwise live inside the
 * ESP-only worker:
 *  - what an attempt result implies (release the app, or stay pending);
 *  - when a pending close may be retried.
 *
 * The clock is injected, so the recovery path — a surface that keeps refusing
 * the display lock and later answers — runs on the host instead of depending on
 * a fault that cannot be triggered from outside the device. */
class runner {
  public:
    explicit runner(std::uint32_t period_ms = k_default_period_ms) : period_ms_(period_ms) {}

    /* Records the attempt result and tells the caller what to do next. An
     * automatic retry must never announce: the screen is refreshed either way,
     * but a persistent fault may not write one line per period. */
    action publish(close_policy::outcome outcome, bool announce, std::uint32_t now_ms);

    /* True when the worker may retry a pending close now. A completed close is
     * never due, and a zero period can never spin. */
    bool due(std::uint32_t now_ms) const;

    /* Called by the worker right after it ran a retry attempt. */
    void note_retry(std::uint32_t now_ms);

    /* A new portal session starts clean: nothing from the previous one is
     * pending, so the worker cannot close the portal that just opened. */
    void clear(std::uint32_t now_ms);

    close_policy::outcome last() const {
        return last_;
    }

  private:
    std::uint32_t period_ms_;
    close_policy::outcome last_ = close_policy::outcome::complete;
    std::uint32_t last_attempt_ms_ = 0;
};

} // namespace cyberdeck_portal::close_runner
