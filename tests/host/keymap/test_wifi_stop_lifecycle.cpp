#include "apps/wifi/cyberdeck_wifi_stop_lifecycle.h"

#include <cstdint>
#include <cstdio>

using cyberdeck_wifi_lifecycle::join_step;
using cyberdeck_wifi_lifecycle::lifecycle;
using cyberdeck_wifi_lifecycle::pending;
using cyberdeck_wifi_lifecycle::phase;
using cyberdeck_wifi_lifecycle::quiesce_step;
using cyberdeck_wifi_lifecycle::resume_step;
using cyberdeck_wifi_lifecycle::rollback_join_step;
using cyberdeck_wifi_lifecycle::scan_step;
using cyberdeck_wifi_lifecycle::start_begin;
using cyberdeck_wifi_lifecycle::stop_begin;

namespace {

int failures = 0;
int checks = 0;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

constexpr std::uint64_t kT0 = 1000000; /* 1 s em us, arbitrario */

/* Entra em running via start+resume (estado normal). */
void to_running(lifecycle &seam) {
    (void)seam.begin_start();
    (void)seam.on_resume(true);
    (void)seam.take_discard_before_resume();
    (void)seam.take_publish_after_resume();
}

void test_begin_stop_paths() {
    lifecycle seam;
    CHECK(seam.current_phase() == phase::stopped);
    CHECK(seam.begin_stop(kT0, 100) == stop_begin::already_stopped);
    CHECK(seam.current_phase() == phase::stopped);
    CHECK(seam.remaining_ms(kT0) == 0);

    to_running(seam);
    CHECK(seam.current_phase() == phase::running);
    CHECK(seam.begin_stop(kT0, 1000) == stop_begin::start);
    CHECK(seam.current_phase() == phase::stopping);
    CHECK(seam.current_pending() == pending::worker_join_pending);
    CHECK(seam.remaining_ms(kT0) == 1000);
    CHECK(seam.remaining_ms(kT0 + 400000) == 600);
    CHECK(seam.remaining_ms(kT0 + 1000000) == 0); /* expirou */
    CHECK(seam.remaining_ms(kT0 + 2000000) == 0);
    CHECK(seam.remaining_ms(kT0 - 1) == 0); /* relogio regressivo */
    /* Progresso NAO renova o deadline. */
    CHECK(seam.on_join(true) == join_step::do_quiesce);
    CHECK(seam.current_pending() == pending::listener_quiesce_pending);
    CHECK(seam.remaining_ms(kT0 + 400000) == 600);

    /* stop em starting/stopping e invalido e nao muda a fase. */
    lifecycle starting;
    (void)starting.begin_start();
    CHECK(starting.current_phase() == phase::starting);
    CHECK(starting.begin_stop(kT0, 10) == stop_begin::invalid);
    CHECK(starting.current_phase() == phase::starting);
}

void test_quarantine_and_retry_phases() {
    /* Falha do join: worker_join_pending publicado ANTES de quarantined. */
    lifecycle seam;
    to_running(seam);
    CHECK(seam.begin_stop(kT0, 1000) == stop_begin::start);
    CHECK(seam.on_join(false) == join_step::retain_worker_join);
    CHECK(seam.current_phase() == phase::quarantined);
    CHECK(seam.current_pending() == pending::worker_join_pending);
    CHECK(!seam.deadline_active());

    /* Retry com deadline NOVO e somente a fase provada. */
    CHECK(seam.begin_stop(kT0 + 5000000, 200) == stop_begin::retry_join);
    CHECK(seam.current_phase() == phase::stopping);
    CHECK(seam.remaining_ms(kT0 + 5000000) == 200);
    CHECK(seam.on_join(true) == join_step::do_quiesce);
    CHECK(seam.begin_stop(kT0, 10) == stop_begin::invalid); /* parado em stopping */

    /* Falha do quiesce. */
    CHECK(seam.on_quiesce(false) == quiesce_step::retain_listener_quiesce);
    CHECK(seam.current_phase() == phase::quarantined);
    CHECK(seam.current_pending() == pending::listener_quiesce_pending);
    CHECK(seam.begin_stop(kT0, 50) == stop_begin::retry_quiesce);
    CHECK(seam.current_phase() == phase::stopping);

    /* Quarentena sem fase provada nao retoma. */
    lifecycle orphan;
    to_running(orphan);
    (void)orphan.begin_stop(kT0, 10);
    (void)orphan.on_join(false);
    (void)orphan.on_quiesce(true); /* pending != listener: falha fechada, sem finalize */
    CHECK(orphan.current_pending() == pending::worker_join_pending);
    CHECK(orphan.current_phase() == phase::quarantined);
}

void test_finish_stop_requires_ack_and_no_scan_retain() {
    lifecycle seam;
    to_running(seam);
    (void)seam.begin_stop(kT0, 1000);
    CHECK(!seam.finish_stop()); /* fase pendente ainda */
    CHECK(seam.current_phase() == phase::stopping);
    (void)seam.on_join(true);
    CHECK(!seam.finish_stop()); /* quiesce ainda nao ACK */
    CHECK(seam.current_phase() == phase::stopping);
    CHECK(seam.on_quiesce(true) == quiesce_step::finalize);
    CHECK(seam.current_pending() == pending::none);
    CHECK(seam.finish_stop());
    CHECK(seam.current_phase() == phase::stopped);
    CHECK(!seam.deadline_active());
    CHECK(seam.remaining_ms(kT0) == 0);
    /* finish_stop idempotente: segunda chamada falha (nao esta em stopping). */
    CHECK(!seam.finish_stop());
}

void test_start_resume_rollback_and_obligations() {
    lifecycle seam;
    CHECK(seam.begin_start() == start_begin::start);
    CHECK(seam.current_phase() == phase::starting);
    CHECK(seam.take_discard_before_resume());
    CHECK(!seam.take_discard_before_resume());         /* uma vez */
    CHECK(seam.begin_start() == start_begin::invalid); /* starting nao reinicia */
    CHECK(seam.on_resume(true) == resume_step::running);
    CHECK(seam.current_phase() == phase::running);
    CHECK(seam.take_publish_after_resume());
    CHECK(!seam.take_publish_after_resume());
    CHECK(seam.begin_start() == start_begin::already_running);
    CHECK(seam.generation() == 1);

    /* Resume falho: rollback, nunca running/publicacao. */
    lifecycle failed;
    CHECK(failed.begin_start() == start_begin::start);
    (void)failed.take_discard_before_resume();
    CHECK(failed.on_resume(false) == resume_step::rollback);
    CHECK(failed.current_phase() == phase::starting);
    CHECK(!failed.take_publish_after_resume());
    CHECK(failed.on_rollback_join(false) == rollback_join_step::quarantine_join);
    CHECK(failed.current_phase() == phase::quarantined);
    CHECK(failed.current_pending() == pending::worker_join_pending);

    /* Rollback que junta: volta a stopped (e permite novo start). */
    lifecycle rolled;
    CHECK(rolled.begin_start() == start_begin::start);
    CHECK(rolled.on_rollback_join(true) == rollback_join_step::cleanup);
    CHECK(rolled.current_phase() == phase::stopped);
    CHECK(rolled.current_pending() == pending::none);
    CHECK(rolled.begin_start() == start_begin::start);
    CHECK(rolled.generation() == 2);
}

void test_scan_lock_retention_blocks_stopped_and_start() {
    lifecycle seam;
    to_running(seam);
    CHECK(seam.begin_stop(kT0, 1000) == stop_begin::start);
    CHECK(seam.on_scan_lock(false) == scan_step::retain_scan);
    CHECK(seam.scan_retained());
    CHECK(seam.current_phase() == phase::quarantined);
    CHECK(!seam.finish_stop()); /* nunca stopped com scan retido */
    CHECK(seam.current_phase() != phase::stopped);

    /* Retry: junto + quiesce ACK, mas o scan ainda esta retido. */
    CHECK(seam.begin_stop(kT0, 1000) == stop_begin::retry_join);
    CHECK(seam.on_join(true) == join_step::do_quiesce);
    CHECK(seam.on_quiesce(true) == quiesce_step::finalize);
    CHECK(!seam.finish_stop());
    CHECK(seam.current_phase() == phase::stopping);

    /* Lock disponivel limpa a retencao e libera o finished. */
    CHECK(seam.on_scan_lock(true) == scan_step::cancelled);
    CHECK(!seam.scan_retained());
    CHECK(seam.finish_stop());
    CHECK(seam.current_phase() == phase::stopped);

    /* Novo start apos stop ok; scan retido impede start de stopped. */
    CHECK(seam.begin_start() == start_begin::start);
    lifecycle blocked;
    (void)blocked.begin_start();
    (void)blocked.on_resume(true);
    (void)blocked.take_publish_after_resume();
    (void)blocked.begin_stop(kT0, 100);
    (void)blocked.on_quiesce(true);
    CHECK(blocked.on_scan_lock(false) == scan_step::retain_scan);
    (void)blocked.on_rollback_join(true); /* stopped externo */
    CHECK(blocked.current_phase() == phase::stopped);
    CHECK(blocked.begin_start() == start_begin::invalid);
}

void test_scan_retain_after_join_keeps_listener_phase() {
    lifecycle seam;
    to_running(seam);
    CHECK(seam.begin_stop(kT0, 1000) == stop_begin::start);
    CHECK(seam.on_join(true) == join_step::do_quiesce);
    CHECK(seam.on_scan_lock(false) == scan_step::retain_scan);
    CHECK(seam.current_phase() == phase::quarantined);
    CHECK(seam.current_pending() == pending::listener_quiesce_pending);
    CHECK(!seam.finish_stop());
    CHECK(seam.begin_stop(kT0 + 1, 1000) == stop_begin::retry_quiesce);
    CHECK(seam.on_scan_lock(true) == scan_step::cancelled);
    CHECK(seam.on_quiesce(true) == quiesce_step::finalize);
    CHECK(seam.finish_stop());
}

void test_scan_retain_after_quiesce_keeps_retry_phase() {
    lifecycle seam;
    to_running(seam);
    CHECK(seam.begin_stop(kT0, 1000) == stop_begin::start);
    CHECK(seam.on_join(true) == join_step::do_quiesce);
    CHECK(seam.on_quiesce(true) == quiesce_step::finalize); /* pending none */
    CHECK(seam.on_scan_lock(false) == scan_step::retain_scan);
    CHECK(seam.scan_retained());
    CHECK(seam.current_phase() != phase::stopped);
    /* Contract: quarantine must keep a PROVEN phase for retry.  After the
     * quiesce ACK there is still a scan-retention reason, so pending=none is
     * not a safe terminal; a bounded stop must be able to retry the scan. */
    CHECK(seam.current_pending() != pending::none);
    CHECK(seam.begin_stop(kT0 + 1, 1000) != stop_begin::invalid);
}

void test_deadline_rounding_and_overflow() {
    lifecycle seam;
    to_running(seam);
    CHECK(seam.begin_stop(kT0, 1000) == stop_begin::start);
    CHECK(seam.remaining_ms(kT0 + 999000) == 1);  /* 1 ms restante, arredonda 1 */
    CHECK(seam.remaining_ms(kT0 + 1000000) == 0); /* deadline exato */
    lifecycle edge;
    to_running(edge);
    CHECK(edge.begin_stop(UINT64_MAX - 1000, 1000) == stop_begin::start);
    CHECK(edge.remaining_ms(UINT64_MAX - 1) == 1);
    CHECK(edge.remaining_ms(UINT64_MAX) == 0);
}

void test_scan_lock_failure_after_quiesce_keeps_retryable_phase() {
    /* NEG-WIFI-SEAM-08: falha do scan DEPOIS do quiesce ACK nao pode deixar
     * quarantena com pending=none (retry impossivel). */
    lifecycle seam;
    to_running(seam);
    CHECK(seam.begin_stop(kT0, 1000) == stop_begin::start);
    CHECK(seam.on_join(true) == join_step::do_quiesce);
    CHECK(seam.on_quiesce(true) == quiesce_step::finalize);
    CHECK(seam.current_pending() == pending::none);
    CHECK(seam.on_scan_lock(false) == scan_step::retain_scan);
    CHECK(seam.current_phase() == phase::quarantined);
    CHECK(seam.current_pending() == pending::listener_quiesce_pending); /* retomavel */
    CHECK(!seam.finish_stop());                                         /* sem stopped falso */

    CHECK(seam.begin_stop(kT0 + 100, 500) == stop_begin::retry_quiesce); /* deadline novo */
    CHECK(seam.current_phase() == phase::stopping);
    CHECK(seam.on_scan_lock(true) == scan_step::cancelled); /* recheck limpa a retencao */
    CHECK(!seam.scan_retained());
    CHECK(seam.on_quiesce(true) == quiesce_step::finalize); /* quiesce idempotente */
    CHECK(seam.finish_stop());
    CHECK(seam.current_phase() == phase::stopped);
}

void test_scan_lock_failure_before_join_keeps_worker_join_proof() {
    lifecycle seam;
    to_running(seam);
    CHECK(seam.begin_stop(kT0, 1000) == stop_begin::start);
    CHECK(seam.on_scan_lock(false) == scan_step::retain_scan);
    CHECK(seam.current_phase() == phase::quarantined);
    CHECK(seam.current_pending() == pending::worker_join_pending);    /* join nao provado */
    CHECK(seam.begin_stop(kT0 + 100, 500) == stop_begin::retry_join); /* join NAO e pulado */
    CHECK(seam.on_scan_lock(true) == scan_step::cancelled);
    CHECK(seam.on_join(true) == join_step::do_quiesce);
    CHECK(seam.on_quiesce(true) == quiesce_step::finalize);
    CHECK(seam.finish_stop());

    /* Falha entre join provado e quiesce: tambem retomavel. */
    lifecycle mid;
    to_running(mid);
    CHECK(mid.begin_stop(kT0, 1000) == stop_begin::start);
    CHECK(mid.on_join(true) == join_step::do_quiesce);
    CHECK(mid.current_pending() == pending::listener_quiesce_pending);
    CHECK(mid.on_scan_lock(false) == scan_step::retain_scan);
    CHECK(mid.current_phase() == phase::quarantined);
    CHECK(mid.current_pending() == pending::listener_quiesce_pending);
    CHECK(mid.begin_stop(kT0, 100) == stop_begin::retry_quiesce);
}

void test_deadline_clamp_and_zero_budget() {
    lifecycle seam;
    to_running(seam);
    CHECK(seam.begin_stop(kT0, 0) == stop_begin::start);
    CHECK(seam.remaining_ms(kT0) == 0); /* saldo zero nunca espera */
    CHECK(seam.current_phase() == phase::stopping);

    lifecycle big;
    to_running(big);
    CHECK(big.begin_stop(kT0, UINT32_MAX) == stop_begin::start);
    CHECK(big.remaining_ms(kT0) == 600000u); /* teto defensivo, sem overflow */
    CHECK(big.remaining_ms(UINT64_MAX) == 0);
}

/* Tester 19:46: o flag de retry NAO pode furar a recusa do `finish_stop`.
 * (Mutacao sobrevivente sem este caso: com `retryable_` true, `finish_stop`
 * aceitava pending != none e publicava `stopped` falso.) */
void test_abort_flag_cannot_bypass_finish_refusal() {
    lifecycle worker_pending;
    to_running(worker_pending);
    CHECK(worker_pending.begin_stop(kT0, 1000) == stop_begin::start);
    CHECK(worker_pending.current_pending() == pending::worker_join_pending);
    CHECK(worker_pending.mark_stop_aborted());
    CHECK(!worker_pending.finish_stop()); /* pending != none: nunca stopped */
    CHECK(worker_pending.current_phase() == phase::stopping);
    CHECK(worker_pending.current_pending() == pending::worker_join_pending);

    lifecycle listener_pending;
    to_running(listener_pending);
    CHECK(listener_pending.begin_stop(kT0, 1000) == stop_begin::start);
    CHECK(listener_pending.on_join(true) == join_step::do_quiesce);
    CHECK(listener_pending.current_pending() == pending::listener_quiesce_pending);
    CHECK(listener_pending.mark_stop_aborted());
    CHECK(!listener_pending.finish_stop());
    CHECK(listener_pending.current_pending() == pending::listener_quiesce_pending);

    /* Scan retido tambem bloqueia, mesmo apos um abort (a fase vira quarantined
     * e o flag nao pode reabrir a publicacao de `stopped`). */
    lifecycle scan_retained;
    to_running(scan_retained);
    CHECK(scan_retained.begin_stop(kT0, 1000) == stop_begin::start);
    (void)scan_retained.mark_stop_aborted();
    CHECK(scan_retained.on_scan_lock(false) == scan_step::retain_scan);
    CHECK(scan_retained.current_phase() == phase::quarantined);
    CHECK(!scan_retained.finish_stop());
}

} // namespace

int main() {
    test_begin_stop_paths();
    test_quarantine_and_retry_phases();
    test_finish_stop_requires_ack_and_no_scan_retain();
    test_start_resume_rollback_and_obligations();
    test_scan_lock_retention_blocks_stopped_and_start();
    test_scan_lock_failure_after_quiesce_keeps_retryable_phase();
    test_scan_lock_failure_before_join_keeps_worker_join_proof();
    test_scan_retain_after_join_keeps_listener_phase();
    test_scan_retain_after_quiesce_keeps_retry_phase();
    test_deadline_rounding_and_overflow();
    test_deadline_clamp_and_zero_budget();
    test_abort_flag_cannot_bypass_finish_refusal();
    std::printf("%s: wifi stop lifecycle seam (%d checks, %d failures)\n", failures == 0 ? "PASS" : "FAIL", checks,
                failures);
    return failures == 0 ? 0 : 1;
}
