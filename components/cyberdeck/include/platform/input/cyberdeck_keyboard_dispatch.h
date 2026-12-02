#pragma once

#include <cstddef>
#include <cstdint>

namespace cyberdeck_keyboard_dispatch {

/* Origem de cada evento de teclado (NEG-INPUT-FENCE-01..06).  A origem e
 * atribuida pelo dispatcher no instante do enfileiramento:
 * - `physical` so pode vir de `submit_physical`, declarado no header PRIVADO
 *   `platform/input/cyberdeck_keyboard_dispatch_physical.h`, cujo unico
 *   chamador de producao e o wrapper fisico `cyberdeck_keyboard_input`;
 * - `remote` vem de `submit_reporting` (serial/HTTP/apps) e do alias `submit`.
 * Nenhuma API aceita a origem como parametro, entao um chamador remoto nao
 * consegue forjar `physical` pela entrada publica. */
enum class event_origin : std::uint8_t { physical, remote };

using callback = void (*)(const char *text, std::size_t length, std::uint8_t modifier, std::uint32_t special_key,
                          event_origin origin, void *context);

/* D1: resultado tipado da submissao remota e do ticket por evento. */
enum class submit_result : std::uint8_t { queued, rejected_fenced, rejected_invalid, unavailable };
enum class delivery_result : std::uint8_t {
    pending,
    delivered,
    cancelled,
    denied_fenced,
    invalid,
    timeout,
    /* Fila ocupada no instante da consulta; tente de novo (nao e resultado). */
    busy,
};

struct submission {
    /* 0 = nao enfileirado; monotono e nunca reutilizado. */
    std::uint32_t token{0};
};

/* Hook de admissao remota: true = remoto permitido.  Chamado SOB o mutex da
 * fila, antes de alocar/enfileirar e de novo imediatamente antes de invocar o
 * handler; deve ser atomico/read-only, sem LVGL/FreeRTOS bloqueante (a politica
 * pura da UI e o produtor).  Ausente = allow. */
using remote_admission = bool (*)(void *context);

/* Metadados da fila de eventos pendentes (peek sem reordenar). */
struct pending_info {
    std::size_t total;
    std::size_t physical;
    std::size_t remote;
};

/* D2b-2a/K: resultado tipado do stop do dispatcher. */
enum class stop_result : std::uint8_t { ack, timeout, invalid };

/* Resultado do dreno seletivo usado pelo fence de input futuro. */
struct drain_result {
    std::size_t discarded_remote;
    std::size_t kept_physical;
};

class dispatcher {
  public:
    bool start(callback handler, void *context);
    /* K: stop tipado.  Fecha a admissao ANTES de qualquer espera e espera
     * bounded pelo handler em voo + ownership async enfileirado.  `ack` libera
     * fila/tickets/handler uma unica vez; `timeout` RETEM fila/tickets/eventos/
     * mutex (callbacks stale seguem seguros) e proibe `start` ate um retry ACK;
     * `invalid` = nada iniciado e nenhum stop pendente. */
    stop_result stop(std::uint32_t timeout_ms);
    /* LEGADO (UI ainda nao migrada): stop bounded de 1000 ms, resultado
     * ignorado.  Substituir pelo overload tipado no caller de UI. */
    void stop();
    bool invalidate_pending();
    /* Alias remoto (compatibilidade): registra origem `remote`. */
    bool submit(const char *text, std::size_t length, std::uint8_t modifier, std::uint32_t special_key,
                bool report = false);
    /* Entrada remota canonica LEGADA (serial/HTTP ate o adapter com token):
     * origem `remote`; devolve true somente quando enfileirou/agendou. */
    bool submit_reporting(const char *text, std::size_t length, std::uint8_t modifier, std::uint32_t special_key,
                          bool report);
    /* D1: submissao remota com resultado tipado e token por evento.  A
     * admissao (hook) e checada SOB o mutex da fila antes de qualquer
     * alocacao/enfileiramento; rejeitado nao consome `s_done`/ticket. */
    submit_result submit_reporting(const char *text, std::size_t length, std::uint8_t modifier,
                                   std::uint32_t special_key, bool report, submission *out);
    /* Espera o resultado sticky do ticket por token.  Timeout NAO reenvia; uma
     * espera posterior devolve o resultado final.  Token 0/evicto ⇒ `invalid`. */
    delivery_result wait_delivered(std::uint32_t token, std::uint32_t timeout_ms);
    /* Consulta nao-bloqueante do resultado sticky. */
    delivery_result delivery_of(std::uint32_t token);
    /* D1: o consumidor DEVE liberar o slot do token depois de consumir o
     * resultado final (delivered/cancelled/denied_fenced).  Enquanto nao
     * liberar, o resultado fica sticky e o slot continua ocupado; com os 8
     * slots ocupados, novos submits com token devolvem `unavailable` (fail
     * closed, sem ticket/fila/async) - nunca ha eviccao de token pendente nem
     * de resultado nao consumido.  Release de token 0, desconhecido, pendente
     * ou repetido devolve false sem efeito. */
    bool release(std::uint32_t token);
    void set_remote_admission(remote_admission hook, void *context);
    /* LEGADO: espera o consumo de um evento submetido com report=true pelo
     * sinal binario global (serial/HTTP atuais). */
    bool wait_delivered(std::uint32_t timeout_ms);
    /* Remove da fila SOMENTE eventos de origem `remote` (fence de input futuro):
     * libera o ticket do evento, completa a entrega reportada (acorda
     * wait_delivered) e preserva os eventos `physical` enfileirados, inclusive
     * Enter/Esc do modal fisico. Nao chama callbacks, nao usa LVGL e nao altera
     * comportamento normal quando nao ha fence. */
    drain_result drain_remote_pending();
    /* Snapshot do que esta na fila, sem consumir nem reordenar. */
    pending_info pending();

  private:
    callback handler_ = nullptr;
    void *context_ = nullptr;
};

} // namespace cyberdeck_keyboard_dispatch
