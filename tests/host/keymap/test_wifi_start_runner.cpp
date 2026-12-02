/* NEG-WIFI-START-01..26 (slice 2: start/rollback).  Harness do TU REAL do
 * runner + o SEAM REAL (`cyberdeck_wifi_lifecycle`) com portas falsas tipadas.
 * Nenhum fake do `wifi_mgr.cpp`, nenhum fluxo duplicado: o teste observa a
 * ORDEM das portas, o saldo de cada espera e o resultado tipado. */
#include "apps/wifi/cyberdeck_wifi_start_runner.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using cyberdeck_wifi_lifecycle::lifecycle;
using cyberdeck_wifi_lifecycle::pending;
using cyberdeck_wifi_lifecycle::phase;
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
    std::uint64_t rollback_consume_us = 0;
    bool in_rollback = false;
    std::vector<std::string> order;
    int enter_calls = 0;
    bool enter_ok = true;
    bool left = false;

    bool can_start = true;
    create_result primitives = create_result::created;
    create_result queues = create_result::created;
    init_result coordinator = init_result::ok;
    hosted_result hosted = hosted_result::ready;
    std::vector<std::uint32_t> hosted_ms;
    load_result config = load_result::loaded;
    init_result netif_stack = init_result::ok;
    init_result event_loop = init_result::ok;
    init_result netif = init_result::ok;
    init_result wifi = init_result::ok;
    init_result mode = init_result::ok;
    init_result handlers = init_result::ok;
    create_result timers = create_result::created;
    worker_result event_worker = worker_result::created;
    init_result radio = init_result::ok;
    init_result scan_timer = init_result::ok;
    worker_result net_worker = worker_result::created;
    discard_result discard = discard_result::done;
    resume_result resume = resume_result::resumed;
    int publish_calls = 0;

    join_result join_event = join_result::joined;
    join_result join_net = join_result::joined;
    std::vector<std::uint32_t> join_event_ms;
    std::vector<std::uint32_t> join_net_ms;
    wipe_result wipe = wipe_result::done;
    timers_result timers_delete = timers_result::deleted;
    std::vector<std::uint32_t> timers_ms;
    step unregister = step::confirmed;
    step stop_radio = step::confirmed;
    step deinit_radio = step::confirmed;
    step destroy_netif = step::confirmed;
    step delete_event_loop = step::confirmed;
    step radio_power = step::confirmed;
    bool released = false;
    bool cleared = false;
    bool coordinated = false;

    void tick(const char *name) {
        order.push_back(name);
        now_us += in_rollback ? rollback_consume_us : consume_us;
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
    static bool startable(void *ctx) {
        self(ctx)->tick("startable");
        return self(ctx)->can_start;
    }
    static void reset_signals(void *ctx) {
        self(ctx)->tick("reset_signals");
    }
    static create_result primitives_fn(void *ctx) {
        self(ctx)->tick("create_primitives");
        return self(ctx)->primitives;
    }
    static create_result queues_fn(void *ctx) {
        self(ctx)->tick("create_queues");
        return self(ctx)->queues;
    }
    static init_result coordinator_fn(void *ctx) {
        self(ctx)->tick("init_coordinator");
        return self(ctx)->coordinator;
    }
    static void prepare_state(void *ctx) {
        self(ctx)->tick("prepare_state");
    }
    static hosted_result hosted_fn(void *ctx, std::uint32_t ms) {
        auto *f = self(ctx);
        f->hosted_ms.push_back(ms);
        f->tick("hosted_prepare");
        return f->hosted;
    }
    static load_result config_fn(void *ctx) {
        self(ctx)->tick("load_config");
        return self(ctx)->config;
    }
    static init_result netif_stack_fn(void *ctx) {
        self(ctx)->tick("init_netif_stack");
        return self(ctx)->netif_stack;
    }
    static init_result event_loop_fn(void *ctx) {
        self(ctx)->tick("create_event_loop");
        return self(ctx)->event_loop;
    }
    static init_result netif_fn(void *ctx) {
        self(ctx)->tick("create_netif");
        return self(ctx)->netif;
    }
    static init_result wifi_fn(void *ctx) {
        self(ctx)->tick("wifi_init");
        return self(ctx)->wifi;
    }
    static init_result mode_fn(void *ctx) {
        self(ctx)->tick("set_mode");
        return self(ctx)->mode;
    }
    static init_result handlers_fn(void *ctx) {
        self(ctx)->tick("register_handlers");
        return self(ctx)->handlers;
    }
    static create_result timers_fn(void *ctx) {
        self(ctx)->tick("create_timers");
        return self(ctx)->timers;
    }
    static worker_result event_worker_fn(void *ctx) {
        self(ctx)->tick("create_event_worker");
        return self(ctx)->event_worker;
    }
    static init_result radio_fn(void *ctx) {
        self(ctx)->tick("start_radio");
        return self(ctx)->radio;
    }
    static init_result scan_timer_fn(void *ctx) {
        self(ctx)->tick("start_scan_timer");
        return self(ctx)->scan_timer;
    }
    static worker_result net_worker_fn(void *ctx) {
        self(ctx)->tick("create_net_worker");
        return self(ctx)->net_worker;
    }
    static void mark_started(void *ctx) {
        self(ctx)->tick("mark_started");
    }
    static discard_result discard_fn(void *ctx) {
        self(ctx)->tick("discard_snapshot");
        return self(ctx)->discard;
    }
    static resume_result resume_fn(void *ctx) {
        self(ctx)->tick("resume_admission");
        return self(ctx)->resume;
    }
    static void publish(void *ctx) {
        auto *f = self(ctx);
        ++f->publish_calls;
        f->tick("publish_state");
    }
    static void invalidate(void *ctx) {
        self(ctx)->in_rollback = true;
        self(ctx)->tick("invalidate");
    }
    static join_result join_event_fn(void *ctx, std::uint32_t ms) {
        auto *f = self(ctx);
        f->in_rollback = true;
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
    static wipe_result wipe_fn(void *ctx) {
        self(ctx)->tick("wipe_sensitive");
        return self(ctx)->wipe;
    }
    static timers_result delete_timers_fn(void *ctx, std::uint32_t ms) {
        auto *f = self(ctx);
        f->timers_ms.push_back(ms);
        f->tick("delete_timers");
        return f->timers_delete;
    }
    static step unregister_fn(void *ctx) {
        self(ctx)->tick("unregister_handlers");
        return self(ctx)->unregister;
    }
    static step stop_radio_fn(void *ctx) {
        self(ctx)->tick("stop_radio");
        return self(ctx)->stop_radio;
    }
    static step deinit_fn(void *ctx) {
        self(ctx)->tick("deinit_radio");
        return self(ctx)->deinit_radio;
    }
    static step netif_destroy_fn(void *ctx) {
        self(ctx)->tick("destroy_netif");
        return self(ctx)->destroy_netif;
    }
    static step loop_fn(void *ctx) {
        self(ctx)->tick("delete_event_loop");
        return self(ctx)->delete_event_loop;
    }
    static step power_fn(void *ctx) {
        self(ctx)->tick("radio_power");
        return self(ctx)->radio_power;
    }
    static void release_fn(void *ctx) {
        auto *f = self(ctx);
        f->released = true;
        f->tick("release_queue_and_mutexes");
    }
    static void clear_fn(void *ctx) {
        auto *f = self(ctx);
        f->cleared = true;
        f->tick("clear_start_state");
    }
    static void coordinators_fn(void *ctx) {
        auto *f = self(ctx);
        f->coordinated = true;
        f->tick("teardown_coordinators");
    }

    start_ports make_ports() {
        start_ports p{};
        p.context = this;
        p.try_enter = try_enter;
        p.leave = leave;
        p.now_us = now;
        p.startable = startable;
        p.reset_signals = reset_signals;
        p.create_primitives = primitives_fn;
        p.create_queues = queues_fn;
        p.init_coordinator = coordinator_fn;
        p.prepare_state = prepare_state;
        p.hosted_prepare = hosted_fn;
        p.load_config = config_fn;
        p.init_netif_stack = netif_stack_fn;
        p.create_event_loop = event_loop_fn;
        p.create_netif = netif_fn;
        p.wifi_init = wifi_fn;
        p.set_mode = mode_fn;
        p.register_handlers = handlers_fn;
        p.create_timers = timers_fn;
        p.create_event_worker = event_worker_fn;
        p.start_radio = radio_fn;
        p.start_scan_timer = scan_timer_fn;
        p.create_net_worker = net_worker_fn;
        p.mark_started = mark_started;
        p.discard_snapshot = discard_fn;
        p.resume_admission = resume_fn;
        p.publish_state = publish;
        p.invalidate = invalidate;
        p.join_event = join_event_fn;
        p.join_net = join_net_fn;
        p.wipe_sensitive = wipe_fn;
        p.delete_timers = delete_timers_fn;
        p.unregister_handlers = unregister_fn;
        p.stop_radio = stop_radio_fn;
        p.deinit_radio = deinit_fn;
        p.destroy_netif = netif_destroy_fn;
        p.delete_event_loop = loop_fn;
        p.disable_radio_power = power_fn;
        p.release_queue_and_mutexes = release_fn;
        p.clear_start_state = clear_fn;
        p.teardown_coordinators = coordinators_fn;
        return p;
    }
};

const char *const k_golden[] = {"startable",        "reset_signals",     "create_primitives", "create_queues",
                                "init_coordinator", "prepare_state",     "hosted_prepare",    "load_config",
                                "init_netif_stack", "create_event_loop", "create_netif",      "wifi_init",
                                "set_mode",         "register_handlers", "create_timers",     "create_event_worker",
                                "start_radio",      "start_scan_timer",  "create_net_worker", "mark_started",
                                "discard_snapshot", "resume_admission",  "publish_state"};

const char *const k_golden_rollback[] = {"invalidate",        "join_event",           "join_net",
                                         "wipe_sensitive",    "delete_timers",        "unregister_handlers",
                                         "stop_radio",        "deinit_radio",         "destroy_netif",
                                         "delete_event_loop", "radio_power",          "release_queue_and_mutexes",
                                         "clear_start_state", "teardown_coordinators"};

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

/* Ordem golden do rollback: as portas de criacao NAO aparecem e as de teardown
 * aparecem exatamente uma vez. */
bool rollback_golden(const fake &f) {
    const std::size_t count = sizeof(k_golden_rollback) / sizeof(k_golden_rollback[0]);
    if (f.order.size() < count)
        return false;
    for (std::size_t i = 0; i < count; ++i)
        if (f.order[f.order.size() - count + i] != k_golden_rollback[i])
            return false;
    return true;
}

/* START-01: `running` => OK sem portas/efeitos; start concorrente nao toca o
 * seam nem os recursos. */
void test_already_running_and_single_flight() {
    lifecycle seam;
    fake f;
    CHECK(run_start(seam, f.make_ports(), k_max_budget_ms) == start_outcome::started);
    CHECK(golden(f));
    CHECK(seam.current_phase() == phase::running);
    const std::uint64_t generation = seam.generation();
    CHECK(!seam.deadline_active());

    fake second;
    CHECK(run_start(seam, second.make_ports(), k_max_budget_ms) == start_outcome::already_running);
    CHECK(second.order.empty());
    CHECK(second.enter_calls == 1);
    CHECK(second.left);
    CHECK(seam.generation() == generation);

    fake busy;
    busy.enter_ok = false;
    lifecycle fresh;
    CHECK(run_start(fresh, busy.make_ports(), k_max_budget_ms) == start_outcome::invalid_state);
    CHECK(busy.order.empty());
    CHECK(!busy.left);
    CHECK(fresh.current_phase() == phase::stopped);
}

/* START-02/START-22: so stopped+sem scan inicia; `starting`/`stopping`/
 * `quarantined` recusam sem tocar portas; geracao incrementa uma vez. */
void test_entry_phases_are_refused_without_ports() {
    lifecycle starting;
    CHECK(starting.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    fake a;
    CHECK(run_start(starting, a.make_ports(), k_max_budget_ms) == start_outcome::invalid_state);
    CHECK(a.order.empty());
    CHECK(starting.current_phase() == phase::starting);

    lifecycle quarantined;
    CHECK(quarantined.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(quarantined.on_rollback_join(false) == cyberdeck_wifi_lifecycle::rollback_join_step::quarantine_join);
    fake b;
    CHECK(run_start(quarantined, b.make_ports(), k_max_budget_ms) == start_outcome::invalid_state);
    CHECK(b.order.empty());

    lifecycle stopping;
    CHECK(stopping.begin_start() == cyberdeck_wifi_lifecycle::start_begin::start);
    CHECK(stopping.on_resume(true) == cyberdeck_wifi_lifecycle::resume_step::running);
    CHECK(stopping.begin_stop(2000000, 1000) == cyberdeck_wifi_lifecycle::stop_begin::start);
    fake c;
    CHECK(run_start(stopping, c.make_ports(), k_max_budget_ms) == start_outcome::invalid_state);
    CHECK(c.order.empty());

    lifecycle fresh;
    fake d;
    CHECK(run_start(fresh, d.make_ports(), k_max_budget_ms) == start_outcome::started);
    CHECK(fresh.generation() == 1);
    CHECK(fresh.current_phase() == phase::running);
}

/* START-03: budget 0 => falha tipada sem porta e sem transicao; UINT32_MAX e
 * overflow clampam no teto derivado (nenhum literal no teste). */
void test_budget_zero_and_clamp() {
    lifecycle zero;
    fake z;
    CHECK(run_start(zero, z.make_ports(), 0) == start_outcome::timeout);
    CHECK(z.order.empty());
    CHECK(z.enter_calls == 0);
    CHECK(!z.left);
    CHECK(zero.current_phase() == phase::stopped);
    CHECK(!zero.deadline_active());

    lifecycle big;
    fake b;
    CHECK(run_start(big, b.make_ports(), UINT32_MAX) == start_outcome::started);
    CHECK(golden(b));
    CHECK(!b.hosted_ms.empty() && b.hosted_ms.at(0) == k_max_budget_ms);

    lifecycle over;
    fake o;
    CHECK(run_start(over, o.make_ports(), k_max_budget_ms + 1) == start_outcome::started);
    CHECK(!o.hosted_ms.empty() && o.hosted_ms.at(0) == k_max_budget_ms);
}

/* START-03/START-10: toda espera controlada recebe o SALDO corrente; o
 * rollback consome a MESMA deadline (nunca um budget novo). */
void test_remaining_budget_is_shared_with_rollback() {
    lifecycle seam;
    fake f;
    f.consume_us = 100000; /* 100 ms por etapa de criacao */
    f.rollback_consume_us = 50000;
    CHECK(run_start(seam, f.make_ports(), k_max_budget_ms) == start_outcome::started);
    CHECK(f.hosted_ms.size() == 1);
    CHECK(f.hosted_ms.at(0) < k_max_budget_ms); /* cobra as portas anteriores */
    CHECK(seam.current_phase() == phase::running);

    lifecycle fail_seam;
    fake g;
    g.consume_us = 1000000;
    g.rollback_consume_us = 50000;
    g.event_loop = init_result::error; /* 8 etapas ~ 8 s consumidos */
    CHECK(run_start(fail_seam, g.make_ports(), k_max_budget_ms) == start_outcome::timeout);
    CHECK(g.join_event_ms.size() == 1 && g.join_net_ms.size() == 1);
    CHECK(g.join_event_ms.at(0) < k_max_budget_ms);
    CHECK(g.join_net_ms.at(0) <= g.join_event_ms.at(0));
    CHECK(g.timers_ms.empty()); /* saldo esgotado antes de qualquer cleanup */
    CHECK(fail_seam.current_phase() == phase::quarantined);
    CHECK(fail_seam.current_pending() == pending::cleanup_pending);
    CHECK(!g.released && !g.cleared && !g.coordinated);
    CHECK(g.publish_calls == 0);
}

/* START-03: relogio regressivo => saldo 0, falha fechada e quarentena. */
void test_regressive_clock_fails_closed() {
    lifecycle seam;
    fake f;
    start_ports p = f.make_ports();
    p.now_us = [](void *ctx) -> std::uint64_t {
        auto *self_ = fake::self(ctx);
        self_->now_us -= 5000000;
        return self_->now_us;
    };
    CHECK(run_start(seam, p, k_max_budget_ms) == start_outcome::timeout);
    CHECK(f.order.size() == 3); /* startable? nao: joins antes */
    CHECK(f.order[0] == "invalidate");
    CHECK(seam.current_phase() != phase::running);
    CHECK(f.publish_calls == 0);
}

/* START-16/P-S2-2: `hosted_prepare` recebe o saldo e o settle sem saldo falha
 * fechado ANTES da espera: timeout + retencao + quarentena (sem teardown). */
void test_hosted_settle_is_budgeted_and_retains() {
    lifecycle seam;
    fake f;
    f.hosted = hosted_result::timeout;
    CHECK(run_start(seam, f.make_ports(), 300) == start_outcome::timeout);
    CHECK(!f.hosted_ms.empty() && f.hosted_ms.at(0) == 300);
    CHECK(f.order.size() >= 2 && f.order.back() == "join_net");
    /* O saldo chega IGUAL ao join (budget 300 sem tempo consumido): um valor
     * fixo (ex.: 1000) ou um budget renovado falham aqui. */
    CHECK(f.join_event_ms.size() == 1 && f.join_event_ms.at(0) == 300);
    CHECK(f.join_net_ms.size() == 1 && f.join_net_ms.at(0) == 300);
    CHECK(seam.current_phase() == phase::quarantined);
    CHECK(seam.current_pending() == pending::cleanup_pending);
    CHECK(!f.released && !f.cleared && !f.coordinated);
    for (const auto &name : f.order) {
        CHECK(name != "wipe_sensitive");
        CHECK(name != "stop_radio");
    }
    CHECK(f.publish_calls == 0);
    /* Retry sai pela quarentena tipada e conclui pelo seam apos o cleanup. */
    CHECK(seam.begin_stop(3000000, 800) == cyberdeck_wifi_lifecycle::stop_begin::retry_cleanup);
    CHECK(seam.current_phase() == phase::stopping);
    CHECK(seam.on_cleanup_complete());
    CHECK(seam.finish_stop());
    CHECK(seam.current_phase() == phase::stopped);
    /* Uso invalido do cleanup e no-op fail-closed. */
    CHECK(!seam.on_cleanup_complete());
}

/* START-03/START-10: os joins do rollback recebem o SALDO RESTANTE da MESMA
 * deadline (nem 1000 fixo, nem um orcamento renovado).  Este caso existe porque
 * trocar `remaining()` por uma constante sobrevivia aos demais cenarios. */
void test_rollback_joins_receive_shared_remaining_saldo() {
    lifecycle seam;
    fake f;
    f.consume_us = 100000; /* 100 ms por etapa observada */
    f.hosted = hosted_result::timeout;
    CHECK(run_start(seam, f.make_ports(), k_max_budget_ms) == start_outcome::timeout);
    CHECK(f.hosted_ms.size() == 1);
    CHECK(f.join_event_ms.size() == 1 && f.join_net_ms.size() == 1);
    const std::uint32_t settle_saldo = f.hosted_ms.at(0);
    CHECK(settle_saldo > 100); /* guarda contra assercao vacuosa */
    const std::uint32_t after_settle = settle_saldo - 100;
    CHECK(f.join_event_ms.at(0) == after_settle);
    CHECK(f.join_net_ms.at(0) == after_settle);
    CHECK(f.join_event_ms.at(0) != 1000);
    CHECK(f.join_event_ms.at(0) != k_max_budget_ms);
    CHECK(seam.current_phase() == phase::quarantined);
    CHECK(seam.current_pending() == pending::cleanup_pending);
    CHECK(!f.released && !f.cleared && !f.coordinated);
    CHECK(f.publish_calls == 0);
}

/* START-04: `xQueueReset` OBSERVADO antes do resume; falha aborta sem
 * resume/notify/OK e o teardown confirmado devolve a fase para stopped. */
void test_queue_reset_failure_aborts_before_resume() {
    lifecycle seam;
    fake f;
    f.discard = discard_result::error;
    CHECK(run_start(seam, f.make_ports(), k_max_budget_ms) == start_outcome::invalid_state);
    bool discarded = false;
    bool resumed = false;
    for (const auto &name : f.order) {
        CHECK(name != "resume_admission");
        CHECK(name != "publish_state");
        if (name == "discard_snapshot")
            discarded = true;
        if (name == "resume_admission")
            resumed = true;
    }
    CHECK(discarded && !resumed);
    CHECK(f.publish_calls == 0);
    CHECK(seam.current_phase() == phase::stopped);
    CHECK(!seam.deadline_active());
}

/* START-04/START-05: reset antes do resume; `not_created` e aceito; um unico
 * notify coalescido no sucesso. */
void test_reset_before_resume_and_single_notify() {
    lifecycle seam;
    fake f;
    f.discard = discard_result::not_created;
    CHECK(run_start(seam, f.make_ports(), k_max_budget_ms) == start_outcome::started);
    CHECK(golden(f));
    CHECK(f.publish_calls == 1);
    CHECK(f.order[f.order.size() - 1] == "publish_state");
    CHECK(seam.current_phase() == phase::running);
}

/* START-05/START-08: resume bloqueado => rollback, sem notify/OK. */
void test_resume_blocked_rolls_back() {
    lifecycle seam;
    fake f;
    f.resume = resume_result::blocked;
    CHECK(run_start(seam, f.make_ports(), k_max_budget_ms) == start_outcome::invalid_state);
    CHECK(f.publish_calls == 0);
    CHECK(seam.current_phase() == phase::stopped);
    /* Primeiro start (nunca quiesced) nao exige resume_dispatch. */
    lifecycle first;
    fake g;
    g.resume = resume_result::already_open;
    CHECK(run_start(first, g.make_ports(), k_max_budget_ms) == start_outcome::started);
    CHECK(g.publish_calls == 1);
}

/* START-06/START-11/START-12: join do rollback nao provado => timeout, retem
 * tudo e publica `worker_join_pending` ANTES da quarentena (sem teardown). */
void test_rollback_join_failure_retains_with_proven_pending() {
    lifecycle seam;
    fake f;
    f.wifi = init_result::error;
    f.join_event = join_result::retained;
    CHECK(run_start(seam, f.make_ports(), k_max_budget_ms) == start_outcome::timeout);
    CHECK(seam.current_phase() == phase::quarantined);
    CHECK(seam.current_pending() == pending::worker_join_pending);
    CHECK(!f.released && !f.cleared && !f.coordinated);
    for (const auto &name : f.order) {
        CHECK(name != "wipe_sensitive");
        CHECK(name != "stop_radio");
    }
    CHECK(f.join_net_ms.empty()); /* net so depois do evento provado */
    CHECK(seam.begin_stop(2000000, 500) == cyberdeck_wifi_lifecycle::stop_begin::retry_join);

    lifecycle timed;
    fake t;
    t.hosted = hosted_result::timeout;
    t.join_net = join_result::retained;
    CHECK(run_start(timed, t.make_ports(), 300) == start_outcome::timeout);
    CHECK(timed.current_pending() == pending::worker_join_pending);
    CHECK(timed.current_phase() == phase::quarantined);
}

/* START-13/START-14/START-15: wipe/timers/teardown nao confirmados retem tudo e
 * quarentenam com `cleanup_pending` (nunca `stopped`, nunca release/clear). */
void test_rollback_unconfirmed_cleanup_quarantines() {
    struct scenario {
        const char *name;
        void (*apply)(fake &);
    };
    const scenario scenarios[] = {
        {"wipe", [](fake &f) { f.wipe = wipe_result::retained; }},
        {"timers", [](fake &f) { f.timers_delete = timers_result::retained; }},
        {"unregister", [](fake &f) { f.unregister = step::error; }},
        {"stop_radio", [](fake &f) { f.stop_radio = step::error; }},
        {"deinit", [](fake &f) { f.deinit_radio = step::error; }},
        {"netif", [](fake &f) { f.destroy_netif = step::error; }},
        {"event_loop", [](fake &f) { f.delete_event_loop = step::error; }},
        {"radio_power", [](fake &f) { f.radio_power = step::error; }},
    };
    for (const auto &item : scenarios) {
        lifecycle seam;
        fake f;
        f.wifi = init_result::error; /* falha de start => rollback observado */
        item.apply(f);
        const start_outcome result = run_start(seam, f.make_ports(), k_max_budget_ms);
        CHECK(result == (item.name == std::string("wipe") || item.name == std::string("timers")
                             ? start_outcome::timeout
                             : start_outcome::invalid_state));
        CHECK(seam.current_phase() == phase::quarantined);
        CHECK(seam.current_pending() == pending::cleanup_pending);
        CHECK(!f.released && !f.cleared && !f.coordinated);
        CHECK(f.publish_calls == 0);
    }
    /* Saldo esgotado antes do delete de timers: nao chama a porta. */
    lifecycle tight;
    fake g;
    g.wifi = init_result::error;
    g.consume_us = k_max_budget_ms * 1000; /* consome tudo antes do rollback */
    CHECK(run_start(tight, g.make_ports(), k_max_budget_ms) == start_outcome::timeout);
    CHECK(g.timers_ms.empty());
    CHECK(tight.current_pending() == pending::cleanup_pending);
}

/* START-13: `benign_absent` comprovado permite o rollback concluir em stopped. */
void test_benign_absent_rollback_completes() {
    lifecycle seam;
    fake f;
    f.wifi = init_result::error;
    f.unregister = step::benign_absent;
    f.stop_radio = step::benign_absent;
    f.deinit_radio = step::benign_absent;
    f.destroy_netif = step::benign_absent;
    f.delete_event_loop = step::benign_absent;
    f.radio_power = step::benign_absent;
    f.wipe = wipe_result::not_created;
    CHECK(run_start(seam, f.make_ports(), k_max_budget_ms) == start_outcome::invalid_state);
    CHECK(rollback_golden(f));
    CHECK(seam.current_phase() == phase::stopped);
    CHECK(seam.current_pending() == pending::none);
    /* Rollback concluido permite um novo start (sem auto-retry interno). */
    fake again;
    CHECK(run_start(seam, again.make_ports(), k_max_budget_ms) == start_outcome::started);
    CHECK(golden(again));
}

/* START-17/START-18/START-19/START-20: recusa cedo, ordem de criacao e falha
 * do radio/net worker com rollback observado. */
void test_creation_failures_roll_back_without_running() {
    struct scenario {
        const char *name;
        void (*apply)(fake &);
    };
    const scenario scenarios[] = {
        {"startable", [](fake &f) { f.can_start = false; }},
        {"primitives", [](fake &f) { f.primitives = create_result::error; }},
        {"queues", [](fake &f) { f.queues = create_result::error; }},
        {"coordinator", [](fake &f) { f.coordinator = init_result::error; }},
        {"netif_stack", [](fake &f) { f.netif_stack = init_result::error; }},
        {"event_loop", [](fake &f) { f.event_loop = init_result::error; }},
        {"netif", [](fake &f) { f.netif = init_result::error; }},
        {"wifi", [](fake &f) { f.wifi = init_result::error; }},
        {"mode", [](fake &f) { f.mode = init_result::error; }},
        {"handlers", [](fake &f) { f.handlers = init_result::error; }},
        {"timers", [](fake &f) { f.timers = create_result::error; }},
        {"event_worker", [](fake &f) { f.event_worker = worker_result::error; }},
        {"event_worker_exists", [](fake &f) { f.event_worker = worker_result::exists; }},
        {"radio", [](fake &f) { f.radio = init_result::error; }},
        {"scan_timer", [](fake &f) { f.scan_timer = init_result::error; }},
        {"net_worker", [](fake &f) { f.net_worker = worker_result::error; }},
        {"net_worker_exists", [](fake &f) { f.net_worker = worker_result::exists; }},
    };
    for (const auto &item : scenarios) {
        lifecycle seam;
        fake f;
        item.apply(f);
        const start_outcome result = run_start(seam, f.make_ports(), k_max_budget_ms);
        CHECK(result == start_outcome::invalid_state);
        CHECK(seam.current_phase() != phase::running);
        CHECK(f.publish_calls == 0);
        bool resumed = false;
        for (const auto &name : f.order)
            if (name == "resume_admission")
                resumed = true;
        CHECK(!resumed);
    }
    /* Radio falho: os timers ja existem e o rollback roda com a fase proveda. */
    lifecycle radio_seam;
    fake radio_fake;
    radio_fake.radio = init_result::error;
    CHECK(run_start(radio_seam, radio_fake.make_ports(), k_max_budget_ms) == start_outcome::invalid_state);
    bool deleted = false;
    for (const auto &name : radio_fake.order)
        if (name == "delete_timers")
            deleted = true;
    CHECK(deleted);
    CHECK(radio_seam.current_phase() == phase::stopped);
}

/* START-21/START-25: nunca `running` em falha; o rollback limpa estado com os
 * joins provados e publica a fase apenas pelo seam. */
void test_failure_never_publishes_running() {
    lifecycle seam;
    fake f;
    f.net_worker = worker_result::error;
    CHECK(run_start(seam, f.make_ports(), k_max_budget_ms) == start_outcome::invalid_state);
    CHECK(seam.current_phase() != phase::running);
    CHECK(f.cleared && f.released && f.coordinated);
    CHECK(f.publish_calls == 0);
    CHECK(!seam.take_publish_after_resume());
    CHECK(seam.current_phase() == phase::stopped);
}

/* START-26: porta nula => invalid_state SEM tocar o seam nem o dono. */
void test_missing_port_fails_closed_without_touching_seam() {
    lifecycle seam;
    fake f;
    start_ports p = f.make_ports();
    p.publish_state = nullptr;
    CHECK(run_start(seam, p, k_max_budget_ms) == start_outcome::invalid_state);
    CHECK(f.enter_calls == 0);
    CHECK(!f.left);
    CHECK(f.order.empty());
    CHECK(seam.current_phase() == phase::stopped);
    CHECK(!seam.deadline_active());
}

/* Dono unico sempre liberado, inclusive em timeout e erro de rollback. */
void test_owner_flag_released_on_every_path() {
    lifecycle ok_seam;
    fake ok_fake;
    CHECK(run_start(ok_seam, ok_fake.make_ports(), k_max_budget_ms) == start_outcome::started);
    CHECK(ok_fake.left);
    lifecycle timed;
    fake timed_fake;
    timed_fake.hosted = hosted_result::timeout;
    CHECK(run_start(timed, timed_fake.make_ports(), 400) == start_outcome::timeout);
    CHECK(timed_fake.left);
    lifecycle err;
    fake err_fake;
    err_fake.wifi = init_result::error;
    CHECK(run_start(err, err_fake.make_ports(), k_max_budget_ms) == start_outcome::invalid_state);
    CHECK(err_fake.left);
}

} // namespace

int main() {
    test_already_running_and_single_flight();
    test_entry_phases_are_refused_without_ports();
    test_budget_zero_and_clamp();
    test_remaining_budget_is_shared_with_rollback();
    test_regressive_clock_fails_closed();
    test_hosted_settle_is_budgeted_and_retains();
    test_rollback_joins_receive_shared_remaining_saldo();
    test_queue_reset_failure_aborts_before_resume();
    test_reset_before_resume_and_single_notify();
    test_resume_blocked_rolls_back();
    test_rollback_join_failure_retains_with_proven_pending();
    test_rollback_unconfirmed_cleanup_quarantines();
    test_benign_absent_rollback_completes();
    test_creation_failures_roll_back_without_running();
    test_failure_never_publishes_running();
    test_missing_port_fails_closed_without_touching_seam();
    test_owner_flag_released_on_every_path();
    std::printf("%s: wifi start runner (%d checks, %d failures)\n", failures == 0 ? "PASS" : "FAIL", checks, failures);
    return failures == 0 ? 0 : 1;
}
