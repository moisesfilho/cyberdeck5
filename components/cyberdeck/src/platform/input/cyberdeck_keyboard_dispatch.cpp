#include "platform/input/cyberdeck_keyboard_dispatch.h"
#include "platform/input/cyberdeck_keyboard_dispatch_physical.h"

#include <atomic>
#include <cstdlib>
#include <cstring>

#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"

namespace cyberdeck_keyboard_dispatch {
namespace {

constexpr UBaseType_t k_queue_capacity = 8;
/* Resultado sticky por token: precisa caber os 8 eventos ativos mais os
 * resultados ja entregues e ainda NAO consumidos (release pelo chamador).  Sem
 * eviccao: ao esgotar, submit com token falha fechado com `unavailable`. */
constexpr UBaseType_t k_completion_capacity = 32;

struct event {
    std::size_t length;
    std::uint8_t modifier;
    std::uint32_t special_key;
    std::uint64_t generation;
    std::uint32_t token;
    event_origin origin;
    bool report;
    char text[];
};

struct callback_ticket {
    bool in_use = false;
    std::uintptr_t identity = 0;
    std::uint64_t generation = 0;
    std::uint32_t token = 0;
    event *pending = nullptr;
};

/* Resultado sticky por token (D1).  Capacidade igual a fila: um ticket pendente
 * nunca e evictado, porque um novo submit so reserva um slot final. */
struct completion_record {
    std::uint32_t token = 0;
    delivery_result result = delivery_result::invalid;
};

QueueHandle_t s_queue = nullptr;
SemaphoreHandle_t s_mutex = nullptr;
SemaphoreHandle_t s_done = nullptr;
callback_ticket s_tickets[k_queue_capacity]{};
completion_record s_completions[k_completion_capacity]{};
UBaseType_t s_completion_cursor = 0;
callback s_handler = nullptr;
void *s_context = nullptr;
std::uint64_t s_generation = 0;
bool s_generation_exhausted = false;
std::uintptr_t s_next_ticket_identity = 1;
bool s_ticket_identity_exhausted = false;
std::uint32_t s_next_token = 1;
bool s_token_exhausted = false;
remote_admission s_remote_admission = nullptr;
void *s_remote_admission_context = nullptr;
/* K: admissao fechada atomicamente no stop e handler em voo (incrementado sob o
 * mutex antes de invocar e decrementado so depois do retorno). */
std::atomic<bool> s_admission_closed{false};
std::atomic<std::uint32_t> s_inflight{0};
/* Stop anterior terminou em timeout: start proibido ate um retry ACK.
 * Atomics porque o stop os consulta/publica SEM esperar o mutex (deadline). */
std::atomic<bool> s_stop_pending{false};
std::atomic<bool> s_session_active{false};
constexpr std::uint32_t k_legacy_stop_timeout_ms = 1000;

callback_ticket *find_ticket(std::uintptr_t identity) {
    for (auto &ticket : s_tickets) {
        if (ticket.in_use && ticket.identity == identity)
            return &ticket;
    }
    return nullptr;
}

callback_ticket *find_pending_ticket(event *pending) {
    for (auto &ticket : s_tickets) {
        if (ticket.in_use && ticket.pending == pending)
            return &ticket;
    }
    return nullptr;
}

callback_ticket *reserve_ticket() {
    if (s_ticket_identity_exhausted || s_next_ticket_identity == 0)
        return nullptr;
    callback_ticket *available = nullptr;
    for (auto &ticket : s_tickets) {
        if (!ticket.in_use) {
            available = &ticket;
            break;
        }
    }
    if (available == nullptr)
        return nullptr;

    available->in_use = true;
    available->identity = s_next_ticket_identity;
    available->generation = s_generation;
    available->token = 0;
    if (s_next_ticket_identity == UINTPTR_MAX) {
        s_ticket_identity_exhausted = true;
    } else {
        ++s_next_ticket_identity;
    }
    return available;
}

void release_ticket(callback_ticket *ticket) {
    if (ticket != nullptr) {
        ticket->in_use = false;
        ticket->identity = 0;
        ticket->token = 0;
        ticket->pending = nullptr;
    }
}

std::uint32_t allocate_token_locked() {
    if (s_token_exhausted)
        return 0;
    if (s_next_token == 0)
        s_next_token = 1;
    const std::uint32_t token = s_next_token;
    if (s_next_token == UINT32_MAX) {
        s_token_exhausted = true;
    } else {
        s_next_token = s_next_token == 0 ? 1 : s_next_token + 1;
    }
    return token == 0 ? 0 : token;
}

completion_record *find_completion_locked(std::uint32_t token) {
    if (token == 0)
        return nullptr;
    for (auto &record : s_completions) {
        if (record.token == token)
            return &record;
    }
    return nullptr;
}

completion_record *reserve_completion_locked() {
    for (UBaseType_t i = 0; i < k_completion_capacity; ++i) {
        const UBaseType_t index = (s_completion_cursor + i) % k_completion_capacity;
        /* Criterio exato: slot livre e SOMENTE `token == 0` (liberado por
         * release ou nunca usado).  Resultado final nao consumido continua
         * reservado, mesmo `delivered`/`cancelled`. */
        if (s_completions[index].token == 0) {
            s_completion_cursor = (index + 1) % k_completion_capacity;
            s_completions[index].token = 0;
            s_completions[index].result = delivery_result::pending;
            return &s_completions[index];
        }
    }
    /* Capacidade esgotada: NUNCA evicta token pendente nem resultado nao
     * consumido.  O chamador falha fechado antes de alocar. */
    return nullptr;
}

void finalize_completion_locked(completion_record *record, delivery_result result) {
    if (record == nullptr || record->result != delivery_result::pending)
        return;
    record->result = result;
}

void finalize_completion(std::uint32_t token, delivery_result result) {
    completion_record *record = find_completion_locked(token);
    finalize_completion_locked(record, result);
}

bool remote_admitted_locked() {
    if (s_remote_admission == nullptr)
        return true;
    return s_remote_admission(s_remote_admission_context);
}

void discard_from_queue(event *rejected) {
    event *pending[k_queue_capacity]{};
    UBaseType_t pending_count = 0;
    while (pending_count < k_queue_capacity && xQueueReceive(s_queue, &pending[pending_count], 0) == pdTRUE) {
        ++pending_count;
    }
    for (UBaseType_t i = 0; i < pending_count; ++i) {
        if (pending[i] == rejected)
            continue;
        (void)xQueueSend(s_queue, &pending[i], 0);
    }
}

void process_async(void *user_data) {
    const std::uintptr_t identity = reinterpret_cast<std::uintptr_t>(user_data);
    event *pending = nullptr;
    if (identity == 0 || s_mutex == nullptr)
        return;
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE)
        return;
    callback_ticket *ticket = find_ticket(identity);
    if (ticket == nullptr) {
        xSemaphoreGive(s_mutex);
        return;
    }
    const bool ticket_current = ticket->in_use && !s_generation_exhausted && ticket->generation == s_generation;
    pending = ticket->pending;
    const bool queued = pending != nullptr && s_queue != nullptr;
    if (queued)
        discard_from_queue(pending);
    const bool current = ticket_current && queued && pending->generation == ticket->generation;
    callback handler = current ? s_handler : nullptr;
    void *context = current ? s_context : nullptr;
    const event_origin origin = pending != nullptr ? pending->origin : event_origin::remote;
    const std::uint32_t token = pending != nullptr ? pending->token : 0;
    const bool report = pending != nullptr && pending->report;
    /* Recheck de admissao sob o mutex IMEDIATAMENTE antes de invocar: um arm
     * concorrente nao pode autorizar um handler remoto novo. */
    const bool admitted = current && (origin == event_origin::physical || remote_admitted_locked());
    /* Handler em voo: conta a partir daqui (ticket ja liberado) e so zera
     * depois do retorno, para o stop nao liberar recursos em uso. */
    const bool invokes_handler = admitted && handler != nullptr;
    if (invokes_handler)
        s_inflight.fetch_add(1, std::memory_order_acq_rel);
    release_ticket(ticket);
    xSemaphoreGive(s_mutex);
    if (pending == nullptr)
        return;
    if (!current) {
        /* Stale/descartado sem handler: o ticket do token fecha como cancelado. */
        if (token != 0 && s_mutex != nullptr && xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
            finalize_completion(token, delivery_result::cancelled);
            xSemaphoreGive(s_mutex);
        }
        if (report && s_done != nullptr)
            (void)xSemaphoreGive(s_done);
        free(pending);
        return;
    }
    if (!admitted) {
        if (s_mutex != nullptr && xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
            finalize_completion(token, delivery_result::denied_fenced);
            xSemaphoreGive(s_mutex);
        }
        if (report && s_done != nullptr)
            (void)xSemaphoreGive(s_done);
        free(pending);
        return;
    }
    if (invokes_handler) {
        handler(pending->text, pending->length, pending->modifier, pending->special_key, origin, context);
    }
    if (s_mutex != nullptr && xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE) {
        if (current)
            finalize_completion(token, delivery_result::delivered);
        if (invokes_handler)
            s_inflight.fetch_sub(1, std::memory_order_acq_rel);
        xSemaphoreGive(s_mutex);
    } else if (invokes_handler) {
        s_inflight.fetch_sub(1, std::memory_order_acq_rel);
    }
    /* Confirmacao de consumo: vale tambem para evento stale descartado, para o
     * esperador legado nao bloquear o budget inteiro. */
    if (report && s_done != nullptr)
        (void)xSemaphoreGive(s_done);
    free(pending);
}

submit_result submit_event(event_origin origin, const char *text, std::size_t length, std::uint8_t modifier,
                           std::uint32_t special_key, bool report, std::uint32_t *out_token, bool tokenized) {
    if (out_token != nullptr)
        *out_token = 0;
    if ((text == nullptr || length == 0) && special_key == 0)
        return submit_result::rejected_invalid;
    /* K: o stop fechou a admissao antes de qualquer espera — nada enfileira e
     * nenhum ticket/async e consumido. */
    if (s_admission_closed.load(std::memory_order_acquire))
        return submit_result::unavailable;
    if (report && s_done == nullptr)
        return submit_result::unavailable;

    if (s_mutex == nullptr || xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
        return submit_result::unavailable;
    /* Recheck da admissao fechada pelo stop sob o MESMO mutex: um stop que
     * fechou entre a checagem atomica e o lock nao deixa este submit passar. */
    if (s_admission_closed.load(std::memory_order_acquire)) {
        xSemaphoreGive(s_mutex);
        return submit_result::unavailable;
    }
    /* Admissao remota sob o MESMO mutex, antes de alocar/enfileirar/ticket. */
    if (origin == event_origin::remote && !remote_admitted_locked()) {
        xSemaphoreGive(s_mutex);
        return submit_result::rejected_fenced;
    }
    if (s_queue == nullptr || s_generation_exhausted) {
        xSemaphoreGive(s_mutex);
        return submit_result::unavailable;
    }
    /* Slot so para submissao com token (D1); legado/physical nao reserva. */
    completion_record *record = nullptr;
    if (tokenized) {
        record = reserve_completion_locked();
        if (record == nullptr) {
            xSemaphoreGive(s_mutex);
            return submit_result::unavailable;
        }
    }
    const std::uint32_t token = tokenized ? allocate_token_locked() : 0;
    if (tokenized && token == 0) {
        if (record != nullptr) {
            record->token = 0;
            record->result = delivery_result::invalid;
        }
        xSemaphoreGive(s_mutex);
        return submit_result::unavailable;
    }
    event *pending = static_cast<event *>(std::malloc(sizeof(event) + length + 1));
    if (pending == nullptr) {
        if (record != nullptr) {
            record->token = 0;
            record->result = delivery_result::invalid;
        }
        xSemaphoreGive(s_mutex);
        return submit_result::unavailable;
    }
    pending->length = text != nullptr ? length : 0;
    pending->modifier = modifier;
    pending->special_key = special_key;
    pending->origin = origin;
    pending->token = token;
    pending->report = report;
    if (pending->length != 0)
        std::memcpy(pending->text, text, pending->length);
    pending->text[pending->length] = '\0';

    pending->generation = s_generation;
    callback_ticket *ticket = reserve_ticket();
    if (ticket == nullptr || xQueueSend(s_queue, &pending, 0) != pdTRUE) {
        release_ticket(ticket);
        if (record != nullptr) {
            record->token = 0;
            record->result = delivery_result::invalid;
        }
        xSemaphoreGive(s_mutex);
        free(pending);
        return submit_result::unavailable;
    }
    ticket->pending = pending;
    ticket->token = token;
    if (record != nullptr) {
        record->token = token;
        record->result = delivery_result::pending;
    }
    static_assert(sizeof(std::uintptr_t) <= sizeof(void *), "ticket identity must fit callback userdata");
    // The callback treats this integer-derived pointer only as an opaque token;
    // process_async converts it back and never dereferences it.
    const void *user_data = reinterpret_cast<void *>(ticket->identity);
    const lv_result_t result = lv_async_call(process_async, const_cast<void *>(user_data));
    if (result != LV_RESULT_OK) {
        discard_from_queue(pending);
        release_ticket(ticket);
        if (record != nullptr) {
            record->token = 0;
            record->result = delivery_result::invalid;
        }
        xSemaphoreGive(s_mutex);
        free(pending);
        return submit_result::unavailable;
    }
    // lv_async_call queues the callback but does not wake the port task.
    // Wake it explicitly so the configured timer period remains unchanged.
    (void)lvgl_port_task_wake(LVGL_PORT_EVENT_USER, nullptr);
    xSemaphoreGive(s_mutex);
    if (out_token != nullptr)
        *out_token = token;
    return submit_result::queued;
}

} // namespace

#if !defined(ESP_PLATFORM)
struct test_snapshot {
    bool queue_empty;
    std::uintptr_t first_identity;
    bool first_in_use;
    bool identity_exhausted;
    bool queue_active;
    std::size_t active_tickets;
};

void seed_ticket_identity_for_test(std::uintptr_t identity) {
    if (s_queue != nullptr)
        return;
    for (const auto &ticket : s_tickets) {
        if (ticket.in_use)
            return;
    }
    s_next_ticket_identity = identity;
    s_ticket_identity_exhausted = false;
}

/* Host-only: expoe o mutex da fila para o teste K de deadline (segurar o lock
 * e provar que o stop continua bounded e fecha a admissao antes de esperar). */
SemaphoreHandle_t mutex_for_test() {
    return s_mutex;
}

void reset_for_test() {
    if (s_queue != nullptr)
        return;
    for (auto &ticket : s_tickets)
        ticket = callback_ticket{};
    for (auto &record : s_completions) {
        record.token = 0;
        record.result = delivery_result::invalid;
    }
    s_completion_cursor = 0;
    s_next_token = 1;
    s_token_exhausted = false;
    s_next_ticket_identity = 1;
    s_ticket_identity_exhausted = false;
    s_remote_admission = nullptr;
    s_remote_admission_context = nullptr;
    s_admission_closed.store(false, std::memory_order_release);
    s_inflight.store(0, std::memory_order_release);
    s_stop_pending.store(false, std::memory_order_release);
    s_session_active.store(false, std::memory_order_release);
}

void seed_token_for_test(std::uint32_t token, bool exhausted) {
    if (s_queue != nullptr)
        return;
    s_next_token = token;
    s_token_exhausted = exhausted;
}

test_snapshot snapshot_for_test() {
    test_snapshot snapshot{};
    snapshot.queue_active = s_queue != nullptr;
    event *pending = nullptr;
    snapshot.queue_empty = s_queue == nullptr || xQueueReceive(s_queue, &pending, 0) != pdTRUE;
    if (!snapshot.queue_empty)
        (void)xQueueSend(s_queue, &pending, 0);
    snapshot.identity_exhausted = s_ticket_identity_exhausted;
    snapshot.first_identity = s_tickets[0].identity;
    snapshot.first_in_use = s_tickets[0].in_use;
    for (const auto &ticket : s_tickets) {
        if (ticket.in_use)
            ++snapshot.active_tickets;
    }
    return snapshot;
}
#endif

bool dispatcher::start(callback handler, void *context) {
    if (stop(k_legacy_stop_timeout_ms) == stop_result::timeout)
        return false; /* stop pendente: start proibido ate o retry ACK */
    if (handler == nullptr)
        return false;
    if (s_mutex == nullptr)
        s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == nullptr || xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE)
        return false;
    if (s_done == nullptr)
        s_done = xSemaphoreCreateBinary();
    if (s_done == nullptr) {
        xSemaphoreGive(s_mutex);
        return false;
    }
    s_queue = xQueueCreate(k_queue_capacity, sizeof(event *));
    if (s_queue == nullptr) {
        xSemaphoreGive(s_mutex);
        return false;
    }
    if (s_generation == UINT64_MAX) {
        vQueueDelete(s_queue);
        s_queue = nullptr;
        s_generation_exhausted = true;
        xSemaphoreGive(s_mutex);
        return false;
    }
    ++s_generation;
    s_generation_exhausted = false;
    s_handler = handler;
    s_context = context;
    handler_ = handler;
    context_ = context;
    /* Nova sessao encerra tickets pendentes de sessoes anteriores: eles nao
     * podem mais ser entregues e ficam consultaveis como `cancelled`. */
    for (auto &record : s_completions) {
        if (record.result == delivery_result::pending)
            record.result = delivery_result::cancelled;
    }
    s_stop_pending.store(false, std::memory_order_release);
    s_session_active.store(true, std::memory_order_release);
    /* Nova sessao reabre a admissao do dispatcher. */
    s_admission_closed.store(false, std::memory_order_release);
    xSemaphoreGive(s_mutex);
    return true;
}

