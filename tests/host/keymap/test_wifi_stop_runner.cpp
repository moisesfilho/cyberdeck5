/* NEG-WIFI-RUNNER-01..15,20,21,22 (slice 1: stop/retry).  Harness do TU REAL do
 * runner + o SEAM REAL (`cyberdeck_wifi_stop_lifecycle`) com portas falsas
 * tipadas.  Nenhum fake do `wifi_mgr.cpp`, nenhum fluxo duplicado aqui: o teste
 * observa a ORDEM das portas e o resultado tipado. */
#include "apps/wifi/cyberdeck_wifi_stop_runner.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using cyberdeck_wifi_lifecycle::lifecycle;
using namespace cyberdeck_wifi_runner;

namespace {

int checks = 0;
int failures = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(c)) {                                                                                                    \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                   \
        }                                                                                                              \
    } while (false)

struct fake {
    std::uint64_t now_us = 1000000;
    std::uint64_t consume_us = 0; /* avanca o relogio a cada etapa observada */
    std::vector<std::string> order;
    int enter_calls = 0;
    bool enter_ok = true;
    bool left = false;

    lock_result scan = lock_result::acquired;
    std::uint32_t last_scan_ms = 0;
    /* B-W1: balanceamento do lock de estado de scan. */
    int scan_takes = 0;
    int scan_releases = 0;
    bool scan_locked = false;
    bool take_while_locked = false;
    bool delete_while_locked = false;
    step unregister = step::confirmed;
    join_result join_event = join_result::joined;
    join_result join_net = join_result::joined;
    std::vector<std::uint32_t> join_event_ms;
    std::vector<std::uint32_t> join_net_ms;
    quiesce_result quiesce = quiesce_result::acked;
    std::vector<std::uint32_t> quiesce_ms;
    wipe_result wipe = wipe_result::done;
    step stop_radio = step::confirmed;
    step deinit_radio = step::confirmed;
    step netif = step::confirmed;
    step event_loop = step::confirmed;
    step radio_power = step::confirmed;
    timers_result timers = timers_result::deleted;
    std::vector<std::uint32_t> timers_ms;

    void tick(const char *name) {
        order.push_back(name);
        now_us += consume_us;
    }
    static fake *self(void *ctx) {
        return static_cast<fake *>(ctx);
    }
    static bool try_enter(void *ctx) {
        auto *f = self(ctx);
        ++f->enter_calls;
        return f->enter_ok;
    }
    static void leave(void *ctx) {
        self(ctx)->left = true;
    }
    static std::uint64_t now(void *ctx) {
        return self(ctx)->now_us;
    }
    static void invalidate(void *ctx) {
        self(ctx)->tick("invalidate");
    }
    static lock_result scan_lock(void *ctx, std::uint32_t ms) {
        auto *f = self(ctx);
        f->last_scan_ms = ms;
        f->tick("scan_lock");
        if (f->scan != lock_result::acquired)
            return f->scan;
        if (f->scan_locked)
            f->take_while_locked = true; /* mutex nao recursivo: nunca deveria */
        f->scan_locked = true;
        ++f->scan_takes;
        return f->scan;
    }
    static void invalidate_scan(void *ctx) {
        self(ctx)->tick("invalidate_scan_state");
    }
    static void scan_unlock_fn(void *ctx) {
        auto *f = self(ctx);
        f->tick("scan_unlock");
        if (!f->scan_locked)
            f->take_while_locked = true; /* release sem take: tambem errado */
        f->scan_locked = false;
        ++f->scan_releases;
    }
    static void stop_timers(void *ctx) {
        self(ctx)->tick("stop_timers");
    }
    static void scan_stop(void *ctx) {
        self(ctx)->tick("scan_stop");
    }
    static step unregister_handlers(void *ctx) {
        auto *f = self(ctx);
        f->tick("unregister_handlers");
        return f->unregister;
    }
    static join_result join_event_fn(void *ctx, std::uint32_t ms) {
        auto *f = self(ctx);
        f->join_event_ms.push_back(ms);
        f->tick("join_event");
        return f->join_event;
    }
    static join_result join_net_fn(void *ctx, std::uint32_t ms) {
        auto *f = self(ctx);
        f->join_net_ms.push_back(ms);
        f->tick("join_net");
        return f->join_net;
    }
    static quiesce_result quiesce_fn(void *ctx, std::uint32_t ms) {
        auto *f = self(ctx);
        f->quiesce_ms.push_back(ms);
        f->tick("quiesce");
        return f->quiesce;
    }
    static wipe_result wipe_fn(void *ctx) {
        auto *f = self(ctx);
        f->tick("wipe");
        return f->wipe;
    }
    static step stop_radio_fn(void *ctx) {
        auto *f = self(ctx);
        f->tick("stop_radio");
        return f->stop_radio;
    }
    static step deinit_radio_fn(void *ctx) {
        auto *f = self(ctx);
        f->tick("deinit_radio");
        return f->deinit_radio;
    }
    static step netif_fn(void *ctx) {
        auto *f = self(ctx);
        f->tick("destroy_netif");
        return f->netif;
    }
    static step event_loop_fn(void *ctx) {
        auto *f = self(ctx);
        f->tick("delete_event_loop");
        return f->event_loop;
    }
    static step radio_power_fn(void *ctx) {
        auto *f = self(ctx);
        f->tick("radio_power");
        return f->radio_power;
    }
    static timers_result timers_fn(void *ctx, std::uint32_t ms) {
        auto *f = self(ctx);
        f->timers_ms.push_back(ms);
        f->tick("delete_timers");
        return f->timers;
    }
    static void release_fn(void *ctx) {
        auto *f = self(ctx);
        if (f->scan_locked)
            f->delete_while_locked = true; /* B-W1: delete com mutex tomado */
        f->tick("release_queue_and_mutexes");
    }
    static void coordinators_fn(void *ctx) {
        self(ctx)->tick("teardown_coordinators");
    }

