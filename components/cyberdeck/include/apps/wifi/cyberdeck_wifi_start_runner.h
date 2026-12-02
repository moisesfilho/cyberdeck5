#pragma once

#include <cstdint>

#include "apps/wifi/cyberdeck_wifi_runner_common.h"
#include "apps/wifi/cyberdeck_wifi_stop_lifecycle.h"

/* Runner do START/ROLLBACK do Wi-Fi - MESMA familia do stop
 * (`cyberdeck_wifi_stop_runner.h`), com o vocabulario tipado compartilhado em
 * `cyberdeck_wifi_runner_common.h`.  C++17 puro, sem ESP/FreeRTOS/LVGL: a
 * orquestracao do start e do rollback vive neste TU e e dirigida por portas ESP
 * estreitas, montadas uma unica vez por `wifi_mgr_start`.
 * `cyberdeck_wifi_lifecycle::lifecycle` continua a UNICA maquina de fases: o
 * runner so dirige `begin_start`/`on_resume`/`on_rollback_join`/
 * `on_rollback_cleanup`/`take_discard_before_resume`/`take_publish_after_resume`.
 *
 * ORCAMENTO: o valor vem de `k_max_budget_ms` (fonte unica), clampa
 * `UINT32_MAX` e cobre a operacao INTEIRA - o rollback disparado por um start
 * falho consome o SALDO DA MESMA deadline, nunca um orcamento novo.  Toda
 * espera controlada recebe o saldo do momento; saldo insuficiente antes de uma
 * espera falha fechado, sem encurtar a espera fisica.
 *
 * FALHA DE START (fail-closed, sem retry/reboot automatico):
 *  - falha tipada de espera controlada (saldo 0/expirado, relogio regressivo,
 *    settle do rail sem saldo, join/wipe/timer nao confirmados) => `timeout`,
 *    recursos RETIDOS e quarentena com a pendencia provada;
 *  - erro de criacao/registro/transicao => `invalid_state`; o rollback observado
 *    roda com o saldo restante e so publica `stopped` se TODO teardown retornar
 *    `confirmed`/`benign_absent`; qualquer etapa nao confirmada retem tudo e
 *    quarentena com `cleanup_pending` (joins provados) ou `worker_join_pending`
 *    (joins nao provados);
 *  - nenhuma falha publica estado (`publish_state` so no sucesso), nao entrega
 *    snapshot stale (`xQueueReset` observado ANTES do resume) e nao deixa
 *    `running`;
 *  - a quarentena so sai por stop-retry (`cleanup_pending`/`worker_join_pending`)
 *    e o retry executa apenas o que falta; nao existe retry interno do start.
 *
 * LIMITACAO DECLARADA (B5-analoga) - o que `running`/rollback significam:
 * "O deadline do start/rollback limita apenas as esperas controladas pelo
 * runner/adapters (settle do rail de hospedagem, joins dos workers, wipe com
 * mutex, delete de timers e o teardown observado). Ele NAO limita
 * `esp_hosted_init`, `esp_hosted_connect_to_slave`, `esp_wifi_init`,
 * `esp_wifi_start`, `esp_wifi_stop`, `esp_wifi_deinit`, `esp_netif_destroy`,
 * `esp_event_loop_delete_default` nem o chaveamento de energia do radio, porque
 * essas APIs nao expoem timeout nem ACK verificavel. Portanto `running`
 * significa: todas as esperas do runner concluidas dentro do orcamento, o
 * settle cobrado do saldo, o reset da fila observado, a admissao de listeners
 * reaberta e o snapshot publicado; e `stopped` no rollback significa que todas
 * as chamadas de teardown retornaram `confirmed`/`benign_absent`. Nenhum dos
 * dois e prova end-to-end de tempo limitado."
 *
 * Ordem observavel do caminho normal (golden): reset de sinais -> primitivas ->
 * filas -> coordenador -> estado/NVS -> hosted (settle cobrado) -> config do SD
 * -> netif -> event loop -> netif STA -> wifi_init -> mode -> handlers ->
 * timers -> event worker -> esp_wifi_start -> scan timer -> net worker ->
 * started -> xQueueReset observado -> resume -> notify -> OK. */
