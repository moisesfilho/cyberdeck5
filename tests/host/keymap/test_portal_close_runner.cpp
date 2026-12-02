/* TEST-PORTAL-CLOSE-RUNNER-01..09: the close decisions of the ESP-only worker,
 * moved into a pure unit so the recovery path is exercised on the host.
 *
 * The scenario the hardware cannot force: the surface keeps refusing the
 * display lock (finish_close/show_failed return false), the portal stays
 * pending, the worker retries every period without giving up, and the release
 * happens exactly once — on the attempt that finally confirms. */

#include <cstdint>
#include <cstdio>
#include <string>

#include "apps/portal/cyberdeck_portal_close_policy.h"
#include "apps/portal/cyberdeck_portal_close_runner.h"

namespace {

using cyberdeck_portal::close_policy::evaluate;
using cyberdeck_portal::close_policy::outcome;
using cyberdeck_portal::close_runner::action;
using cyberdeck_portal::close_runner::runner;

int g_checks = 0;
int g_failures = 0;

void check(bool condition, const char *what) {
    ++g_checks;
    if (condition)
        return;
    ++g_failures;
    std::printf("FAIL: %s\n", what);
}

/* TEST-PORTAL-CLOSE-RUNNER-01: a confirmed close releases and never retries. */
void test_confirmed_close_releases_once() {
    runner r;
    check(r.publish(evaluate(true, true, true, true), true, 0) == action::release,
          "a fully confirmed close must release the app");
    check(!r.due(0) && !r.due(5000) && !r.due(100000), "a released close is never due again");
    check(cyberdeck_portal::close_policy::complete(r.last()), "the published outcome is kept");
}

/* TEST-PORTAL-CLOSE-RUNNER-02: the surface refuses, so nothing is released. */
void test_surface_refusal_stays_pending() {
    runner r;
    check(r.publish(evaluate(true, true, true, false), true, 100) == action::pending_announce,
          "a refused surface must keep the portal pending and explain itself");
    check(!cyberdeck_portal::close_policy::complete(r.last()), "the outcome stays pending");
}

/* TEST-PORTAL-CLOSE-RUNNER-03: an automatic retry never announces. */
void test_automatic_retry_is_silent() {
    runner r;
    check(r.publish(evaluate(true, true, true, false), false, 0) == action::pending_silent,
          "the worker retry must not write a line per period");
}

/* TEST-PORTAL-CLOSE-RUNNER-04: the retry respects the period, then repeats. */
void test_retry_period() {
    runner r(1000);
    (void)r.publish(evaluate(true, true, true, false), true, 1000);
    check(!r.due(1999), "the retry must not run before one period");
    check(r.due(2000), "the retry is due one period after the attempt");
    r.note_retry(2000);
    check(!r.due(2999), "a retry restarts the period");
    check(r.due(3000), "the next period is due");
}

/* TEST-PORTAL-CLOSE-RUNNER-05: five refusals in a row never exhaust recovery. */
void test_repeated_refusal_never_gives_up() {
    runner r(1000);
    std::uint32_t now = 0;
    for (int attempt = 0; attempt < 5; ++attempt) {
        check(r.publish(evaluate(true, true, true, false), false, now) == action::pending_silent,
              "every refused attempt keeps the portal pending");
        now += 1000;
        check(r.due(now), "the worker must keep retrying while the surface refuses");
        r.note_retry(now);
    }
}

/* TEST-PORTAL-CLOSE-RUNNER-06: the lock answers and the close completes. */
void test_recovery_after_refusals() {
    runner r(1000);
    std::uint32_t now = 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
        (void)r.publish(evaluate(true, true, true, false), false, now);
        r.note_retry(now);
        now += 1000;
    }
    check(r.publish(evaluate(true, true, true, true), false, now) == action::release,
          "the attempt that confirms the surface must release the app");
    check(!r.due(now) && !r.due(now + 60000),
          "a recovered close stops the automatic retry, so the next portal is safe");
    /* A new session clears whatever the previous one left. */
    r.clear(now);
    check(!r.due(now + 60000), "a fresh session inherits no pending retry");
}

/* TEST-PORTAL-CLOSE-RUNNER-07: a pending state never survives a new session. */
void test_open_clears_pending() {
    runner r(1000);
    (void)r.publish(evaluate(true, false, true, true), false, 0); /* gate refused */
    check(r.due(1000), "the pending close is armed");
    r.clear(1000);
    check(!r.due(5000), "opening a portal cancels the pending retry");
    check(cyberdeck_portal::close_policy::complete(r.last()), "the new session starts clean");
}

/* TEST-PORTAL-CLOSE-RUNNER-08: a zero period never spins. */
void test_zero_period_never_spins() {
    runner r(0);
    (void)r.publish(evaluate(true, true, false, true), true, 0);
    check(!r.due(0) && !r.due(1000000), "a zero period must not create a busy loop");
}

/* TEST-PORTAL-CLOSE-RUNNER-09: the period survives a tick wrap. */
void test_tick_wrap() {
    runner r(1000);
    const std::uint32_t start = 0xFFFFFF00u;
    (void)r.publish(evaluate(true, true, true, false), false, start);
    /* 0xFFFFFF00 + 1000 = 0x000002E8: the wrap lands inside the period. */
    check(!r.due(0x000002E7u), "the period is measured across the wrap, not by absolute value");
    check(r.due(0x000002E8u), "the period completes exactly at the wrapped tick");
}

} // namespace

int main() {
    test_confirmed_close_releases_once();
    test_surface_refusal_stays_pending();
    test_automatic_retry_is_silent();
    test_retry_period();
    test_repeated_refusal_never_gives_up();
    test_recovery_after_refusals();
    test_open_clears_pending();
    test_zero_period_never_spins();
    test_tick_wrap();
    std::printf("%s: portal close runner (%d checks)\n", g_failures == 0 ? "PASS" : "FAIL", g_checks);
    return g_failures == 0 ? 0 : 1;
}
