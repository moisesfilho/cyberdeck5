#include "apps/control/cyberdeck_control_input.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

using cyberdeck_serial_keyboard::delivery;
using cyberdeck_serial_keyboard::gateway;
using cyberdeck_serial_keyboard::session;
using cyberdeck_serial_keyboard::status;
using cyberdeck_serial_keyboard::submit_result;

int failures = 0;
#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

struct fake {
    submit_result submit_state = submit_result::queued;
    delivery wait_state = delivery::delivered;
    std::vector<std::uint32_t> released;
    int submits = 0;
    int waits = 0;
    bool release_ok = true;
    std::uint32_t next_token = 900;

    static fake *self(void *context) {
        return static_cast<fake *>(context);
    }
    static submit_result submit(void *context, const char *, std::size_t, std::uint8_t, std::uint32_t,
                                std::uint32_t *token) {
        auto *value = self(context);
        ++value->submits;
        if (value->submit_state != submit_result::queued)
            return value->submit_state;
        if (token != nullptr)
            *token = value->next_token++;
        return submit_result::queued;
    }
    static delivery wait(void *context, std::uint32_t, std::uint32_t) {
        ++self(context)->waits;
        return self(context)->wait_state;
    }
    static bool release(void *context, std::uint32_t token) {
        auto *value = self(context);
        if (!value->release_ok)
            return false;
        value->released.push_back(token);
        return true;
    }
    static void delay(void *, std::uint32_t) {}
    gateway ops() {
        gateway value{};
        value.context = this;
        value.submit = submit;
        value.wait = wait;
        value.release = release;
        value.delay = delay;
        return value;
    }
};

void test_delivered_releases_and_enter_press() {
    fake port;
    port.next_token = 700;
    session flow(port.ops());
    CHECK(cyberdeck_control_input::inject(flow, "abc", 3, 0) == status::delivered);
    CHECK(cyberdeck_control_input::inject(flow, nullptr, 0, 10) == status::delivered);
    CHECK(port.submits == 2);
    CHECK(port.released.size() == 2); /* release em todo terminal */
    CHECK(flow.retained() == 0);
}

void test_fenced_and_unavailable_do_not_look_delivered() {
    fake fenced;
    fenced.submit_state = submit_result::rejected_fenced;
    session a(fenced.ops());
    CHECK(cyberdeck_control_input::inject(a, "x", 1, 0) == status::fenced);
    CHECK(fenced.waits == 0);

    fake unavailable;
    unavailable.submit_state = submit_result::unavailable;
    session b(unavailable.ops());
    CHECK(cyberdeck_control_input::inject(b, "x", 1, 0) == status::unavailable);
}

void test_timeout_retains_token_and_backlog_fails_closed() {
    fake port;
    port.wait_state = delivery::timeout;
    port.release_ok = false; /* tokens ainda pendentes: reaper nao libera */
    session flow(port.ops());
    CHECK(cyberdeck_control_input::inject(flow, "x", 1, 0) == status::timeout);
    CHECK(flow.retained() == 1);
    CHECK(port.released.empty()); /* nunca libera pendente */

    for (std::size_t i = 1; i < session::k_max_retained; ++i)
        CHECK(cyberdeck_control_input::inject(flow, "x", 1, 0) == status::timeout);
    CHECK(flow.retained() == session::k_max_retained);
    const int submits_before = port.submits;
    CHECK(cyberdeck_control_input::inject(flow, "x", 1, 0) == status::unavailable);
    CHECK(port.submits == submits_before); /* fail-closed antes de injetar */
}

void test_cancelled_denied_are_fenced_and_released() {
    fake port;
    port.wait_state = delivery::cancelled;
    session flow(port.ops());
    CHECK(cyberdeck_control_input::inject(flow, "x", 1, 0) == status::fenced);
    CHECK(port.released.size() == 1);

    port.wait_state = delivery::denied_fenced;
    CHECK(cyberdeck_control_input::inject(flow, "x", 1, 0) == status::fenced);
    CHECK(port.released.size() == 2);
}

} // namespace

int main() {
    test_delivered_releases_and_enter_press();
    test_fenced_and_unavailable_do_not_look_delivered();
    test_timeout_retains_token_and_backlog_fails_closed();
    test_cancelled_denied_are_fenced_and_released();
    if (failures)
        return 1;
    std::puts("PASS: cyberdeck_control_input");
    return 0;
}
