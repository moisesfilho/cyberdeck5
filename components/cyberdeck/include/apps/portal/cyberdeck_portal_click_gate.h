#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace cyberdeck_portal::click_gate {

/* Gate de clique SINTETICO (serial ui.tap/ui.click) — NEG-CLICK-D2-01..10.
 *
 * Separado do modal fisico: o toque genuino continua indo direto ao handler
 * LVGL.  Cada clique agenda um ticket com id monotono; o callback RE-CHECA o
 * fence e a validade do ticket sob o mutex, incrementa in-flight e so entao
 * chama `lv_obj_send_event` (fora do lock); depois decrementa e sinaliza.
 * `arm()` publica o fence e espera boundedmente in-flight==0 SEM lock LVGL;
 * timeout e sticky.  Ticket invalido/alvo deletado nunca toca o ponteiro
 * (LV_EVENT_DELETE invalida antes; `enter` nega stale). */
struct wait_ops {
    void *context = nullptr;
    /* Espera boundedmente um sinal; true = sinal recebido. */
    bool (*wait)(void *context, std::uint32_t timeout_ms) = nullptr;
    /* Chamado quando in_flight transita para 0 (acorda o arm). */
    void (*signal)(void *context) = nullptr;
};

class gate {
  public:
    static constexpr std::size_t k_max_tickets = 4;

    enum class schedule_error { none, fenced, paused, backpressure };
    enum class arm_result { drained, timeout };

    explicit gate(const wait_ops &ops = {}) noexcept;
    gate(const gate &) = delete;
    gate &operator=(const gate &) = delete;

    /* 0 = nao agendado (consulte last_schedule_error()).  Reserva o ticket. */
    std::uint32_t schedule();
    schedule_error last_schedule_error() const;
    /* Recheck + in-flight++ (true = pode chamar lv_obj_send_event). */
    bool enter(std::uint32_t ticket);
    void exit();
    /* Libera ticket reservado sem envio (falha de agendamento). */
    void cancel(std::uint32_t ticket);
    /* Invalida ticket (LV_EVENT_DELETE/alvo recriado); `enter` passa a negar. */
    void invalidate(std::uint32_t ticket);
    void invalidate_all();

    /* PAUSA REVERSIVEL do stop/start serial normal (D2b-1 de proveniencia):
     * nega `schedule`/`enter` (pending callbacks self-drop) sem publicar o fence
     * sticky.  `arm`/`quarantine` continuam dominando: pause NAO reabre nada. */
    void pause();
    bool paused() const;
    std::uint64_t pause_epoch() const;

    /* Prova de limpeza NAO FORJAVEL: so o proprio gate constroi um
     * `resume_proof` (ctor privado + friend), e apenas quando pausado,
     * `active_tickets()==0`, `in_flight()==0` (registry e externo ao gate; o
     * adapter prova o registry com o injector).  O proof carrega a geracao de
     * atividade e a epoca da pausa; schedule/enter ou nova pausa o tornam stale. */
    class resume_proof {
        friend class gate;
        explicit resume_proof(std::uint64_t generation, std::uint64_t epoch) noexcept
            : generation_(generation), epoch_(epoch), valid_(true) {}

      public:
        /* Default = INVALIDO (nao forjavel): so `prove_clean` emite um proof
         * valido, e ele expira se houver atividade depois. */
        resume_proof() = default;
        resume_proof(const resume_proof &) = default;

      private:
        std::uint64_t generation_{0};
        std::uint64_t epoch_{0};
        bool valid_{false};
    };
    enum class resume_result { resumed, not_paused, dirty, stale_proof, fenced, quarantined };
    bool prove_clean(resume_proof *out);
    resume_result resume(const resume_proof &proof);

