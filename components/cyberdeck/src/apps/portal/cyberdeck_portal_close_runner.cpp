#include "apps/portal/cyberdeck_portal_close_runner.h"

namespace cyberdeck_portal::close_runner {

action runner::publish(close_policy::outcome outcome, bool announce, std::uint32_t now_ms) {
    last_ = outcome;
    last_attempt_ms_ = now_ms;
    if (close_policy::complete(outcome))
        return action::release;
    return announce ? action::pending_announce : action::pending_silent;
}

bool runner::due(std::uint32_t now_ms) const {
    if (close_policy::complete(last_))
        return false;
    if (period_ms_ == 0)
        return false;
    /* Unsigned subtraction keeps the comparison correct across a tick wrap. */
    return static_cast<std::uint32_t>(now_ms - last_attempt_ms_) >= period_ms_;
}

void runner::note_retry(std::uint32_t now_ms) {
    last_attempt_ms_ = now_ms;
}

void runner::clear(std::uint32_t now_ms) {
    last_ = close_policy::outcome::complete;
    last_attempt_ms_ = now_ms;
}

} // namespace cyberdeck_portal::close_runner
