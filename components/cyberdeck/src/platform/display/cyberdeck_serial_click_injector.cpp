#include "platform/display/cyberdeck_serial_click_injector.h"

#ifdef ESP_PLATFORM

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>

#include "apps/portal/cyberdeck_portal_click_gate.h"
#include "bsp/esp-bsp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

namespace cyberdeck_display_click {

cyberdeck_portal::click_gate::gate::resume_proof s_resume_proof;
std::mutex s_resume_mutex;
std::atomic<bool> s_resume_ready{false};
std::uint64_t s_resume_generation = UINT64_MAX; /* sentinela: nao vinculado */
std::uint64_t s_pending_generation = UINT64_MAX;
constexpr std::uint64_t k_unbound_generation = UINT64_MAX;

void discard_resume_proof() {
    std::lock_guard<std::mutex> lock(s_resume_mutex);
    s_resume_ready = false;
    s_resume_generation = k_unbound_generation;
    s_resume_proof = cyberdeck_portal::click_gate::gate::resume_proof{};
}

bool store_resume_proof_locked() {
    /* Chamado com s_resume_mutex em maos. */
    s_resume_ready = false;
    s_resume_proof = cyberdeck_portal::click_gate::gate::resume_proof{};
    return false;
}

namespace {

lv_obj_t *find_click_at(lv_obj_t *root, std::int32_t x, std::int32_t y) {
    if (root == nullptr || lv_obj_is_hidden(root)) {
        return nullptr;
    }
    const auto count = static_cast<std::int32_t>(lv_obj_get_child_count(root));
    for (std::int32_t i = count - 1; i >= 0; --i) {
        lv_obj_t *hit = find_click_at(lv_obj_get_child(root, i), x, y);
        if (hit != nullptr) {
            return hit;
        }
    }
    lv_point_t pt = {x, y};
    if (lv_obj_hit_test(root, &pt)) {
        return root;
    }
    return nullptr;
}

struct click_job {
    lv_obj_t *target{nullptr};
    std::uint32_t ticket{0};
    bool entered{false};
    bool completed{false};
};

cyberdeck_portal::click_gate::gate &click_gate() {
    static cyberdeck_portal::click_gate::gate instance;
    return instance;
}

void on_click_target_delete(lv_event_t *event) {
    auto *job = static_cast<click_job *>(lv_event_get_user_data(event));
    if (job == nullptr)
        return;
    /* Nao toca no alvo: invalida o ticket e zera o ponteiro; o callback
     * assincrono limpa sem enviar evento no alvo morto. */
    click_gate().invalidate(job->ticket);
    job->target = nullptr;
    /* Quarentena SO se o callback ainda esta na fila (nao entrou).  Delete
     * durante o proprio clique (entered) nao e falha de teardown. */
    if (!job->completed) {
        if (!job->entered) {
            /* Alvo deletado antes do callback consumir: se o LVGL descartar o
             * agendamento, quarentena fail-closed impede arm futuro com sucesso.
             * Delete DURANTE o send (entered) nao quarenda. */
            click_gate().quarantine();
        }
    }
}

/* Registro app-lifetime bounded (mesmo cap do gate): teardown/reinit invalida
 * jobs pendentes sem double-free e sem tocar em ponteiro LVGL morto.
 *
 * INVARIANTE ABSOLUTA (drain): nenhum job entra na fila do LVGL sem estar
 * registrado e contado em `pending_jobs`.  Slot indisponivel NAO e estado
 * impossivel — e capacidade normal (o ticket do gate volta antes do unregister,
 * e zumbis invalidados por delete ficam registrados ate o async consumir) —,
 * entao o chamador recusa o agendamento em vez de quarentenar. */
constexpr std::size_t k_click_jobs = cyberdeck_portal::click_gate::gate::k_max_tickets;
click_job *s_click_jobs[k_click_jobs]{};

bool register_click_job(click_job *job) {
    /* DRAIN: +1 ANTES do enfileiramento (lv_async_call vem depois).  `false` =
     * nenhum slot livre: nada reservado, nada contado. */
    for (auto *&slot : s_click_jobs) {
        if (slot == nullptr) {
            slot = job;
            click_gate().job_reserved();
            return true;
        }
    }
    return false;
}

void unregister_click_job(click_job *job) {
    for (auto *&slot : s_click_jobs) {
        if (slot == job) {
            slot = nullptr;
            click_gate().job_freed(); /* -1 exato no free final */
        }
    }
}

/* Limpeza IDEMPOTENTE: remove o callback de delete só com alvo vivo, cancela o
 * ticket e libera o job UMA vez (registro garante nao double-free). */
void cleanup_click_job(click_job *job) {
    if (job == nullptr)
        return;
    if (job->target != nullptr) {
        lv_obj_remove_event_cb_with_user_data(job->target, on_click_target_delete, job);
        job->target = nullptr;
    }
    click_gate().cancel(job->ticket);
    unregister_click_job(job);
    std::free(job);
}

void send_clicked_async(void *user) {
    auto *job = static_cast<click_job *>(user);
    if (job == nullptr)
        return;
    if (!click_gate().enter(job->ticket) || job->target == nullptr) {
        /* Fenced/stale: remove o callback de delete SO com o alvo vivo; depois
         * cancela o ticket e libera o job uma unica vez. */
        if (job->target != nullptr) {
            lv_obj_remove_event_cb_with_user_data(job->target, on_click_target_delete, job);
            job->target = nullptr;
        }
        click_gate().cancel(job->ticket);
        unregister_click_job(job);
        std::free(job);
        return;
    }
    lv_obj_t *target = job->target;
    /* Marca ANTES do send: se o handler deletar o alvo, o DELETE callback nao
     * deve tratar isso como job apenas enfileirado (sem quarentena falsa). */
    job->entered = true;
    /* Sem o lock do gate durante o envio; in-flight cobre o callback. */
    lv_obj_send_event(target, LV_EVENT_CLICKED, nullptr);
    click_gate().exit();
    /* Todo clique concluido devolve o ticket (cap 4); cleanup repete de forma
     * idempotente. */
    click_gate().cancel(job->ticket);
    /* O handler pode ter deletado o alvo: o DELETE callback zerou job->target e
     * invalidou o ticket.  Nunca dereferenciar `target` depois do send. */
    job->completed = true;
    cleanup_click_job(job);
}

/* Resultado INTERNO do agendamento (nao e o enum do protocolo serial): permite
 * distinguir backpressure do gate/registro de falha interna sem inventar um
 * erro publico novo.  O bridge ja mapeia `result::backpressure` para
 * `internal` + "click scheduling busy". */
enum class schedule_outcome { none, fenced, backpressure, internal };

/* Agenda o clique sintetico; fenced/backpressure negam ANTES de agendar no
 * LVGL (resposta tipada na ponte). */
schedule_outcome schedule_click(lv_obj_t *target) {
    if (target == nullptr)
        return schedule_outcome::internal;
    const std::uint32_t ticket = click_gate().schedule();
    if (ticket == 0) {
        const auto error = click_gate().last_schedule_error();
        if (error == cyberdeck_portal::click_gate::gate::schedule_error::fenced)
            return schedule_outcome::fenced;
        if (error == cyberdeck_portal::click_gate::gate::schedule_error::backpressure)
            return schedule_outcome::backpressure;
        return schedule_outcome::internal;
    }
    auto *job = static_cast<click_job *>(std::malloc(sizeof(click_job)));
    if (job == nullptr) {
        click_gate().cancel(ticket);
        return schedule_outcome::internal;
    }
    /* malloc nao roda construtores: inicializa o click_job COMPLETO
     * (target/ticket/entered/completed) antes do registry/LVGL callback. */
    *job = click_job{};
    job->target = target;
    job->ticket = ticket;
    if (!register_click_job(job)) {
        /* FAIL-CLOSED: sem slot registrado/contado o job NAO pode ser
         * enfileirado (o drain deve provar triple-zero).  Nada de LVGL foi
         * tocado ainda (delete cb e lv_async_call vem depois): devolve o ticket
         * e libera o job UMA vez.  Capacidade esgotada e transitoria, logo NAO
         * quarenda o gate (quarentena bloquearia arm/resume do stop serial). */
        click_gate().cancel(ticket);
        std::free(job);
        return schedule_outcome::backpressure;
    }
    lv_obj_add_event_cb(target, on_click_target_delete, LV_EVENT_DELETE, job);
    if (lv_async_call(send_clicked_async, job) != LV_RESULT_OK) {
        cleanup_click_job(job);
        return schedule_outcome::internal;
    }
    return schedule_outcome::none;
}

lv_obj_t *find_clickable_by_text(lv_obj_t *root, const std::string &want) {
    if (root == nullptr || lv_obj_is_hidden(root)) {
        return nullptr;
    }
    const auto count = static_cast<std::int32_t>(lv_obj_get_child_count(root));
    for (std::int32_t i = count - 1; i >= 0; --i) {
        lv_obj_t *hit = find_clickable_by_text(lv_obj_get_child(root, i), want);
        if (hit != nullptr) {
            return hit;
        }
    }
    const char *text = nullptr;
    if (lv_obj_check_type(root, &lv_label_class)) {
        text = lv_label_get_text(root);
    } else if (lv_obj_check_type(root, &lv_textarea_class)) {
        text = lv_textarea_get_text(root);
    }
    if (text == nullptr || want != text) {
        return nullptr;
    }
    for (lv_obj_t *obj = root; obj != nullptr; obj = lv_obj_get_parent(obj)) {
        if (lv_obj_is_clickable(obj)) {
            return obj;
        }
    }
    return nullptr;
}

result schedule_target(lv_obj_t *target) {
    if (target == nullptr)
        return result::not_found;
    switch (schedule_click(target)) {
    case schedule_outcome::none:
        return result::scheduled;
    case schedule_outcome::fenced:
        return result::fenced;
    case schedule_outcome::backpressure:
        return result::backpressure;
    case schedule_outcome::internal:
    default:
        return result::internal;
    }
}

} // namespace

result click_at(std::int32_t x, std::int32_t y) {
    if (!bsp_display_lock(pdMS_TO_TICKS(1000)))
        return result::internal;
    lv_obj_t *target = find_click_at(lv_layer_top(), x, y);
    if (target == nullptr)
        target = find_click_at(lv_screen_active(), x, y);
    const result value = schedule_target(target);
    bsp_display_unlock();
    return value;
}

result tap_target(const char *text) {
    if (text == nullptr)
        return result::internal;
    if (!bsp_display_lock(pdMS_TO_TICKS(1000)))
        return result::internal;
    lv_obj_t *target = find_clickable_by_text(lv_layer_top(), std::string(text));
    if (target == nullptr)
        target = find_clickable_by_text(lv_screen_active(), std::string(text));
    const result value = schedule_target(target);
    bsp_display_unlock();
    return value;
}

/* Chamado pelo lifecycle da UI COM a posse do LVGL (display lock ja tomado);
 * nao adquire lock aqui para nao esperar sob posse. */
void teardown_click_jobs() {
    for (std::size_t i = 0; i < k_click_jobs; ++i) {
        click_job *job = s_click_jobs[i];
        if (job == nullptr)
            continue;
        if (lv_async_call_cancel(send_clicked_async, job) == LV_RESULT_OK) {
            /* DRAIN: NAO anula o slot antes; `cleanup_click_job` -> unregister
             * decrementa `pending_jobs` exatamente uma vez e zera o slot. */
            cleanup_click_job(job);
        } else {
            click_gate().quarantine();
        }
    }
}

/* Status tipado para o lifecycle da UI (D2b-2a): lock falho ou job retido cai
 * em `ambiguous` (fail-closed); so registry vazio e in_flight==0 e drained. */
teardown_result teardown_click_jobs_status() {
    teardown_click_jobs();
    for (std::size_t i = 0; i < k_click_jobs; ++i) {
        if (s_click_jobs[i] != nullptr)
            return teardown_result::ambiguous;
    }
    if (click_gate().in_flight() != 0)
        return teardown_result::ambiguous;
    return teardown_result::drained;
}

extern "C" int cyberdeck_serial_click_teardown_status(void) {
    return static_cast<int>(teardown_click_jobs_status());
}

extern "C" void cyberdeck_serial_click_teardown(void) {
    teardown_click_jobs();
}

namespace {

/* Poll bounded fora do display lock (o gate nao tem wait_ops no injector). */
bool wait_in_flight_drained(std::uint32_t remaining_ms) {
    const std::int64_t deadline = esp_timer_get_time() + static_cast<std::int64_t>(remaining_ms) * 1000;
    while (click_gate().in_flight() != 0) {
        if (esp_timer_get_time() >= deadline)
            return false;
        vTaskDelay(1);
    }
    return true;
}

/* DRAIN/DEADLINE: dominio int64 do relogio monotonico (nunca negativo em
 * producao).  Base invalida, relogio regressivo ou um deadline que estouraria o
 * dominio falham fechado: o drain retorna `timeout` retendo jobs/UI em vez de
 * esperar.  O budget em ms cabe com folga (`UINT32_MAX * 1000` us). */
constexpr std::int64_t k_drain_timer_max_us = std::numeric_limits<std::int64_t>::max();

bool drain_deadline_usable(std::int64_t start_us, std::int64_t budget_us) {
    return start_us > 0 && budget_us > 0 && start_us <= k_drain_timer_max_us - budget_us;
}

bool drain_deadline_expired(std::int64_t start_us, std::int64_t budget_us, std::int64_t now_us) {
    return now_us < start_us || now_us - start_us >= budget_us;
}

} // namespace

void pause_admission() {
    click_gate().pause();
}

void close_admission_nowait() {
    /* A0: 0-wait sob o display lock — publica so o fence atomico do gate. */
    click_gate().fence_nowait();
}

void close_admission() {
    /* gate.arm publica o fence; com callback em andamento ele retorna timeout,
     * mas a admissao ja esta fechada e nunca reabre. */
    (void)click_gate().arm(0);
}

void set_lifecycle_generation(std::uint64_t generation) {
    std::lock_guard<std::mutex> lock(s_resume_mutex);
    s_pending_generation = generation;
}

bool pause_for_serial_stop(std::uint32_t remaining_ms) {
    return pause_for_serial_stop(remaining_ms, k_unbound_generation);
}

bool pause_for_serial_stop(std::uint32_t remaining_ms, std::uint64_t lifecycle_generation) {
    click_gate().pause();
    const std::int64_t started_us = esp_timer_get_time();
    if (!wait_in_flight_drained(remaining_ms))
        return false;
    const std::int64_t elapsed_us = esp_timer_get_time() - started_us;
    const std::uint64_t used_ms = elapsed_us > 0 ? static_cast<std::uint64_t>(elapsed_us) / 1000ULL : 0;
    const std::uint32_t left_ms = remaining_ms > used_ms ? static_cast<std::uint32_t>(remaining_ms - used_ms) : 1;
    if (!bsp_display_lock(pdMS_TO_TICKS(left_ms)))
        return false;
    /* Invalida proof anterior SOB o display lock (mesma posse do resume):
     * novo stop nunca deixa proof antigo reutilizavel. */
    {
        std::lock_guard<std::mutex> lock(s_resume_mutex);
        s_resume_ready = false;
        s_resume_proof = cyberdeck_portal::click_gate::gate::resume_proof{};
    }
    for (std::size_t i = 0; i < k_click_jobs; ++i) {
        click_job *job = s_click_jobs[i];
        if (job == nullptr)
            continue;
        if (lv_async_call_cancel(send_clicked_async, job) == LV_RESULT_OK) {
            /* DRAIN: NAO anula o slot antes; `cleanup_click_job` -> unregister
             * decrementa `pending_jobs` exatamente uma vez e zera o slot. */
            cleanup_click_job(job);
        }
        /* Semantica NORMAL: nao quarenda; o job ambiguo fica retido e o drain
         * abaixo falha (admite nova tentativa), nunca libera callback rodando. */
    }
    bool clean = click_gate().in_flight() == 0;
    for (std::size_t i = 0; i < k_click_jobs; ++i) {
        if (s_click_jobs[i] != nullptr)
            clean = false;
    }
    bool proved = false;
    if (clean) {
        cyberdeck_portal::click_gate::gate::resume_proof minted{};
        if (click_gate().prove_clean(&minted)) {
            /* ready+proof protegidos juntos; display lock -> resume mutex. */
            std::lock_guard<std::mutex> lock(s_resume_mutex);
            s_resume_proof = minted;
            s_resume_generation = lifecycle_generation;
            s_resume_ready = true;
            proved = true;
        }
    }
    if (!proved)
        discard_resume_proof();
    bsp_display_unlock();
    return proved;
}

bool quiesce_for_shutdown(std::uint32_t remaining_ms) {
    discard_resume_proof();
    close_admission();
    const std::int64_t started_us = esp_timer_get_time();
    if (!wait_in_flight_drained(remaining_ms)) {
        click_gate().quarantine();
        return false;
    }
    const std::int64_t elapsed_us = esp_timer_get_time() - started_us;
    const std::uint64_t used_ms = elapsed_us > 0 ? static_cast<std::uint64_t>(elapsed_us) / 1000ULL : 0;
    const std::uint32_t left_ms = remaining_ms > used_ms ? static_cast<std::uint32_t>(remaining_ms - used_ms) : 1;
    if (!bsp_display_lock(pdMS_TO_TICKS(left_ms)))
        return false;
    for (std::size_t i = 0; i < k_click_jobs; ++i) {
        click_job *job = s_click_jobs[i];
        if (job == nullptr)
            continue;
        if (lv_async_call_cancel(send_clicked_async, job) == LV_RESULT_OK) {
            /* DRAIN: NAO anula o slot antes; `cleanup_click_job` -> unregister
             * decrementa `pending_jobs` exatamente uma vez e zera o slot. */
            cleanup_click_job(job);
        } else {
            click_gate().quarantine();
        }
    }
    bsp_display_unlock();
    for (std::size_t i = 0; i < k_click_jobs; ++i) {
        if (s_click_jobs[i] != nullptr)
            return false;
    }
    return click_gate().in_flight() == 0;
}

bool resume_after_serial_start() {
    cyberdeck_portal::click_gate::gate::resume_proof proof{};
    bool had_proof = false;
    {
        /* Consome ready+proof juntos ANTES de qualquer falha (lock/registry/
         * stale), sem corrida com stop/shutdown. */
        std::lock_guard<std::mutex> lock(s_resume_mutex);
        had_proof = s_resume_ready;
        s_resume_ready = false;
        proof = s_resume_proof;
        s_resume_generation = k_unbound_generation;
        s_resume_proof = cyberdeck_portal::click_gate::gate::resume_proof{};
    }
    if (!bsp_display_lock(pdMS_TO_TICKS(1000)))
        return false;
    bool clean = click_gate().in_flight() == 0;
    for (std::size_t i = 0; i < k_click_jobs; ++i) {
        if (s_click_jobs[i] != nullptr)
            clean = false;
    }
    const bool resumed =
        had_proof && clean && click_gate().resume(proof) == cyberdeck_portal::click_gate::gate::resume_result::resumed;
    bsp_display_unlock();
    return resumed;
}

bool resume_after_serial_start(std::uint64_t lifecycle_generation) {
    {
        std::lock_guard<std::mutex> lock(s_resume_mutex);
        if (s_resume_generation != lifecycle_generation)
            return false;
    }
    return resume_after_serial_start();
}

drain_result drain_pending(std::uint32_t budget_ms) {
    /* Nao cancela/invalida/libera/teardown: so publica o fence 0-wait e espera
     * bounded (fora do display lock) ate NAO haver job/ticket/in-flight. */
    click_gate().fence_nowait();
    if (budget_ms == 0)
        return drain_result::timeout; /* saldo zero: fail-closed sem esperar */
    const std::int64_t budget_us = static_cast<std::int64_t>(budget_ms) * 1000;
    const std::int64_t start_us = esp_timer_get_time();
    const bool usable = drain_deadline_usable(start_us, budget_us);
    for (;;) {
        /* ANTES da leitura: base/relogio invalidos e saldo esgotado nunca viram
         * espera, mesmo que uma leitura (ou o holder de um lock) atrase. */
        if (!usable || drain_deadline_expired(start_us, budget_us, esp_timer_get_time()))
            return drain_result::timeout;
        /* Getters bounded (atomicos): nenhum deles toma o mutex do gate. */
        if (click_gate().pending_jobs() == 0 && click_gate().in_flight() == 0 && click_gate().active_tickets() == 0)
            return drain_result::ack;
        /* DEPOIS da leitura: o triplo zero so vale dentro do budget. */
        if (drain_deadline_expired(start_us, budget_us, esp_timer_get_time()))
            return drain_result::timeout;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

std::uint64_t pending_generation() {
    std::lock_guard<std::mutex> lock(s_resume_mutex);
    return s_resume_generation;
}

bool normal_stop_pending() {
    std::lock_guard<std::mutex> lock(s_resume_mutex);
    return s_resume_ready;
}

bool admission_paused() {
    return click_gate().paused();
}

bool quiesce_for_serial_stop(std::uint32_t remaining_ms) {
    return quiesce_for_shutdown(remaining_ms);
}

} // namespace cyberdeck_display_click

#endif
