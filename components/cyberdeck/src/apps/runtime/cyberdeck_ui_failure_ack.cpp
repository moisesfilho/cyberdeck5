#include "apps/runtime/cyberdeck_ui_failure_ack.h"

namespace cyberdeck_ui_failure {
namespace {
constexpr std::uint64_t k_us_per_ms = 1000;
constexpr std::uint64_t k_max_budget_ms = 600000;

struct busy_release {
    std::atomic_flag &flag;
    ~busy_release() {
        flag.clear(std::memory_order_release);
    }
};
} // namespace

result_info run(ports &p, state &s, std::uint32_t budget_ms) {
    result_info info;
    if (p.now_us == nullptr || p.remove_wifi_listener == nullptr || p.stop_keyboard == nullptr ||
        p.quiesce_workers == nullptr || p.drain_clicks == nullptr) {
        info.outcome = verdict::invalid; /* estado intocado */
        info.at = stage::none;
        info.cause = step::invalid; /* causa tipada: portas ausentes */
        return info;
    }
    /* Dono exclusivo 0-wait: concorrencia nao roda estagio nem publica ACK. */
    if (s.busy.test_and_set(std::memory_order_acquire)) {
        info.outcome = verdict::timeout;
        info.cause = step::timeout;
        return info;
    }
    busy_release release{s.busy};

    const std::uint64_t budget = budget_ms > k_max_budget_ms ? k_max_budget_ms : budget_ms;
    const std::uint64_t start_us = p.now_us(p.context);
    const std::uint64_t delta_us = budget * k_us_per_ms;
    const std::uint64_t deadline_us = start_us > UINT64_MAX - delta_us ? UINT64_MAX : start_us + delta_us;
    const auto remaining_ms = [&]() -> std::uint32_t {
        const std::uint64_t now_us = p.now_us(p.context);
        if (now_us < start_us || now_us >= deadline_us)
            return 0;
        const std::uint64_t us = deadline_us - now_us;
        const std::uint64_t ms = (us + (k_us_per_ms - 1)) / k_us_per_ms;
        return ms > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(ms);
    };

    s.shutdown_sticky = true; /* sticky a partir daqui: nunca reinit */

    const auto run_stage = [&](stage which, bool present, bool &acked, step (*call)(void *, std::uint32_t)) {
        info.at = which;
        if (!present || acked) {
            info.cause = step::ack; /* ausente ou ja provado: nao repete */
            return true;
        }
        const std::uint32_t budget_left = remaining_ms();
        if (budget_left == 0) {
            info.outcome = verdict::timeout;
            info.cause = step::timeout;
            return false;
        }
        const step outcome = call(p.context, budget_left);
        info.cause = outcome;
        if (outcome == step::ack) {
            acked = true;
            return true;
        }
        info.outcome = outcome == step::invalid ? verdict::invalid : verdict::timeout;
        return false; /* falhou: nao avanca e retem as provas anteriores */
    };

    if (!run_stage(stage::wifi_listener, s.wifi_present, s.wifi_acked, p.remove_wifi_listener))
        return info;
    if (!run_stage(stage::keyboard, s.keyboard_present, s.keyboard_acked, p.stop_keyboard))
        return info;
    if (!run_stage(stage::workers, s.workers_present, s.workers_acked, p.quiesce_workers))
        return info;
    /* D: SEMPRE executado (present=true).  Nao existe flag de presenca: um
     * injector sem jobs responde ACK trivial com os tres contadores em zero, e a
     * chamada recebe o MESMO saldo (nenhum segundo relogio/budget).  Timeout
     * retem jobs/targets e aceita retry; nunca ha cancel/free/teardown aqui. */
    if (!run_stage(stage::click, true, s.click_acked, p.drain_clicks))
        return info;

    info.outcome = verdict::ack;
    info.at = stage::none;
    info.cause = step::ack;
    return info;
}

} // namespace cyberdeck_ui_failure