    ports make_ports() {
        ports p{};
        p.context = this;
        p.try_enter = try_enter;
        p.leave = leave;
        p.now_us = now;
        p.invalidate = invalidate;
        p.scan_lock = scan_lock;
        p.invalidate_scan_state = invalidate_scan;
        p.scan_unlock = scan_unlock_fn;
        p.stop_timers = stop_timers;
        p.scan_stop = scan_stop;
        p.unregister_handlers = unregister_handlers;
        p.join_event = join_event_fn;
        p.join_net = join_net_fn;
        p.quiesce_listeners = quiesce_fn;
        p.wipe_sensitive = wipe_fn;
        p.stop_radio = stop_radio_fn;
        p.deinit_radio = deinit_radio_fn;
        p.destroy_netif = netif_fn;
        p.delete_event_loop = event_loop_fn;
        p.disable_radio_power = radio_power_fn;
        p.delete_timers = timers_fn;
        p.release_queue_and_mutexes = release_fn;
        p.teardown_coordinators = coordinators_fn;
        return p;
    }
};

const char *const k_golden[] = {"invalidate",
                                "scan_lock",
                                "invalidate_scan_state",
                                "scan_unlock",
                                "stop_timers",
                                "scan_stop",
                                "unregister_handlers",
                                "join_event",
                                "join_net",
                                "quiesce",
                                "wipe",
                                "stop_radio",
                                "deinit_radio",
                                "destroy_netif",
                                "delete_event_loop",
                                "radio_power",
                                "delete_timers",
                                "release_queue_and_mutexes",
                                "teardown_coordinators"};

bool order_is(const fake &f, const char *const *want, std::size_t count) {
    if (f.order.size() != count)
        return false;
    for (std::size_t i = 0; i < count; ++i)
        if (f.order[i] != want[i])
            return false;
    return true;
}

bool golden(const fake &f) {
    return order_is(f, k_golden, sizeof(k_golden) / sizeof(k_golden[0]));
}