    /* Teardown/reinit com callback possivelmente descartado: trava o gate para
     * que um arm futuro falhe fechado (nunca sucesso falso), sem tocar no LVGL. */
    void quarantine();
    bool quarantined() const;
    arm_result arm(std::uint32_t timeout_ms);
    /* A0: publica o fence STICKY sem tocar no std::mutex (0-wait, seguro sob o
     * display lock).  `schedule`/`enter`/`resume` rechecam o flag atomico antes
     * e dentro do lock; resume nunca rearma depois deste fence. */
    void fence_nowait();
    bool sticky_fenced() const;
    bool fenced() const;
    bool timed_out() const;
    /* BOUNDED (sem mutex): o drain roda sob deadline e varios call sites
     * chamam estes getters com o display lock tomado.  A leitura e um load
     * atomico, portanto nunca espera um holder do mutex do gate. */
    std::size_t in_flight() const;
    /* DRAIN: contador persistente de jobs (zumbis incluidos). */
    std::size_t pending_jobs() const;
    /* DRAIN: +1 na reserva (ANTES do enfileiramento) e -1 no free final. */
    void job_reserved();
    void job_freed();
    /* BOUNDED (sem mutex), mesma representacao de `in_flight()`. */
    std::size_t active_tickets() const;

    /* SEAM DE TESTE HOST (a macro nunca e definida em producao/ESP): executa
     * `scope` com `mutex_` em maos para provar, de forma deterministica, que as
     * leituras bounded nao adquirem o mutex.  Nao altera estado. */
#ifdef CYBERDECK_PORTAL_CLICK_GATE_HOST_LOCK_HOOK
    template <typename Scope> void host_hold_mutex_for_test(Scope &&scope) {
        std::lock_guard<std::mutex> lock(mutex_);
        scope();
    }
#endif

  private:
    mutable std::mutex mutex_;
    wait_ops ops_{};
    /* Atomicos: alem da posse do mutex, sao lidos no pre-check 0-wait de
     * `schedule`/`enter` (antes do claim), para que uma admissao ja negada nao
     * publique claim transitorio - o stop normal (`pause`) e os leitores
     * bounded nao veem um contador inflado por uma entrada que sera recusada. */
    std::atomic<bool> fenced_{false};
    /* A0: fence publicado por `fence_nowait()` (release) e lido com acquire. */
    std::atomic<bool> sticky_fence_{false};
    /* DRAIN: jobs registrados (ticket reservado ate o free); zumbi conta. */
    std::atomic<std::size_t> pending_jobs_{0};
    bool timed_out_ = false;
    std::atomic<bool> quarantined_{false};
    std::atomic<bool> paused_{false};
    std::uint64_t activity_generation_ = 0;
    std::uint64_t pause_epoch_ = 0;
    std::uint32_t next_ticket_ = 1;
    std::uint32_t tickets_[k_max_tickets]{};
    /* DRAIN/DEADLINE: contadores lidos SEM o mutex (drain sob deadline e os
     * call sites que rodam com o display lock).  Toda escrita acontece com
     * `mutex_` em maos e o incremento (reserva/claim) e publicado ANTES da
     * checagem final do fence sticky: quando ela nega, o incremento e
     * desfeito sob o mesmo mutex.  Invariante verificada pelos testes: um
     * leitor nunca observa 0 para um ticket/callback que ainda pode executar
     * (sem falso ACK), e as duas publicacoes sao monotonicas quanto ao
     * `pending_jobs` ja linearizado no enfileiramento. */
    std::atomic<std::size_t> active_{0};
    std::atomic<std::size_t> in_flight_{0};
    /* ERRO DO ULTIMO schedule (no enum `schedule_error`, default `none`).
     * Atomico: `schedule` publica o erro em varios pontos, alguns FORA do
     * mutex (pre-check 0-wait do fence/paused/fenced), enquanto
     * `last_schedule_error()` e chamado por `schedule_click`/`schedule_target`
     * SOB o display lock.  Guardar o valor sob o mutex gerava data race real
     * (TSan) e uma espera de mutex no caminho com display lock; o load/store
     * relaxed mantem a semantica externa (ultimo resultado) sem lock. */
    std::atomic<schedule_error> last_error_{schedule_error::none};
};

} // namespace cyberdeck_portal::click_gate