namespace cyberdeck_wifi_runner {

enum class create_result : std::uint8_t { created, error };
enum class init_result : std::uint8_t { ok, error };
enum class worker_result : std::uint8_t { created, exists, error };
enum class load_result : std::uint8_t { loaded, none };
enum class hosted_result : std::uint8_t { ready, timeout, error };
/* `xQueueReset` observado: `not_created` e aceito somente quando a fila
 * coalescida nao existe (mesmo contrato do wipe do stop). */
enum class discard_result : std::uint8_t { done, not_created, error };
enum class resume_result : std::uint8_t { resumed, already_open, blocked };

struct start_ports {
    void *context = nullptr;
    /* Dono unico: mesma flag (`lifecycle_busy`) usada por stop/start/rollback. */
    bool (*try_enter)(void *context) = nullptr;
    void (*leave)(void *context) = nullptr;
    /* Relogio monotonico em us (producao: esp_timer_get_time). */
    std::uint64_t (*now_us)(void *context) = nullptr;
    /* Pre-condicoes que o seam nao enxerga (handles/quarentena de worker):
     * `false` recusa a criacao; o runner ainda executa rollback observado para
     * limpar somente recursos cujo join/teardown seja confirmado. */
    bool (*startable)(void *context) = nullptr;
    /* Zera os sinais de operacao (stop requested/pendings) antes de criar. */
    void (*reset_signals)(void *context) = nullptr;
    create_result (*create_primitives)(void *context) = nullptr;
    create_result (*create_queues)(void *context) = nullptr;
    init_result (*init_coordinator)(void *context) = nullptr;
    /* Carrega enabled/NVS e zera conexao/SSID do ciclo anterior. */
    void (*prepare_state)(void *context) = nullptr;
    /* Hospedagem: envia o SALDO do momento.  `timeout` = settle sem saldo
     * (falha fechada ANTES da espera fisica); `error` = API ESP falhou. */
    hosted_result (*hosted_prepare)(void *context, std::uint32_t budget_ms) = nullptr;
    /* Config do SD: `none` cobre mount/load falho (limpa segredo e segue). */
    load_result (*load_config)(void *context) = nullptr;
    init_result (*init_netif_stack)(void *context) = nullptr;
    init_result (*create_event_loop)(void *context) = nullptr;
    init_result (*create_netif)(void *context) = nullptr;
    init_result (*wifi_init)(void *context) = nullptr;
    init_result (*set_mode)(void *context) = nullptr;
    init_result (*register_handlers)(void *context) = nullptr;
    create_result (*create_timers)(void *context) = nullptr;
    worker_result (*create_event_worker)(void *context) = nullptr;
    init_result (*start_radio)(void *context) = nullptr;
    init_result (*start_scan_timer)(void *context) = nullptr;
    worker_result (*create_net_worker)(void *context) = nullptr;
    /* Sinaliza `started` antes de reiniciar a admissao (callbacks observam). */
    void (*mark_started)(void *context) = nullptr;
    discard_result (*discard_snapshot)(void *context) = nullptr;
    resume_result (*resume_admission)(void *context) = nullptr;
    /* Notify coalescido: nunca chama clientes na task de start. */
    void (*publish_state)(void *context) = nullptr;
    /* --- Rollback: mesmas portas tipadas do stop (mesma implementacao). --- */
    void (*invalidate)(void *context) = nullptr;
    join_result (*join_event)(void *context, std::uint32_t timeout_ms) = nullptr;
    join_result (*join_net)(void *context, std::uint32_t timeout_ms) = nullptr;
    /* Wipe com mutex bounded pelo SALDO da operacao (0 => sem espera). */
    wipe_result (*wipe_sensitive)(void *context) = nullptr;
    timers_result (*delete_timers)(void *context, std::uint32_t timeout_ms) = nullptr;
    step (*unregister_handlers)(void *context) = nullptr;
    step (*stop_radio)(void *context) = nullptr;
    step (*deinit_radio)(void *context) = nullptr;
    step (*destroy_netif)(void *context) = nullptr;
    step (*delete_event_loop)(void *context) = nullptr;
    step (*disable_radio_power)(void *context) = nullptr;
    void (*release_queue_and_mutexes)(void *context) = nullptr;
    /* Limpa scan/cfg/conexao/flags do ciclo falho (nunca antes do join). */
    void (*clear_start_state)(void *context) = nullptr;
    void (*teardown_coordinators)(void *context) = nullptr;
};

/* Executa start + rollback.  Porta nula => `invalid_state` sem tocar o seam.
 * `timeout_ms == UINT32_MAX` => `k_max_budget_ms`; `0` => falha tipada sem
 * porta e sem transicao de fase. */
start_outcome run_start(cyberdeck_wifi_lifecycle::lifecycle &seam, const start_ports &ports, std::uint32_t timeout_ms);

} // namespace cyberdeck_wifi_runner
