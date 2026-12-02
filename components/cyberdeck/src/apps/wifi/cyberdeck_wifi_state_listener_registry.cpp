#include "apps/wifi/cyberdeck_wifi_state_listener_registry.h"

namespace cyberdeck_wifi_state_listeners {

namespace {
/* Fatia maxima de espera por entrante; o laco sempre desconta o tempo de
 * parede ja gasto do deadline unico. */
constexpr std::uint32_t k_quiesce_wait_slice_ms = 1;

/* Tempo de parede decorrido desde `start_us` (unsigned: se o relogio voltar,
 * o resultado satura para "muito tempo" e o quiesce falha fechado). */
std::uint64_t quiesce_elapsed_us(std::uint64_t now_us, std::uint64_t start_us) {
    return now_us - start_us;
}

/* Converte um saldo em us para ms arredondando PARA CIMA (nunca 0 se > 0). */
std::uint32_t quiesce_ceil_ms(std::uint64_t remaining_us) {
    const std::uint64_t ms = (remaining_us + 999u) / 1000u;
    if (ms == 0)
        return 0;
    return ms > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(ms);
}
} // namespace

registry::registry(const hooks &ops) noexcept : ops_(ops) {}

bool registry::reset() {
    return reset(1000);
}

bool registry::reset(std::uint32_t timeout_ms) {
    const bool has_lock = ops_.lock != nullptr && ops_.unlock != nullptr;
    if (has_lock && !ops_.lock(ops_.context, timeout_ms)) {
        /* Callback/lock em voo: retain listeners/marker e reporta timeout. */
        return false;
    }
    for (auto &entry : entries_)
        entry = {};
    dispatch_task_.store(nullptr, std::memory_order_release);
    if (has_lock)
        ops_.unlock(ops_.context);
    return true;
}

std::size_t registry::count() const {
    std::size_t total = 0;
    for (const auto &entry : entries_) {
        if (entry.cb != nullptr)
            ++total;
    }
    return total;
}

add_result registry::add(wifi_state_cb_t cb, void *ctx) {
    if (cb == nullptr)
        return add_result::invalid;
    if (ops_.lock == nullptr || ops_.unlock == nullptr)
        return add_result::invalid;
    if (!ops_.lock(ops_.context, UINT32_MAX))
        return add_result::invalid;
    /* Admissao fechada (geracao de stop): nao registra listener novo, senao o
     * proximo start herdaria um slot que nunca foi despachado. */
    if (closed_.load(std::memory_order_seq_cst)) {
        ops_.unlock(ops_.context);
        return add_result::invalid;
    }
    add_result result = add_result::full;
    for (auto &entry : entries_) {
        if (entry.cb == cb && entry.ctx == ctx) {
            result = add_result::duplicate;
            break;
        }
        if (entry.cb == nullptr) {
            entry.cb = cb;
            entry.ctx = ctx;
            result = add_result::added;
            break;
        }
    }
    ops_.unlock(ops_.context);
    return result;
}

remove_result registry::remove_bounded(wifi_state_cb_t cb, void *ctx, std::uint32_t timeout_ms) {
    if (cb == nullptr)
        return remove_result::invalid;
    if (ops_.lock == nullptr || ops_.unlock == nullptr)
        return remove_result::invalid;
    /* Guarda ANTES do lock: removar do proprio callback travaria no mutex nao
     * recursivo (o dispatch o mantem enquanto invoca). */
    if (ops_.current_task != nullptr) {
        const void *current = ops_.current_task(ops_.context);
        if (current != nullptr && dispatch_task_.load(std::memory_order_acquire) == current)
            return remove_result::reentrant;
    }
    if (!ops_.lock(ops_.context, timeout_ms))
        return remove_result::timeout;
    remove_result result = remove_result::absent;
    for (auto &entry : entries_) {
        if (entry.cb == cb && entry.ctx == ctx) {
            entry = {};
            result = remove_result::removed; /* ACK: sob o lock, sem callback em voo */
            break;
        }
    }
    ops_.unlock(ops_.context);
    return result;
}

bool registry::dispatching_on_current_task() {
    if (ops_.current_task == nullptr)
        return false;
    const void *current = ops_.current_task(ops_.context);
    return current != nullptr && dispatch_task_.load(std::memory_order_acquire) == current;
}

bool registry::dispatching() {
    return dispatching_on_current_task();
}

bool registry::admit_dispatch() {
    if (closed_.load(std::memory_order_seq_cst))
        return false;
    entrants_.fetch_add(1, std::memory_order_seq_cst);
    /* Double-check: se o quiesce fechou a admissao depois da primeira leitura,
     * este entrante desiste e devolve a vaga (nunca conta como em voo). */
    if (closed_.load(std::memory_order_seq_cst)) {
        entrants_.fetch_sub(1, std::memory_order_seq_cst);
        return false;
    }
    return true;
}

void registry::retire_dispatch() {
    entrants_.fetch_sub(1, std::memory_order_seq_cst);
}

bool registry::dispatch_quiesced() const {
    return closed_.load(std::memory_order_acquire);
}

quiesce_result registry::quiesce_dispatch(std::uint32_t timeout_ms) {
    /* Sem relogio monotonic nao ha prova de tempo de parede: invalid_state. */
    if (ops_.lock == nullptr || ops_.unlock == nullptr || ops_.now_us == nullptr)
        return quiesce_result::invalid_state;
    /* Quiesce e sempre bounded: UINT32_MAX nao tem deadline para esperar. */
    if (timeout_ms == UINT32_MAX)
        return quiesce_result::invalid_state;
    const std::uint64_t start_us = ops_.now_us(ops_.context);
    const std::uint64_t budget_us = static_cast<std::uint64_t>(timeout_ms) * 1000u;
    /* Fecha a admissao ANTES de observar o contador: qualquer entrante que
     * ganhar a corrida e detectado pelo double-check do admit_dispatch(). */
    closed_.store(true, std::memory_order_seq_cst);
    /* Deadline UNICO: cada fatia e limitada pelo saldo do MESMO orcamento. */
    for (;;) {
        if (entrants_.load(std::memory_order_seq_cst) == 0)
            break;
        const std::uint64_t elapsed_us = quiesce_elapsed_us(ops_.now_us(ops_.context), start_us);
        if (elapsed_us >= budget_us)
            return quiesce_result::timeout; /* saldo zero: nunca espera */
        const std::uint32_t remaining_ms = quiesce_ceil_ms(budget_us - elapsed_us);
        if (remaining_ms == 0)
            return quiesce_result::timeout;
        const std::uint32_t slice_ms = remaining_ms < k_quiesce_wait_slice_ms ? remaining_ms : k_quiesce_wait_slice_ms;
        if (ops_.lock(ops_.context, slice_ms))
            ops_.unlock(ops_.context);
    }
    const std::uint64_t elapsed_us = quiesce_elapsed_us(ops_.now_us(ops_.context), start_us);
    if (elapsed_us >= budget_us)
        return quiesce_result::timeout; /* nenhum ACK pos-deadline */
    const std::uint32_t remaining_ms = quiesce_ceil_ms(budget_us - elapsed_us);
    if (remaining_ms == 0)
        return quiesce_result::timeout; /* saldo zero: nunca espera */
    if (!ops_.lock(ops_.context, remaining_ms))
        return quiesce_result::timeout;
    ops_.unlock(ops_.context);
    /* ACK somente com entrantes zerados e dentro do deadline provado. */
    if (entrants_.load(std::memory_order_seq_cst) != 0)
        return quiesce_result::timeout;
    if (quiesce_elapsed_us(ops_.now_us(ops_.context), start_us) > budget_us)
        return quiesce_result::timeout;
    return quiesce_result::ack;
}

bool registry::resume_dispatch() {
    if (!closed_.load(std::memory_order_seq_cst))
        return false; /* admissao ja aberta: nada a retomar */
    if (entrants_.load(std::memory_order_seq_cst) != 0)
        return false; /* callback ainda em voo: nao reabre */
    closed_.store(false, std::memory_order_seq_cst);
    return true;
}

dispatch_result registry::dispatch(const wifi_status_t *status, bool enabled) {
    if (ops_.current_task == nullptr || ops_.lock == nullptr || ops_.unlock == nullptr)
        return dispatch_result::empty;
    const void *current = ops_.current_task(ops_.context);
    /* Guarda de entrada: dispatch recursivo na MESMA task retorna antes do lock
     * nao recursivo (o dispatch externo continua dono do marker/fila). */
    if (current != nullptr && dispatch_task_.load(std::memory_order_acquire) == current)
        return dispatch_result::reentrant;
    /* Geracao de stop fechada: nenhum callback roda (fail-closed). */
    if (!admit_dispatch())
        return dispatch_result::quiesced;
    struct retire_scope {
        registry *self;
        ~retire_scope() {
            self->retire_dispatch();
        }
    } retire{this};
    (void)retire;
    bool dispatched = false;
    for (auto &entry : entries_) {
        if (!ops_.lock(ops_.context, UINT32_MAX))
            continue;
        /* Leitura da entrada SOB o lock (remocao concorrente nao corre aqui). */
        const wifi_state_cb_t callback = entry.cb;
        void *const context = entry.ctx;
        if (callback != nullptr) {
            struct marker_scope {
                registry *self;
                void *previous;
                marker_scope(registry *owner, void *task)
                    : self(owner), previous(owner->dispatch_task_.exchange(task, std::memory_order_acq_rel)) {}
                ~marker_scope() {
                    self->dispatch_task_.store(previous, std::memory_order_release);
                }
            } scope(this, const_cast<void *>(current));
            (void)scope;
            callback(status, enabled, context);
            dispatched = true;
        }
        ops_.unlock(ops_.context);
    }
    return dispatched ? dispatch_result::dispatched : dispatch_result::empty;
}

} // namespace cyberdeck_wifi_state_listeners