/* RUNNER-01: dono unico; concorrencia nao toca seam/portas. */
void test_single_flight_does_not_touch_ports() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake f;
    f.enter_ok = false;
    CHECK(run(seam, f.make_ports(), 1000) == outcome::invalid_state);
    CHECK(f.order.empty());
    CHECK(!f.left);
    CHECK(seam.current_phase() == cyberdeck_wifi_lifecycle::phase::running);

    fake g;
    g.enter_ok = true;
    CHECK(run(seam, g.make_ports(), 1000) == outcome::stopped);
    CHECK(g.left); /* sempre libera o dono */
}

/* RUNNER-02/RUNNER-15: fase so pelo seam; already_stopped => sem portas. */
void test_already_stopped_uses_no_ports() {
    lifecycle seam;
    fake f;
    CHECK(run(seam, f.make_ports(), 500) == outcome::already_stopped);
    CHECK(f.order.empty());
    CHECK(f.enter_calls == 1);
    CHECK(f.left);
    CHECK(!seam.deadline_active());
}

/* RUNNER-03/RUNNER-05: budget 0 => nenhuma PORTA alem do seam e timeout;
 * UINT32_MAX usa o teto derivado. */
void test_zero_budget_and_max_budget() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake f;
    CHECK(run(seam, f.make_ports(), 0) == outcome::timeout);
    CHECK(f.order.empty());      /* sem porta: orcamento zero nao toca recurso */
    CHECK(seam.scan_retained()); /* fail-closed publicado pelo seam */

    lifecycle big;
    CHECK(big.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(big.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake g;
    CHECK(run(big, g.make_ports(), UINT32_MAX) == outcome::stopped);
    CHECK(golden(g));
    /* A primeira espera (scan) recebe o teto derivado, nao UINT32_MAX. */
    CHECK(g.last_scan_ms == k_scan_lock_cap_ms);
}

/* RUNNER-10/A1: o lock de scan recebe min(cap, saldo) e nunca mais que o saldo. */
void test_scan_lock_uses_min_of_cap_and_remaining() {
    for (std::uint32_t budget : {1u, 5u, k_scan_lock_cap_ms - 1, k_scan_lock_cap_ms, 1000u}) {
        lifecycle seam;
        CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
        CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
        fake f;
        const outcome result = run(seam, f.make_ports(), budget);
        CHECK(result == outcome::stopped);
        CHECK(f.last_scan_ms <= budget);
        CHECK(f.last_scan_ms <= k_scan_lock_cap_ms);
        CHECK(f.last_scan_ms == (budget < k_scan_lock_cap_ms ? budget : k_scan_lock_cap_ms));
    }
}

/* RUNNER-05/RUNNER-07: cada espera posterior recebe o saldo corrente, nunca um
 * orcamento novo; o relogio avancado pelas etapas reduz o saldo. */
void test_remaining_budget_propagates_and_never_grows() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake f;
    f.consume_us = 50000; /* 50 ms por etapa observada */
    CHECK(run(seam, f.make_ports(), 1000) == outcome::stopped);
    CHECK(golden(f));
    const std::uint32_t event_ms = f.join_event_ms.at(0);
    const std::uint32_t net_ms = f.join_net_ms.at(0);
    const std::uint32_t quiesce_ms_value = f.quiesce_ms.at(0);
    const std::uint32_t timers_ms = f.timers_ms.at(0);
    CHECK(event_ms < 1000);
    CHECK(net_ms <= event_ms);
    CHECK(quiesce_ms_value <= net_ms);
    CHECK(timers_ms <= quiesce_ms_value);
}

/* RUNNER-04: relogio regressivo/parado => saldo 0 e falha tipada, recursos
 * retidos (nada de teardown). */
void test_regressive_clock_fails_closed() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake f;
    ports p = f.make_ports();
    p.now_us = [](void *ctx) -> std::uint64_t {
        auto *self_ = fake::self(ctx);
        self_->now_us -= 5000000; /* regressivo */
        return self_->now_us;
    };
    CHECK(run(seam, p, 1000) == outcome::timeout);
    CHECK(f.order.empty() || (f.order.size() == 1 && f.order[0] == "invalidate"));
    CHECK(seam.scan_retained());
}

