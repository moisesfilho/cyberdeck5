#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "apps/wifi/wifi_mgr.h"

namespace cyberdeck_wifi_state_listeners {

/* Hooks injetaveis (producao: semaforo FreeRTOS + task handle; host: fake). */
struct hooks {
    void *context = nullptr;
    /* true = lock adquirido dentro de timeout_ms; UINT32_MAX = sem limite. */
    bool (*lock)(void *context, std::uint32_t timeout_ms) = nullptr;
    void (*unlock)(void *context) = nullptr;
    /* Handle opaco da task atual (nullptr fora de task). */
    void *(*current_task)(void *context) = nullptr;
    /* Relogio monotonic em MICROSSEGUNDOS (producao: esp_timer_get_time; host:
     * std::chrono::steady_clock).  E a UNICA fonte do deadline de
     * quiesce_dispatch: sem ele nao existe prova de tempo decorrido e o
     * quiesce responde invalid_state (nunca timeout/ACK nao-provado). */
    std::uint64_t (*now_us)(void *context) = nullptr;
};

enum class add_result { added, duplicate, invalid, full };
enum class remove_result { removed, absent, timeout, reentrant, invalid };
enum class dispatch_result { dispatched, empty, reentrant, quiesced };
enum class quiesce_result { ack, timeout, invalid_state };

/* Registro puro dos listeners de estado do Wi-Fi (extraido do wifi_mgr).
 *
 * Mantem a MESMA semantica: dedup por (cb,ctx), capacidade bounded, lock
 * injetado em volta de cada callback, marker nested-safe por RAII (task atual
 * salva/restaurada), guarda reentrante ANTES do lock e remocao bounded com ACK
 * (sucesso => nao registrado e nenhum callback em voo).  Callback roda sob o
 * lock, como antes; o consumo da fila/snapshot continua no wifi_mgr. */
class registry {
  public:
    /* Deve casar com WIFI_MGR_MAX_STATE_LISTENERS (static_assert no produtor). */
    static constexpr std::size_t capacity = 4;

    explicit registry(const hooks &ops = {}) noexcept;
    registry(const registry &) = delete;
    registry &operator=(const registry &) = delete;

    /* Limpa a lista com ACK: true somente com o lock injetado adquirido e
     * entradas/marker limpos.  timeout => false e NADA e limpo (retido). */
    bool reset(std::uint32_t timeout_ms);
    /* Overload com o orcamento padrao bounded (1000 ms), com o mesmo status/ACK. */
    bool reset();
    add_result add(wifi_state_cb_t cb, void *ctx);
    remove_result remove_bounded(wifi_state_cb_t cb, void *ctx, std::uint32_t timeout_ms);
    dispatch_result dispatch(const wifi_status_t *status, bool enabled);
    /* Guarda que o wifi_mgr consulta ANTES de consumir o snapshot coalescido:
     * dispatch recursivo na mesma task retorna sem tocar a fila. */
    bool dispatching_on_current_task();
    /* Alias curto usado pelo produtor (mesma checagem). */
    bool dispatching();

    /* Quiesce bounded da admissao de dispatch para a geracao de stop.
     *
     * Fecha a admissao e espera, dentro de UM deadline de parede (relogio
     * monotonic injetado em `hooks::now_us`), tanto o callback em voo quanto os
     * entrantes JA admitidos que aguardam o mutex (callbacks rodam sob o mutex
     * injetado). O deadline e unico: o poll de entrantes e a aquisicao final do
     * lock dividem o MESMO orcamento; saldo zero nunca espera. Nao toca nos
     * slots: capacidade, ordem e dedup permanecem intactos.
     *
     *   ack           => nenhum callback roda mais ate resume_dispatch(); o
     *                    mutex nao esta retido pelo registro (o chamador e o
     *                    dono dos recursos e pode remove-los com seguranca).
     *                    So apos entrants==0 E lock adquirido dentro do
     *                    deadline (nenhum ACK pos-deadline).
     *   timeout       => NADA foi liberado nem resetado; a admissao CONTINUA
     *                    fechada (fail-closed) e o chamador deve reter
     *                    slots/mutex/fila/contexto e repetir o quiesce.
     *   invalid_state => sem hooks de lock, sem relogio monotonic ou timeout
     *                    sem limite; estado inalterado (admissao nao fecha).
     * UINT32_MAX e rejeitado: quiesce e sempre bounded.  timeout_ms == 0 nao
     * espera nada (retorna timeout sem tentar o lock). */
    quiesce_result quiesce_dispatch(std::uint32_t timeout_ms);
    /* Reabre a admissao para um start valido (fila/worker ja prontos).  So
     * retorna true quando o registro esta quiesced e sem entrante em voo; o
     * registro nao decide se o start e valido.  Retorna false tambem quando a
     * admissao ja estava aberta (primeiro start): o chamador deve tratar
     * `dispatch_quiesced() == false` como pronto, nao como falha. */
    bool resume_dispatch();
    /* Observacao read-only da admissao (true = fechada por quiesce). */
    bool dispatch_quiesced() const;

    std::size_t count() const;

  private:
    struct entry {
        wifi_state_cb_t cb = nullptr;
        void *ctx = nullptr;
    };
    /* Admissao de dispatch: contador de entrantes + fechamento para a geracao
     * de stop (double-check evita que um entrante "fure" o fechamento). */
    bool admit_dispatch();
    void retire_dispatch();
    hooks ops_{};
    entry entries_[capacity]{};
    std::atomic<void *> dispatch_task_{nullptr};
    std::atomic<bool> closed_{false};
    std::atomic<std::uint32_t> entrants_{0};
};

} // namespace cyberdeck_wifi_state_listeners
