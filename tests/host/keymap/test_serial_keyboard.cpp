#include "apps/serial/cyberdeck_serial_keyboard.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using cyberdeck_serial_keyboard::delivery;
using cyberdeck_serial_keyboard::gateway;
using cyberdeck_serial_keyboard::session;
using cyberdeck_serial_keyboard::status;

int failures = 0;
#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

/* Fake deterministico: cada submit consome o proximo resultado programado. */
struct fake {
    std::mutex mutex;
    std::vector<std::string> submitted;
    std::vector<delivery> planned{delivery::delivered};
    std::size_t planned_index = 0;
    std::vector<std::uint32_t> released;
    std::vector<bool> release_plan{true};
    std::size_t release_index = 0;
    bool submit_ok = true;
    bool wait_delivered = true;
    int submits = 0;
    int waits = 0;
    int releases = 0;
    std::uint32_t next_token = 100;

    static fake *self(void *context) {
        return static_cast<fake *>(context);
    }

    cyberdeck_serial_keyboard::submit_result submit_result_value = cyberdeck_serial_keyboard::submit_result::queued;

    static cyberdeck_serial_keyboard::submit_result submit(void *context, const char *text, std::size_t length,
                                                           std::uint8_t, std::uint32_t special, std::uint32_t *token) {
        (void)special;
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        ++value->submits;
        if (value->submit_result_value != cyberdeck_serial_keyboard::submit_result::queued)
            return value->submit_result_value;
        value->submitted.emplace_back(text != nullptr ? std::string(text, length) : std::string(1, '#'));
        if (token != nullptr)
            *token = value->next_token++;
        return cyberdeck_serial_keyboard::submit_result::queued;
    }
    static delivery wait(void *context, std::uint32_t, std::uint32_t) {
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        ++value->waits;
        if (!value->wait_delivered)
            return delivery::timeout;
        const delivery planned = value->planned_value();
        return planned;
    }
    static bool release(void *context, std::uint32_t token) {
        auto *value = self(context);
        std::lock_guard<std::mutex> lock(value->mutex);
        ++value->releases;
        bool ok = value->release_index < value->release_plan.size() ? value->release_plan[value->release_index]
                                                                    : value->release_plan.back();
        ++value->release_index;
        if (ok)
            value->released.push_back(token);
        return ok;
    }
    static void delay(void *, std::uint32_t) {}

    delivery planned_value() {
        if (planned.empty())
            return delivery::delivered;
        const delivery value_result = planned[planned_index < planned.size() ? planned_index : planned.size() - 1];
        ++planned_index;
        return value_result;
    }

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

void test_delivered_prefix_and_release() {
    fake port;
    port.planned = {delivery::delivered, delivery::delivered, delivery::delivered};
    session flow(port.ops());
    std::string long_text(1500, 'a');
    CHECK(flow.type_segments(long_text) == status::delivered);
    CHECK(port.submits == 2); /* segmentos de 1024 + 476 */
    CHECK(port.releases == 2);
    CHECK(flow.retained() == 0);
    /* Cada terminal libera: nao sobra token retido. */
    CHECK(port.released.size() == 2);
}

void test_fenced_before_enqueue() {
    fake port;
    port.submit_result_value = cyberdeck_serial_keyboard::submit_result::rejected_fenced;
    session flow(port.ops());
    CHECK(flow.press(10) == status::fenced);
    CHECK(port.submits == 1);
    CHECK(port.waits == 0);
    CHECK(port.releases == 0);
}

void test_mid_stream_cancel_preserves_delivered_prefix() {
    fake port;
    port.planned = {delivery::delivered};
    session flow(port.ops());
    /* 3 segmentos: o 2o e negado (arm no meio do fluxo). */
    std::string text(2100, 'b');
    /* Simula o arm no meio do fluxo: o 2o segmento e cancelado no wait. */
    port.planned = {delivery::delivered, delivery::cancelled};
    CHECK(flow.type_segments(text) == status::fenced);
    CHECK(port.submits == 2);
    CHECK(port.waits == 2);
    /* Prefixo entregue permanece; o token cancelado e liberado; nada reenviado. */
    CHECK(port.submitted.size() == 2);
    CHECK(port.releases == 2);
    CHECK(flow.retained() == 0);
}

void test_timeout_retains_and_reaper_cleans_after_completion() {
    fake port;
    port.wait_delivered = false; /* 1o wait: timeout */
    session flow(port.ops());
    CHECK(flow.press(10) == status::timeout);
    CHECK(flow.retained() == 1);
    CHECK(port.releases == 0); /* nunca libera pendente */

    port.wait_delivered = true;
    port.release_plan = {true, true}; /* reaper libera o retido; novo token tambem */
    CHECK(flow.press(10) == status::delivered);
    CHECK(flow.retained() == 0);
    CHECK(port.releases == 2); /* reaper + terminal do novo token */
}

void test_retention_capacity_fails_closed_without_leak() {
    fake port;
    port.wait_delivered = false;
    port.release_plan = {false};
    session flow(port.ops());
    for (std::size_t i = 0; i < session::k_max_retained; ++i)
        CHECK(flow.press(10) == status::timeout);
    CHECK(flow.retained() == session::k_max_retained);
    const int submits_before = port.submits;
    CHECK(flow.press(10) == status::unavailable);
    CHECK(port.submits == submits_before); /* fail-closed antes de enfileirar */
}

void test_two_concurrent_waiters_are_isolated() {
    fake first;
    fake second;
    first.planned = {delivery::delivered};
    second.planned = {delivery::cancelled};
    session one(first.ops());
    session two(second.ops());
    std::atomic<int> delivered{0};
    std::atomic<int> fenced{0};
    std::thread a([&] {
        if (one.press(10) == status::delivered)
            ++delivered;
    });
    std::thread b([&] {
        if (two.press(10) == status::fenced)
            ++fenced;
    });
    a.join();
    b.join();
    CHECK(delivered.load() == 1);
    CHECK(fenced.load() == 1);
    CHECK(first.released.size() == 1);
    CHECK(second.released.size() == 1);
}

} // namespace

/* NEG-INPUT-D1-08: submit tipado nao colapsa unavailable/invalid em fenced; o
 * '\n' final nao gera Enter/linha extra. */
void test_typed_submit_and_trailing_newline() {
    fake port;
    port.submit_result_value = cyberdeck_serial_keyboard::submit_result::unavailable;
    session unavailable(port.ops());
    CHECK(unavailable.press(10) == status::unavailable);

    fake invalid_port;
    invalid_port.submit_result_value = cyberdeck_serial_keyboard::submit_result::rejected_invalid;
    session invalid(invalid_port.ops());
    CHECK(invalid.press(10) == status::invalid);

    fake newline_port;
    newline_port.planned = {delivery::delivered, delivery::delivered, delivery::delivered};
    session flow(newline_port.ops());
    CHECK(flow.type_text("a\n") == status::delivered);
    /* 'a' + Enter final (sem Enter extra da linha vazia). */
    CHECK(newline_port.submits == 2);
}

int main() {
    test_delivered_prefix_and_release();
    test_fenced_before_enqueue();
    test_mid_stream_cancel_preserves_delivered_prefix();
    test_timeout_retains_and_reaper_cleans_after_completion();
    test_retention_capacity_fails_closed_without_leak();
    test_two_concurrent_waiters_are_isolated();
    test_typed_submit_and_trailing_newline();
    if (failures)
        return 1;
    std::puts("PASS: cyberdeck_serial_keyboard");
    return 0;
}