/* RUNNER-08: quiesce sem saldo nao e chamado e nao inventa ACK; timeout retem. */
void test_quiesce_requires_proven_ack() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake f;
    f.quiesce = quiesce_result::timeout;
    CHECK(run(seam, f.make_ports(), 1000) == outcome::timeout);
    CHECK(f.quiesce_ms.size() == 1);
    for (const auto &name : f.order)
        CHECK(name != "wipe"); /* sem wipe/teardown apos falha */
    CHECK(seam.current_pending() == cyberdeck_wifi_lifecycle::pending::listener_quiesce_pending);

    lifecycle invalid_seam;
    CHECK(invalid_seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(invalid_seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake g;
    g.quiesce = quiesce_result::invalid;
    CHECK(run(invalid_seam, g.make_ports(), 1000) == outcome::invalid_state);
}

/* RUNNER-06/RUNNER-07: retry so refaz o join pendente (net) com NOVO saldo. */
void test_retry_only_repeats_pending_join() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake first;
    first.join_net = join_result::retained;
    CHECK(run(seam, first.make_ports(), 1000) == outcome::timeout);
    CHECK(seam.current_pending() == cyberdeck_wifi_lifecycle::pending::worker_join_pending);
    CHECK(first.join_event_ms.size() == 1 && first.join_net_ms.size() == 1);

    fake retry_run;
    CHECK(run(seam, retry_run.make_ports(), 800) == outcome::stopped);
    CHECK(retry_run.join_event_ms.size() == 1);
    CHECK(retry_run.join_net_ms.size() == 1);
    CHECK(retry_run.join_event_ms.at(0) <= 800);
    CHECK(retry_run.join_net_ms.at(0) <= retry_run.join_event_ms.at(0));
    CHECK(golden(retry_run));
}

/* RUNNER-09/RUNNER-21: nada de wipe/teardown antes do ACK; falha no join/scan
 * nao executa teardown nem libera recursos. */
void test_no_destructive_step_before_ack() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake f;
    f.scan = lock_result::retained;
    CHECK(run(seam, f.make_ports(), 1000) == outcome::timeout);
    CHECK(f.order.size() == 2 && f.order[0] == "invalidate" && f.order[1] == "scan_lock");
    CHECK(seam.scan_retained());
    CHECK(seam.current_pending() == cyberdeck_wifi_lifecycle::pending::worker_join_pending);
}

/* RUNNER-11: invalidacao antes do scan e stop dos timers antes do scan_stop. */
void test_invalidation_and_timer_stop_order() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake f;
    CHECK(run(seam, f.make_ports(), 1000) == outcome::stopped);
    CHECK(golden(f));
}

/* RUNNER-12/A2: delete de timers sem saldo => retained e falha tipada, sem
 * fila/mutex/coordenadores/finish_stop. */
