#pragma once

#include <atomic>
#include <cstdint>

namespace cyberdeck_deinit {

/* D2b-2a/C: coordenador de quiescencia de workers.  Puro C++17 (sem ESP/
 * FreeRTOS/LVGL): o caller de UI (AINDA NAO ligado) injeta as portas reais
 * `cyberdeck_cat_worker_quiesce` e `cyberdeck_completion_worker::quiesce`,
 * ambas bounded e seguras para retry, e o relogio monotonic.  Nao existe
 * teardown/free aqui: `timeout` retem tudo e `shutdown_sticky` impede reinit. */
enum class result : std::uint8_t { ack, timeout, invalid };

struct ports {
    void *context = nullptr;
    /* Relogio monotonic em microssegundos (producao: esp_timer_get_time). */
    std::uint64_t (*now_us)(void *context) = nullptr;
    /* Cada worker recebe o SALDO do MESMO orcamento; false = nao quiesceu. */
    bool (*quiesce_cat)(void *context, std::uint32_t timeout_ms) = nullptr;
    bool (*quiesce_completion)(void *context, std::uint32_t timeout_ms) = nullptr;
};

struct state {
    /* Dono exclusivo do quiesce (test_and_set, nunca espera/spin): duas
     * chamadas concorrentes NAO duplicam workers nem ACK.  O perdedor retorna
     * `timeout` IMEDIATAMENTE, sem ler provas, sem calcular deadline novo e sem
     * chamar worker; o dono termina e o caller pode retentar com budget novo.
     * O dono mantem este flag durante todo o quiesce/retry, entao os campos
     * abaixo so sao lidos/escritos por ele enquanto o detem; callbacks de
     * worker que chamem `quiesce` recursivamente falham fechado (flag ja
     * setado), sem inversao de lock. */
    std::atomic_flag busy = ATOMIC_FLAG_INIT;
    /* Setado no primeiro quiesce (inclusive timeout) e nunca limpo: o dono do
     * ciclo de vida nao pode reinit apos uma tentativa de shutdown. */
    bool shutdown_sticky = false;
    /* Provas por worker: um retry retoma do worker pendente, sem repetir o que
     * ja ACKou (nunca ha falso reinit). */
    bool cat_quiesced = false;
    bool completion_quiesced = false;
};

/* Um deadline monotonic UNICO cobre os dois workers: `cat` recebe o orcamento
 * e o `completion` recebe o saldo recalculado.  Saldo zero (inclusive relogio
 * regressivo) falha fechado sem chamar worker.  `ack` = ambos quiesceram (e
 * idempotente depois disso); `timeout` = somente o estado/recursos retidos OU
 * outro dono esta em quiesce (contenda => fail-closed sem chamar worker);
 * `invalid` = portas ausentes (estado intocado).  Chamar de dentro de um
 * callback de worker ou concorrer com o dono e fail-closed (`timeout`
 * imediato, sem worker/prova/deadline). */
result quiesce(ports &ports, state &state, std::uint32_t budget_ms);

} // namespace cyberdeck_deinit
