#pragma once

#include <cstdint>

/* Vocabulario compartilhado da familia `cyberdeck_wifi_runner` (start e stop).
 * C++17 puro, sem ESP/FreeRTOS/LVGL: apenas constantes e resultados tipados que
 * os dois runners e suas portas trocam.  A maquina de fases NAO fica aqui:
 * `cyberdeck_wifi_lifecycle` continua sendo a unica (ver
 * `cyberdeck_wifi_stop_lifecycle.h`). */
namespace cyberdeck_wifi_runner {

/* Teto do orcamento aceito pelo manager (derivado; o teste nao fixa literal).
 * Fonte UNICA do budget compartilhado entre stop e start/rollback. */
inline constexpr std::uint32_t k_max_budget_ms = 10000;

/* Resultado do stop/retry. */
enum class outcome : std::uint8_t { stopped, already_stopped, timeout, invalid_state };

/* Resultado do start.  `started` so depois de resume+notify; nenhuma falha
 * publica estado nem deixa a fase em `running`. */
enum class start_outcome : std::uint8_t { started, already_running, timeout, invalid_state };

/* Teardown observado: erro NAO benigno retem tudo e falha fechado. */
enum class step : std::uint8_t { confirmed, benign_absent, error };

enum class join_result : std::uint8_t { joined, retained };
enum class wipe_result : std::uint8_t { done, not_created, retained };
enum class timers_result : std::uint8_t { deleted, retained };

} // namespace cyberdeck_wifi_runner
