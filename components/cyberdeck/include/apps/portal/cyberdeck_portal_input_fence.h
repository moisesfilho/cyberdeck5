#pragma once

#include <cstdint>
#include <mutex>

namespace cyberdeck_portal::input_fence {

/* Origens de entrada do dispositivo (NEG-INPUT-FENCE-01..06). */
enum class source : std::uint8_t { physical, remote };

enum class decision : std::uint8_t { allow, deny_remote, deny_physical_outside_confirmation };

/* Reserva atomica do ingress remoto HTTP contra o arm (NEG-INPUT-HTTP-01..11).
 * `commit` enfileira o job com espera ZERO e devolve 0 (enfileirado), 1 (fence
 * detectado no commit) ou 2 (backpressure).  O commit roda SOB o mesmo mutex
 * da politica que `arm()` (linearizado: o arm espera o enqueue terminar), na
 * ordem politica->fila HTTP; nenhum caminho segura a fila HTTP e adquire a
 * politica, e `commit` NAO pode chamar a politica (sem reentrancia).  Assim
 * `reserved`/202 nunca acontece depois do arm; um job admitido pre-arm fica
 * enfileirado e pode ser cancelado depois. */
enum class reserve_result : std::uint8_t { reserved, fenced, backpressure };
using remote_commit = int (*)(void *context);

/* O fence entra em producao junto do lifecycle do portal: existe tela fisica
 * com `Fechar`, o pedido de fechamento apenas enfileira (nunca para o HTTP nem
 * o SD) e a restauracao so libera a entrada depois de todos os owners voltarem
 * ao gate SD normal.  Ainda assim `cyberdeck_ui_portal_input_fence` falha
 * fechado em timeout e deixa teclado e cliques pausados. */
constexpr bool k_arm_allowed = true;

/* Politica compartilhada de admissao de entrada.
 *
 * - Antes de `arm()` e inerte: tudo e permitido (comportamento normal).
 * - Depois de `arm()`, `remote` e sempre
 *   negado e `physical` so passa quando a confirmacao fisica (modal OTA hoje,
 *   hook do portal no futuro) esta ativa.  Enter/Esc fisicos continuam
 *   entregues ao modal; toque genuino nao passa por esta politica.
 * - `arm()` e idempotente e `mark_timeout()` deixa o fence armado (fail-closed).
 *   Somente o dono do lifecycle pode chamar `resume_after_restore` DEPOIS do
 *   stop/drain do portal e da prova de restauracao dos owners normais. O
 *   parametro `restored` nao e prova: o chamador precisa obte-la previamente.
 * A politica tem mutex proprio e nunca toca LVGL/FreeRTOS, entao pode ser
 * avaliada de qualquer task sem segurar o lock do display. */
class policy {
  public:
    policy() = default;
    policy(const policy &) = delete;
    policy &operator=(const policy &) = delete;

    void arm();
    void mark_timeout();
    bool resume_after_restore(bool restored);
    decision admit(source origin, bool physical_confirmation_active) const;
    reserve_result reserve_remote(remote_commit commit, void *context);
    bool armed() const;
    bool timed_out() const;
    std::uint32_t denied_remote() const;
    std::uint64_t reservations() const;

  private:
    mutable std::mutex mutex_{};
    bool armed_ = false;
    bool timed_out_ = false;
    mutable std::uint32_t denied_remote_ = 0;
    std::uint64_t reservations_ = 0;
};

} // namespace cyberdeck_portal::input_fence
