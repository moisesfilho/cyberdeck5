#pragma once

#include <cstdint>

#include "apps/wifi/cyberdeck_wifi_runner_common.h"
#include "apps/wifi/cyberdeck_wifi_stop_lifecycle.h"

/* Runner do STOP/RETRY do Wi-Fi.  A extracao do START/ROLLBACK vive em
 * `cyberdeck_wifi_start_runner.h`, na MESMA familia de portas e compartilhando
 * este vocabulario (`cyberdeck_wifi_runner_common.h`); o seam continua a UNICA
 * maquina de fases para as duas operacoes.  C++17 puro, sem ESP/FreeRTOS/LVGL:
 * a orquestracao do stop vive neste TU e e dirigida por portas ESP ESTREITAS e
 * tipadas, montadas uma unica vez por `wifi_mgr_stop`.
 * `cyberdeck_wifi_lifecycle::lifecycle` continua a UNICA maquina de fases: o
 * runner so dirige `begin_stop`/`on_scan_lock`/`on_join`/`on_quiesce`/
 * `finish_stop`, sem enum/contador de fase proprio.
 *
 * LIMITACAO DECLARADA (B5) - o que `stopped` significa:
 * "O deadline do stop limita apenas as esperas controladas pelo
 * runner/adapters (lock de scan, quiesce de listeners, quiesce/join dos
 * workers, wipe com mutex e delete de timers). Ele NAO limita a execucao de
 * `esp_wifi_stop`, `esp_wifi_deinit`, `esp_netif_destroy`,
 * `esp_event_loop_delete_default` nem o chaveamento de energia do radio, porque
 * essas APIs nao expoem timeout nem ACK verificavel. Portanto `stopped`
 * significa: todas as esperas do runner concluidas dentro do orcamento E todas
 * as chamadas de teardown retornaram `confirmed`/`benign_absent`; nao e prova
 * end-to-end de que driver/netif/event loop terminaram em tempo limitado."
 *
 * Ordem observavel do caminho normal (golden): invalidar token/geracao/flags ->
 * scan (lock bounded, cancelamento) -> xTimerStop(0) -> esp_wifi_scan_stop ->
 * unregister de handlers -> join evento -> join net -> quiesce -> wipe ->
 * esp_wifi_stop/deinit -> netif -> event loop -> radio off -> delete de timers
 * (bounded) -> fila/mutex -> coordenadores -> finish_stop(). */
namespace cyberdeck_wifi_runner {

/* Cap do lock de estado de scan; o timeout efetivo e min(cap, saldo) (A1). */
inline constexpr std::uint32_t k_scan_lock_cap_ms = 100;

enum class lock_result : std::uint8_t { acquired, retained };
enum class quiesce_result : std::uint8_t { acked, timeout, invalid };

struct ports {
    void *context = nullptr;
    /* Dono unico (RUNNER-01): mesma flag do manager (`lifecycle_busy`); `false`
     * => outra operacao roda e NADA e tocado. */
    bool (*try_enter)(void *context) = nullptr;
    void (*leave)(void *context) = nullptr;
    /* Relogio monotonico em us (producao: esp_timer_get_time). */
    std::uint64_t (*now_us)(void *context) = nullptr;
    /* Invalida token/geracao/flags (idempotente, tambem no retry). */
    void (*invalidate)(void *context) = nullptr;
    /* Lock do estado de scan com timeout JA derivado do saldo (A1). */
    lock_result (*scan_lock)(void *context, std::uint32_t timeout_ms) = nullptr;
    /* Invalida generation/token/ctx do scan (somente com o lock adquirido). */
    void (*invalidate_scan_state)(void *context) = nullptr;
    /* LIBERA o lock de scan: chamado exatamente UMA vez em todo caminho com
     * take bem-sucedido (sucesso, erro de scan, timeout e retry), antes de
     * qualquer delete/teardown.  Mutex nao recursivo: sem isto o retry nao
     * readquire e o manager apagaria um mutex tomado (B-W1). */
    void (*scan_unlock)(void *context) = nullptr;
    /* xTimerStop(handle, 0) dos tres timers (nao bloqueia). */
    void (*stop_timers)(void *context) = nullptr;
    /* esp_wifi_scan_stop(). */
    void (*scan_stop)(void *context) = nullptr;
    /* Unregister dos handlers registrados (A3: benign_absent so comprovado). */
    step (*unregister_handlers)(void *context) = nullptr;
    /* Joins dos workers, cada um com o saldo da MESMA operacao. */
    join_result (*join_event)(void *context, std::uint32_t timeout_ms) = nullptr;
    join_result (*join_net)(void *context, std::uint32_t timeout_ms) = nullptr;
    /* Quiesce bounded da admissao de listeners (0 => nao chamado). */
    quiesce_result (*quiesce_listeners)(void *context, std::uint32_t timeout_ms) = nullptr;
    /* Wipe sensivel com o mutex bounded pelo saldo (A4). */
    wipe_result (*wipe_sensitive)(void *context) = nullptr;
    /* Teardown observado, um por recurso (A3). */
    step (*stop_radio)(void *context) = nullptr;
    step (*deinit_radio)(void *context) = nullptr;
    step (*destroy_netif)(void *context) = nullptr;
    step (*delete_event_loop)(void *context) = nullptr;
    step (*disable_radio_power)(void *context) = nullptr;
    /* xTimerDelete dos tres timers com bloqueio derivado do saldo (A2). */
    timers_result (*delete_timers)(void *context, std::uint32_t timeout_ms) = nullptr;
    /* Libera filas/mutexes de worker (somente apos teardown confirmado). */
    void (*release_queue_and_mutexes)(void *context) = nullptr;
    /* Teardown/reset dos coordenadores de persistencia. */
    void (*teardown_coordinators)(void *context) = nullptr;
};

/* Executa o stop/retry.  Sem portas opcionais: qualquer porta nula =>
 * `invalid_state` sem tocar o seam (fail-closed de binding). */
outcome run(cyberdeck_wifi_lifecycle::lifecycle &seam, const ports &ports, std::uint32_t timeout_ms);

} // namespace cyberdeck_wifi_runner