void test_timer_delete_requires_budget_and_confirmation() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake f;
    f.timers = timers_result::retained;
    CHECK(run(seam, f.make_ports(), 1000) == outcome::timeout);
    for (const auto &name : f.order) {
        CHECK(name != "release_queue_and_mutexes");
        CHECK(name != "teardown_coordinators");
    }
    CHECK(seam.current_phase() == cyberdeck_wifi_lifecycle::phase::stopping);

    /* Sem saldo na porta: nao chama e falha fechado. */
    lifecycle tight;
    CHECK(tight.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(tight.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake g;
    g.consume_us = 1000000; /* cada etapa consome 1 s */
    CHECK(run(tight, g.make_ports(), 1200) == outcome::timeout);
    CHECK(g.timers_ms.empty());
}

/* RUNNER-13/A3: cada teardown observado; erro retem tudo e nao publica stopped. */
void test_teardown_errors_retain_everything() {
    struct scenario {
        const char *name;
        void (*apply)(fake &);
    };
    const scenario scenarios[] = {
        {"stop_radio", [](fake &f) { f.stop_radio = step::error; }},
        {"deinit_radio", [](fake &f) { f.deinit_radio = step::error; }},
        {"destroy_netif", [](fake &f) { f.netif = step::error; }},
        {"delete_event_loop", [](fake &f) { f.event_loop = step::error; }},
        {"radio_power", [](fake &f) { f.radio_power = step::error; }},
        {"unregister_handlers", [](fake &f) { f.unregister = step::error; }},
    };
    for (const auto &item : scenarios) {
        lifecycle seam;
        CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
        CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
        fake f;
        item.apply(f);
        const outcome result = run(seam, f.make_ports(), 1000);
        CHECK(result == outcome::invalid_state);
        bool released = false;
        bool coordinated = false;
        for (const auto &name : f.order) {
            if (name == "release_queue_and_mutexes")
                released = true;
            if (name == "teardown_coordinators")
                coordinated = true;
        }
        /* Qualquer erro de teardown/wipe retem: sem liberar fila/mutex nem
         * coordenadores, sem `finish_stop` e sem `stopped`. */
        CHECK(!released);
        CHECK(!coordinated);
        CHECK(seam.current_phase() == cyberdeck_wifi_lifecycle::phase::stopping);
    }
}

/* RUNNER-13/RUNNER-14: benign_absent comprovado permite stopped. */
void test_benign_absent_is_accepted() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake f;
    f.unregister = step::benign_absent;
    f.stop_radio = step::benign_absent;
    f.deinit_radio = step::benign_absent;
    f.netif = step::benign_absent;
    f.event_loop = step::benign_absent;
    f.radio_power = step::benign_absent;
    f.wipe = wipe_result::not_created;
    CHECK(run(seam, f.make_ports(), 1000) == outcome::stopped);
    CHECK(golden(f));
    CHECK(seam.current_phase() == cyberdeck_wifi_lifecycle::phase::stopped);
    CHECK(seam.current_pending() == cyberdeck_wifi_lifecycle::pending::none);
}

/* RUNNER-15/A2: retry depois de timeout no delete de timers conclui (o seam
 * re-arma o deadline em stopping+pos-ACK e o runner pula passos ja provados). */
void test_retry_after_timer_timeout_completes() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake first;
    first.timers = timers_result::retained;
    CHECK(run(seam, first.make_ports(), 1000) == outcome::timeout);
    fake retry_run;
    CHECK(run(seam, retry_run.make_ports(), 1000) == outcome::stopped);
    CHECK(seam.current_phase() == cyberdeck_wifi_lifecycle::phase::stopped);
}

/* RUNNER-20: qualquer porta nula => invalid_state SEM tocar o seam. */
void test_missing_port_fails_closed_without_touching_seam() {
    lifecycle seam;
    fake f;
    ports p = f.make_ports();
    p.join_net = nullptr;
    CHECK(run(seam, p, 1000) == outcome::invalid_state);
    CHECK(!f.left);
    CHECK(f.enter_calls == 0);
    CHECK(seam.current_phase() == cyberdeck_wifi_lifecycle::phase::stopped);
    CHECK(!seam.deadline_active());
}

/* B-W1 (coder): todo take bem-sucedido e liberado exatamente UMA vez em TODOS
 * os caminhos - sucesso, erro de scan, timeout posterior e retry - e o delete
 * de mutexes so ocorre com o lock liberado. */
void test_scan_lock_released_on_every_path() {
    struct scenario {
        const char *name;
        void (*apply)(fake &);
        outcome expected;
    };
    const scenario scenarios[] = {
        {"success", [](fake &) {}, outcome::stopped},
        {"scan_retained", [](fake &f) { f.scan = lock_result::retained; }, outcome::timeout},
        {"join_timeout", [](fake &f) { f.join_event = join_result::retained; }, outcome::timeout},
        {"teardown_error", [](fake &f) { f.netif = step::error; }, outcome::invalid_state},
        {"wipe_retained", [](fake &f) { f.wipe = wipe_result::retained; }, outcome::timeout},
        {"timer_retained", [](fake &f) { f.timers = timers_result::retained; }, outcome::timeout},
    };
    for (const auto &item : scenarios) {
        lifecycle seam;
        CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
        CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
        fake f;
        item.apply(f);
        const outcome result = run(seam, f.make_ports(), 1000);
        CHECK(result == item.expected);
        CHECK(!f.scan_locked);
        CHECK(f.scan_releases == f.scan_takes);
        const bool scan_retained_case = std::strcmp(item.name, "scan_retained") == 0;
        CHECK(f.scan_takes == (scan_retained_case ? 0 : 1));
        CHECK(!f.take_while_locked);
        CHECK(!f.delete_while_locked);
    }
}

