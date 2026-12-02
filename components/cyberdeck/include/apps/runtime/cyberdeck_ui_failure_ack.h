#pragma once

#include <atomic>
#include <cstdint>

namespace cyberdeck_ui_failure {

/* A1: coordenador PURO do ACK de falha de UI (C++17, sem ESP/FreeRTOS/LVGL).
 * Ordem unica: remocao do listener Wi-Fi (W) -> stop tipado do keyboard
 * dispatcher (K) -> quiesce dos workers (C) -> drain nao destrutivo dos cliques
 * sinteticos (D), sob UM deadline monotonic.  Nao faz deinit/free/reboot/chamada
 * LVGL: so decide e devolve estado tipado.  `stage::click` foi ACRESCENTADO AO
 * FIM para preservar os valores numericos ja persistidos/diagnosticados. */
enum class stage : std::uint8_t { none, wifi_listener, keyboard, workers, click };
enum class step : std::uint8_t { ack, timeout, invalid };
enum class verdict : std::uint8_t { ack, timeout, invalid };

struct ports {
    void *context = nullptr;
    /* Relogio monotonic em us (producao: esp_timer_get_time). */
    std::uint64_t (*now_us)(void *context) = nullptr;
    /* Adaptadores reais: W = wifi_mgr_remove_state_callback_bounded com saldo;
     * K = dispatcher.stop(saldo); C = deinit coordinator quiesce(saldo);
     * D = injector drain_pending(saldo) (nao destrutivo, mesmo saldo). */
    step (*remove_wifi_listener)(void *context, std::uint32_t timeout_ms) = nullptr;
    step (*stop_keyboard)(void *context, std::uint32_t timeout_ms) = nullptr;
    step (*quiesce_workers)(void *context, std::uint32_t timeout_ms) = nullptr;
    step (*drain_clicks)(void *context, std::uint32_t timeout_ms) = nullptr;
};

struct state {
    /* Dono exclusivo (test_and_set, 0-wait): concorrencia => timeout tipado. */
    std::atomic_flag busy = ATOMIC_FLAG_INIT;
    /* Sticky a partir da primeira tentativa valida; nunca limpo. */
    bool shutdown_sticky = false;
    /* Presenca por recurso: ausente => estagio pulado (nada a quiescer). */
    bool wifi_present = false;
    bool keyboard_present = false;
    bool workers_present = false;
    /* Provas por estagio: retry retoma do pendente, sem refazer ACK. */
    bool wifi_acked = false;
    bool keyboard_acked = false;
    bool workers_acked = false;
    /* D: sempre executado (fail-closed), sem flag de presenca inventada; nulo no
     * `ports` nega a chamada inteira (estado intocado, nunca ACK sem prova). */
    bool click_acked = false;
};

struct result_info {
    verdict outcome = verdict::invalid;
    /* Estagio onde parou/onde a falha ocorreu; `none` quando ack completo. */
    stage at = stage::none;
    /* Causa tipada do estagio (ack quando `outcome == ack`). */
    step cause = step::ack;
};

/* Um deadline para os QUATRO estagios; saldo zero/relogio regressivo falham
 * fechado sem chamar porta.  Nenhum estagio avanca depois de falhar; `ack` so
 * com todos os estagios presentes ACKados (idempotente depois disso). */
result_info run(ports &ports, state &state, std::uint32_t budget_ms);

} // namespace cyberdeck_ui_failure
