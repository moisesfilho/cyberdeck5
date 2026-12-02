#include "apps/runtime/cyberdeck_deinit_coordinator.h"

namespace cyberdeck_deinit {

namespace {
constexpr std::uint64_t k_us_per_ms = 1000;
constexpr std::uint64_t k_max_budget_ms = 600000; /* teto defensivo (10 min) */
/* Sem spin de contenda: a colisao de posse falha fechada imediatamente. */
} // namespace

result quiesce(ports &ports_ref, state &state_ref, std::uint32_t budget_ms) {
    if (ports_ref.now_us == nullptr || ports_ref.quiesce_cat == nullptr || ports_ref.quiesce_completion == nullptr)
        return result::invalid; /* nada iniciado: estado intocado */

    /* Posse exclusiva O(1): se outro dono esta em quiesce/retry, falha fechada
     * imediatamente — sem spin, sem relogio/novo deadline, sem ler provas e sem
     * chamar worker.  O dono termina e o caller pode retentar com budget novo.
     * Callback de worker que reentre cai aqui (sem inversao de lock). */
    if (state_ref.busy.test_and_set(std::memory_order_acquire))
        return result::timeout;
    struct busy_release {
        std::atomic_flag &flag;
        ~busy_release() {
            flag.clear(std::memory_order_release);
        }
    } release{state_ref.busy};

    /* Deadline do DONO (nunca de um concorrente), valido durante o quiesce. */
    const std::uint64_t budget = budget_ms > k_max_budget_ms ? k_max_budget_ms : budget_ms;
    const std::uint64_t start_us = ports_ref.now_us(ports_ref.context);
    const std::uint64_t delta_us = budget * k_us_per_ms;
    const std::uint64_t deadline_us = start_us > UINT64_MAX - delta_us ? UINT64_MAX : start_us + delta_us;
    const auto remaining_ms = [&]() -> std::uint32_t {
        const std::uint64_t now_us = ports_ref.now_us(ports_ref.context);
        if (now_us < start_us || now_us >= deadline_us)
            return 0; /* relogio regressivo ou deadline expirado: sem saldo */
        const std::uint64_t us = deadline_us - now_us;
        const std::uint64_t ms = (us + (k_us_per_ms - 1)) / k_us_per_ms;
        return ms > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(ms);
    };

    if (state_ref.completion_quiesced)
        return result::ack; /* ja concluido: idempotente, sem tocar nas portas */

    /* A partir daqui o shutdown e sticky: nenhuma tentativa autoriza reinit. */
    state_ref.shutdown_sticky = true;

    if (!state_ref.cat_quiesced) {
        const std::uint32_t cat_ms = remaining_ms();
        if (cat_ms == 0)
            return result::timeout; /* saldo zero nao chama worker */
        if (!ports_ref.quiesce_cat(ports_ref.context, cat_ms))
            return result::timeout; /* retem filas/eventos/ctx; retry retoma aqui */
        state_ref.cat_quiesced = true;
    }

    const std::uint32_t completion_ms = remaining_ms();
    if (completion_ms == 0)
        return result::timeout; /* saldo zero: nao chama o segundo worker */
    if (!ports_ref.quiesce_completion(ports_ref.context, completion_ms))
        return result::timeout; /* cat ja provado: retry so repete o completion */
    state_ref.completion_quiesced = true;
    return result::ack;
}

} // namespace cyberdeck_deinit