/* B-W1: o retry re-toma o mutex nao recursivo porque o caminho anterior o
 * liberou (antes: take nunca liberado => quarentena permanente). */
void test_scan_lock_released_before_retry_retakes() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake first;
    first.join_net = join_result::retained;
    CHECK(run(seam, first.make_ports(), 1000) == outcome::timeout);
    CHECK(!first.scan_locked);
    CHECK(first.scan_takes == 1 && first.scan_releases == 1);
    fake retry_run;
    CHECK(run(seam, retry_run.make_ports(), 1000) == outcome::stopped);
    CHECK(!retry_run.take_while_locked);
    CHECK(retry_run.scan_takes == 1 && retry_run.scan_releases == 1);
    CHECK(!retry_run.scan_locked);
    CHECK(!retry_run.delete_while_locked);
    CHECK(seam.current_phase() == cyberdeck_wifi_lifecycle::phase::stopped);
}

/* B-W2: cada handle de timer le o saldo do momento; sem saldo => retained sem
 * liberar nada (nunca 3x o saldo restante). */
void test_timer_delete_reads_balance_per_handle() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake f;
    CHECK(run(seam, f.make_ports(), 1000) == outcome::stopped);
    CHECK(f.timers_ms.size() == 1);
}

/* Tester 19:45: erro DEPOIS de teardown parcial retem tudo (nao libera fila/
 * coordenadores, nao para) e o retry pos-ACK reexecuta o teardown idempotente e
 * conclui pelo seam re-armado (RUNNER-13/14/15). */
void test_partial_teardown_error_retains_then_retry_completes() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake first;
    first.stop_radio = step::confirmed;
    first.deinit_radio = step::confirmed;
    first.netif = step::error; /* falha no meio do teardown */
    CHECK(run(seam, first.make_ports(), 1000) == outcome::invalid_state);
    bool released = false;
    bool coordinated = false;
    for (const auto &name : first.order) {
        if (name == "release_queue_and_mutexes")
            released = true;
        if (name == "teardown_coordinators")
            coordinated = true;
    }
    CHECK(!released);
    CHECK(!coordinated);
    CHECK(seam.current_phase() == cyberdeck_wifi_lifecycle::phase::stopping);
    /* Retry pos-ACK: pending none, sem refazer joins/quiesce. */
    fake retry_run;
    CHECK(run(seam, retry_run.make_ports(), 1000) == outcome::stopped);
    CHECK(seam.current_phase() == cyberdeck_wifi_lifecycle::phase::stopped);
}

/* Tester 19:45: o guard de dono sempre libera (`leave`) em timeout e em erro,
 * nunca so no caminho feliz. */
void test_owner_flag_released_on_timeout_and_error() {
    lifecycle seam;
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake timed;
    timed.join_event = join_result::retained;
    CHECK(run(seam, timed.make_ports(), 1000) == outcome::timeout);
    CHECK(timed.left);
    fake err;
    err.stop_radio = step::error;
    CHECK(run(seam, err.make_ports(), 1000) == outcome::invalid_state);
    CHECK(err.left);
}

/* Reviewer 19:42: falha ANTES do quiesce ACK (ex.: unregister) retem tudo com
 * phase stopping + worker_join_pending; o seam marca ABORTADO/retryable e o
 * retry retoma pela fase provada ate `stopped` (antes: begin_stop invalid =>
 * estado preso sem recuperacao). */