bool dispatcher::invalidate_pending() {
    if (s_mutex == nullptr || xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE)
        return false;
    if (s_generation_exhausted || s_generation == UINT64_MAX) {
        s_generation_exhausted = true;
        xSemaphoreGive(s_mutex);
        return false;
    }
    ++s_generation;
    xSemaphoreGive(s_mutex);
    return true;
}

void dispatcher::stop() {
    (void)stop(k_legacy_stop_timeout_ms);
}

stop_result dispatcher::stop(std::uint32_t timeout_ms) {
    if (s_mutex == nullptr)
        return stop_result::invalid;
    /* Fora de sessao e sem stop pendente: typed invalid SEM fechar a admissao
     * (um dispatcher nunca iniciado nao pode ficar aberto/fechado por engano). */
    if (!s_session_active.load(std::memory_order_acquire) && !s_stop_pending.load(std::memory_order_acquire))
        return stop_result::invalid;
    /* K: fecha a admissao ANTES de qualquer espera de mutex/tempo.  Submits
     * passam a `unavailable` e o recheck sob o mutex cobre a corrida. */
    s_admission_closed.store(true, std::memory_order_release);

    /* UM deadline monotonic (ticks) compartilhado pela aquisicao timed do mutex
     * e pelo poll de in-flight.  Saldo zero falha fechado sem tentar o lock. */
    const TickType_t started = xTaskGetTickCount();
    const TickType_t budget = pdMS_TO_TICKS(timeout_ms);
    for (;;) {
        const TickType_t elapsed = xTaskGetTickCount() - started;
        if (elapsed >= budget) {
            s_stop_pending.store(true, std::memory_order_release);
            return stop_result::timeout; /* retem fila/tickets/eventos/mutex */
        }
        const TickType_t remaining = budget - elapsed;
        if (xSemaphoreTake(s_mutex, remaining) != pdTRUE) {
            /* Lock indisponivel dentro do deadline: retem tudo e exige retry. */
            s_stop_pending.store(true, std::memory_order_release);
            return stop_result::timeout;
        }
        bool quiesced = false;
        if (s_inflight.load(std::memory_order_acquire) == 0) {
            if (s_queue != nullptr) {
                event *pending = nullptr;
                while (xQueueReceive(s_queue, &pending, 0) == pdTRUE) {
                    /* Ticket NAO e liberado aqui: callbacks stale ainda podem
                     * rodar e precisam encontrar o ticket (o slot volta a circular
                     * quando o callback roda).  O token fecha como cancelado. */
                    callback_ticket *ticket = find_pending_ticket(pending);
                    if (ticket != nullptr)
                        ticket->pending = nullptr;
                    finalize_completion(pending->token, delivery_result::cancelled);
                    free(pending);
                }
                vQueueDelete(s_queue);
                s_queue = nullptr;
            }
            s_handler = nullptr;
            s_context = nullptr;
            if (s_generation != UINT64_MAX)
                ++s_generation;
            else
                s_generation_exhausted = true;
            s_stop_pending.store(false, std::memory_order_release);
            s_session_active.store(false, std::memory_order_release);
            quiesced = true;
        }
        xSemaphoreGive(s_mutex);
        if (quiesced) {
            // Keep the mutex alive: delayed LVGL callbacks retain stable tickets
            // across stop/reopen and must validate them first.
            handler_ = nullptr;
            context_ = nullptr;
            return stop_result::ack;
        }
        if (xTaskGetTickCount() - started >= budget) {
            s_stop_pending.store(true, std::memory_order_release);
            return stop_result::timeout;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

/* A origem e atribuida aqui, nunca pelo chamador: a entrada publica e remota e
 * a fisica so existe no header privado. */
bool dispatcher::submit(const char *text, std::size_t length, std::uint8_t modifier, std::uint32_t special_key,
                        bool report) {
    return submit_event(event_origin::remote, text, length, modifier, special_key, report, nullptr, false) ==
           submit_result::queued;
}

bool dispatcher::submit_reporting(const char *text, std::size_t length, std::uint8_t modifier,
                                  std::uint32_t special_key, bool report) {
    return submit_event(event_origin::remote, text, length, modifier, special_key, report, nullptr, false) ==
           submit_result::queued;
}

submit_result dispatcher::submit_reporting(const char *text, std::size_t length, std::uint8_t modifier,
                                           std::uint32_t special_key, bool report, submission *out) {
    std::uint32_t token = 0;
    const submit_result result =
        submit_event(event_origin::remote, text, length, modifier, special_key, report, &token, true);
    if (out != nullptr) {
        out->token = result == submit_result::queued ? token : 0;
    }
    return result;
}

bool submit_physical(const char *text, std::size_t length, std::uint8_t modifier, std::uint32_t special_key) {
    return submit_event(event_origin::physical, text, length, modifier, special_key, false, nullptr, false) ==
           submit_result::queued;
}

void dispatcher::set_remote_admission(remote_admission hook, void *context) {
    if (s_mutex == nullptr) {
        s_remote_admission = hook;
        s_remote_admission_context = context;
        return;
    }
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
        return;
    s_remote_admission = hook;
    s_remote_admission_context = context;
    xSemaphoreGive(s_mutex);
}

drain_result dispatcher::drain_remote_pending() {
    drain_result result{};
    if (s_mutex == nullptr || xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
        return result;
    event *kept[k_queue_capacity]{};
    UBaseType_t kept_count = 0;
    event *pending = nullptr;
    while (s_queue != nullptr && xQueueReceive(s_queue, &pending, 0) == pdTRUE) {
        if (pending->origin == event_origin::physical && kept_count < k_queue_capacity) {
            kept[kept_count++] = pending;
            continue;
        }
        callback_ticket *ticket = find_pending_ticket(pending);
        finalize_completion(pending->token, delivery_result::cancelled);
        release_ticket(ticket);
        const bool reported = pending->report;
        free(pending);
        ++result.discarded_remote;
        /* Ticket de entrega completo: o esperador nao fica preso no budget. */
        if (reported && s_done != nullptr)
            (void)xSemaphoreGive(s_done);
    }
    for (UBaseType_t i = 0; i < kept_count; ++i)
        (void)xQueueSend(s_queue, &kept[i], 0);
    result.kept_physical = kept_count;
    xSemaphoreGive(s_mutex);
    return result;
}

pending_info dispatcher::pending() {
    pending_info info{};
    if (s_mutex == nullptr || xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
        return info;
    event *items[k_queue_capacity]{};
    UBaseType_t count = 0;
    event *pending = nullptr;
    while (count < k_queue_capacity && s_queue != nullptr && xQueueReceive(s_queue, &pending, 0) == pdTRUE) {
        items[count++] = pending;
    }
    for (UBaseType_t i = 0; i < count; ++i) {
        ++info.total;
        if (items[i]->origin == event_origin::physical)
            ++info.physical;
        else
            ++info.remote;
        (void)xQueueSend(s_queue, &items[i], 0);
    }
    xSemaphoreGive(s_mutex);
    return info;
}

delivery_result dispatcher::delivery_of(std::uint32_t token) {
    if (token == 0)
        return delivery_result::invalid;
    if (s_mutex == nullptr)
        return delivery_result::busy;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
        return delivery_result::busy;
    completion_record *record = find_completion_locked(token);
    const delivery_result result = record != nullptr ? record->result : delivery_result::invalid;
    xSemaphoreGive(s_mutex);
    return result;
}

bool dispatcher::release(std::uint32_t token) {
    if (token == 0 || s_mutex == nullptr)
        return false;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
        return false;
    completion_record *record = find_completion_locked(token);
    bool released = false;
    if (record != nullptr && record->result != delivery_result::pending) {
        /* Apenas resultado final ja consumido; pendente nunca e evictado. */
        record->token = 0;
        record->result = delivery_result::invalid;
        released = true;
    }
    xSemaphoreGive(s_mutex);
    return released;
}

delivery_result dispatcher::wait_delivered(std::uint32_t token, std::uint32_t timeout_ms) {
    if (token == 0 || s_mutex == nullptr)
        return delivery_result::invalid;
    const TickType_t start = xTaskGetTickCount();
    const TickType_t budget = pdMS_TO_TICKS(timeout_ms);
    for (;;) {
        const delivery_result current = delivery_of(token);
        if (current != delivery_result::pending && current != delivery_result::busy)
            return current;
        const TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= budget)
            return delivery_result::timeout;
        /* Fatia de 1 tick: bounded, sem resend, sem lock LVGL. */
        vTaskDelay(1);
    }
}

bool dispatcher::wait_delivered(std::uint32_t timeout_ms) {
    if (s_done == nullptr)
        return false;
    return xSemaphoreTake(s_done, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

} // namespace cyberdeck_keyboard_dispatch