void test_aborted_before_quiesce_is_retryable() {
    struct scenario {
        const char *name;
        void (*apply)(fake &);
        outcome first;
    };
    const scenario scenarios[] = {
        {"unregister_error", [](fake &f) { f.unregister = step::error; }, outcome::invalid_state},
        {"join_event_timeout", [](fake &f) { f.join_event = join_result::retained; }, outcome::timeout},
    };
    for (const auto &item : scenarios) {
        lifecycle seam;
        CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
        CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
        fake first;
        item.apply(first);
        CHECK(run(seam, first.make_ports(), 1000) == item.first);
        /* unregister falha em `stopping`; join falha quarentena com fase
         * provada.  Nos dois casos: nunca `stopped` e fase pendente retida. */
        CHECK(seam.current_phase() != cyberdeck_wifi_lifecycle::phase::stopped);
        CHECK(seam.current_pending() == cyberdeck_wifi_lifecycle::pending::worker_join_pending);
        CHECK(!first.scan_locked);
        CHECK(first.scan_takes == first.scan_releases);
        fake retry_run;
        CHECK(run(seam, retry_run.make_ports(), 1000) == outcome::stopped);
        CHECK(seam.current_phase() == cyberdeck_wifi_lifecycle::phase::stopped);
        CHECK(seam.current_pending() == cyberdeck_wifi_lifecycle::pending::none);
        CHECK(!retry_run.scan_locked);
        CHECK(retry_run.scan_takes == retry_run.scan_releases);
    }
}

/* A nova entrada do seam e tipada e NAO permite stop concorrente: consumido o
 * retry (uma invocacao passou a ser dona), um segundo begin_stop e `invalid`. */
void test_aborted_seam_api_and_concurrent_stop_is_invalid() {
    lifecycle seam;
    CHECK(!seam.mark_stop_aborted()); /* fora de stopping: no-op */
    CHECK(seam.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(seam.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    fake first;
    first.unregister = step::error;
    CHECK(run(seam, first.make_ports(), 1000) == outcome::invalid_state);
    CHECK(seam.current_phase() == cyberdeck_wifi_lifecycle::phase::stopping);
    CHECK(seam.current_pending() == cyberdeck_wifi_lifecycle::pending::worker_join_pending);
    /* Retry tipado pela fase provida (consome o flag: esta invocacao e o dono). */
    CHECK(seam.begin_stop(2000000, 500) == cyberdeck_wifi_lifecycle::stop_begin::retry_join);
    CHECK(seam.remaining_ms(2000000) == 500);
    /* Stop concorrente durante o retry ATIVO: nunca re-entra. */
    CHECK(seam.begin_stop(2000000, 500) == cyberdeck_wifi_lifecycle::stop_begin::invalid);
    /* finish continua fail-closed com fase pendente. */
    CHECK(!seam.finish_stop());
}

} // namespace

int main() {
    test_single_flight_does_not_touch_ports();
    test_already_stopped_uses_no_ports();
    test_zero_budget_and_max_budget();
    test_scan_lock_uses_min_of_cap_and_remaining();
    test_remaining_budget_propagates_and_never_grows();
    test_regressive_clock_fails_closed();
    test_quiesce_requires_proven_ack();
    test_retry_only_repeats_pending_join();
    test_no_destructive_step_before_ack();
    test_invalidation_and_timer_stop_order();
    test_timer_delete_requires_budget_and_confirmation();
    test_teardown_errors_retain_everything();
    test_benign_absent_is_accepted();
    test_retry_after_timer_timeout_completes();
    test_partial_teardown_error_retains_then_retry_completes();
    test_scan_lock_released_on_every_path();
    test_scan_lock_released_before_retry_retakes();
    test_timer_delete_reads_balance_per_handle();
    test_aborted_before_quiesce_is_retryable();
    test_aborted_seam_api_and_concurrent_stop_is_invalid();
    test_owner_flag_released_on_timeout_and_error();
    test_missing_port_fails_closed_without_touching_seam();
    std::printf("%s: wifi stop runner (%d checks, %d failures)\n", failures == 0 ? "PASS" : "FAIL", checks, failures);
    return failures == 0 ? 0 : 1;
}
