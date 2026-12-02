#include "platform/storage/cyberdeck_sd_io_coordinator.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using cyberdeck_sd_io::access;
using cyberdeck_sd_io::coordinator;
using cyberdeck_sd_io::drain_result;
using cyberdeck_sd_io::gate_state;

namespace {
int failures = 0;
#define CHECK(condition) do { if (!(condition)) { ++failures; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); } } while (false)

static_assert(!std::is_copy_constructible_v<cyberdeck_sd_io::lease>);
static_assert(!std::is_copy_assignable_v<cyberdeck_sd_io::lease>);
static_assert(std::is_move_constructible_v<cyberdeck_sd_io::lease>);
static_assert(std::is_move_assignable_v<cyberdeck_sd_io::lease>);
static_assert(!std::is_copy_constructible_v<cyberdeck_sd_io::portal_grant>);
static_assert(!std::is_copy_assignable_v<cyberdeck_sd_io::portal_grant>);
static_assert(std::is_move_constructible_v<cyberdeck_sd_io::portal_grant>);
static_assert(!std::is_copy_constructible_v<cyberdeck_sd_io::portal_operation>);
static_assert(!std::is_copy_assignable_v<cyberdeck_sd_io::portal_operation>);
/* NEG-PORTAL-GRANT-02: the handle exposes no owner/generation/token and no
 * integer or coordinator-pointer conversion; the identity probe returns only a
 * bool. */
static_assert(!std::is_convertible_v<cyberdeck_sd_io::portal_grant, std::uint64_t>);
static_assert(!std::is_convertible_v<cyberdeck_sd_io::portal_grant, const cyberdeck_sd_io::coordinator *>);
static_assert(std::is_same_v<decltype(cyberdeck_sd_io::portal_grant_authorized(
                                 std::declval<const cyberdeck_sd_io::portal_grant &>())),
                             bool>);

void test_portal_grant_requires_closed_drained_mount_and_revokes_before_drain()
{
    coordinator gate;
    cyberdeck_sd_io::portal_grant grant;
    CHECK(gate.issue_portal_grant(1, 7, true, grant) == cyberdeck_sd_io::portal_grant_status::not_owner);
    const auto owner = gate.begin_close();
    auto ordinary = gate.acquire(access::read);
    CHECK(!ordinary);
    CHECK(gate.issue_portal_grant(owner, 7, true, grant) == cyberdeck_sd_io::portal_grant_status::not_drained);
    CHECK(gate.drain(owner, std::chrono::steady_clock::now()) == drain_result::drained);
    CHECK(gate.issue_portal_grant(owner, 7, false, grant) == cyberdeck_sd_io::portal_grant_status::mount_unavailable);
    CHECK(gate.issue_portal_grant(owner, 7, true, grant) == cyberdeck_sd_io::portal_grant_status::ok);
    CHECK(grant);
    cyberdeck_sd_io::portal_grant second;
    CHECK(gate.issue_portal_grant(owner, 8, true, second) == cyberdeck_sd_io::portal_grant_status::already_active);
    auto operation = grant.acquire_operation();
    CHECK(operation);
    std::atomic<drain_result> result{drain_result::not_owner};
    std::thread revoker([&] {
        result.store(grant.revoke_and_drain(std::chrono::steady_clock::now() + 1s));
    });
    while (grant.acquire_operation()) std::this_thread::yield();
    CHECK(!grant.acquire_operation());
    CHECK(result.load() == drain_result::not_owner);
    operation.release();
    revoker.join();
    CHECK(result.load() == drain_result::drained);
    CHECK(!grant);
    CHECK(!gate.reopen(owner));
    CHECK(!gate.acquire(access::read));
    /* F2: revocation is sticky for this activation. */
    cyberdeck_sd_io::portal_grant after_revoke;
    CHECK(gate.issue_portal_grant(owner, 7, true, after_revoke) == cyberdeck_sd_io::portal_grant_status::revoked);
    CHECK(!after_revoke);
    CHECK(!grant.release());
    CHECK(!grant.acquire_operation());
}

void test_reopen_after_portal_requires_revocation_and_allows_next_cycle()
{
    coordinator gate;
    CHECK(gate.normal_access_ready());
    const auto owner = gate.begin_close();
    CHECK(!gate.normal_access_ready());
    CHECK(gate.drain(owner, std::chrono::steady_clock::now()) == drain_result::drained);
    CHECK(!gate.normal_access_ready());
    CHECK(!gate.reopen_after_portal(owner));
    cyberdeck_sd_io::portal_grant grant;
    CHECK(gate.issue_portal_grant(owner, 7, true, grant) == cyberdeck_sd_io::portal_grant_status::ok);
    CHECK(!gate.normal_access_ready());
    CHECK(!gate.reopen_after_portal(owner));
    auto operation = grant.acquire_operation();
    CHECK(operation);
    CHECK(grant.revoke_and_drain(std::chrono::steady_clock::now()) == drain_result::timed_out);
    CHECK(!gate.reopen_after_portal(owner));
    operation.release();
    // The final operation release completes a timed-out revocation itself.
    CHECK(grant.revoke_and_drain(std::chrono::steady_clock::now() + 100ms) == drain_result::drained);
    CHECK(!grant);
    CHECK(!gate.reopen_after_portal(owner + 1));
    CHECK(gate.reopen_after_portal(owner));
    CHECK(gate.state() == gate_state::open);
    CHECK(gate.normal_access_ready());
    const auto second = gate.begin_close();
    CHECK(second != 0 && second != owner);
    CHECK(gate.drain(second, std::chrono::steady_clock::now()) == drain_result::drained);
    cyberdeck_sd_io::portal_grant next;
    CHECK(gate.issue_portal_grant(second, 8, true, next) == cyberdeck_sd_io::portal_grant_status::ok);
    CHECK(next.revoke_and_drain(std::chrono::steady_clock::now() + 100ms) == drain_result::drained);
}

void test_abort_portal_close_reopens_before_any_grant()
{
    coordinator gate;
    // A failed handoff that drained the gate but never granted the portal must
    // not require a reboot: the SD returns to the normal owners.
    const auto owner = gate.begin_close();
    CHECK(owner != 0);
    CHECK(!gate.abort_portal_close(owner));
    CHECK(gate.drain(owner, std::chrono::steady_clock::now()) == drain_result::drained);
    CHECK(!gate.abort_portal_close(owner + 1));
    CHECK(!gate.abort_portal_close(0));
    CHECK(gate.state() == gate_state::closed);
    CHECK(gate.abort_portal_close(owner));
    CHECK(gate.state() == gate_state::open);
    CHECK(gate.normal_access_ready());
    // A live lease after the reopen still works, proving real admission.
    CHECK(gate.acquire(cyberdeck_sd_io::access::read));
}

void test_abort_portal_close_refuses_after_revocation_or_persistence_failure()
{
    coordinator gate;
    const auto owner = gate.begin_close();
    CHECK(gate.drain(owner, std::chrono::steady_clock::now()) == drain_result::drained);
    cyberdeck_sd_io::portal_grant grant;
    CHECK(gate.issue_portal_grant(owner, 7, true, grant) == cyberdeck_sd_io::portal_grant_status::ok);
    CHECK(!gate.abort_portal_close(owner));
    CHECK(grant.revoke_and_drain(std::chrono::steady_clock::now() + 100ms) == drain_result::drained);
    // The revocation is sticky: only reopen_after_portal may reopen.
    CHECK(!gate.abort_portal_close(owner));
    CHECK(gate.reopen_after_portal(owner));

    coordinator failed_gate;
    const auto failed_owner = failed_gate.begin_close();
    CHECK(failed_gate.drain(failed_owner, std::chrono::steady_clock::now()) == drain_result::drained);
    failed_gate.record_persistence_failure();
    CHECK(!failed_gate.abort_portal_close(failed_owner));
    CHECK(failed_gate.state() == gate_state::closed);
}

void test_normal_access_ready_refuses_persistence_failure()
{
    coordinator gate;
    CHECK(gate.normal_access_ready());
    gate.record_persistence_failure();
    CHECK(gate.state() == gate_state::open);
    CHECK(!gate.normal_access_ready());
}

void test_portal_grant_boundaries_and_cardinality()
{
    using cyberdeck_sd_io::portal_grant;
    using cyberdeck_sd_io::portal_grant_status;
    coordinator gate;
    auto ordinary = gate.acquire(access::read);
    CHECK(ordinary);
    const auto owner = gate.begin_close();
    CHECK(owner != 0);
    portal_grant refused;
    CHECK(gate.issue_portal_grant(owner, 5, true, refused) == portal_grant_status::not_drained);
    CHECK(!refused);
    CHECK(gate.active_leases() == 1);
    CHECK(gate.drain(owner, std::chrono::steady_clock::now() + 10ms) == drain_result::timed_out);
    CHECK(gate.issue_portal_grant(owner, 5, true, refused) == portal_grant_status::not_drained);
    CHECK(gate.active_leases() == 1);
    CHECK(gate.state() == gate_state::closing);
    ordinary.release();
    CHECK(gate.drain(owner, std::chrono::steady_clock::now() + 100ms) == drain_result::drained);
    CHECK(gate.issue_portal_grant(owner + 1, 5, true, refused) == portal_grant_status::not_owner);
    CHECK(gate.issue_portal_grant(owner, 0, true, refused) == portal_grant_status::not_owner);
    CHECK(gate.begin_close() == 0);
    CHECK(!gate.reopen(owner));

    std::vector<portal_grant> live;
    portal_grant_status last = portal_grant_status::ok;
    while (last == portal_grant_status::ok) {
        portal_grant candidate;
        last = gate.issue_portal_grant(owner, 5, true, candidate);
        if (last == portal_grant_status::ok)
            live.push_back(std::move(candidate));
        if (live.size() > cyberdeck_sd_io::k_max_live_portal_grants + 1)
            break;
    }
    CHECK(last == portal_grant_status::already_active);
    CHECK(live.size() == cyberdeck_sd_io::k_max_live_portal_grants);
    CHECK(!live.empty());

    portal_grant &first = live.front();
    CHECK(gate.issue_portal_grant(owner, 6, true, first) == portal_grant_status::invalid_state);
    portal_grant moved = std::move(first);
    CHECK(!first);
    CHECK(!first.acquire_operation());
    CHECK(!first.release());
    CHECK(first.revoke_and_drain(std::chrono::steady_clock::now() + 10ms) == drain_result::not_owner);
    CHECK(moved);
    CHECK(moved.acquire_operation());

    for (auto &grant : live)
        grant.release();
    CHECK(moved.release());
    CHECK(!moved);
    CHECK(gate.state() == gate_state::closed);

    portal_grant reissued;
    CHECK(gate.issue_portal_grant(owner, 5, true, reissued) == portal_grant_status::ok);
    CHECK(reissued.revoke_and_drain(std::chrono::steady_clock::now() + 100ms) == drain_result::drained);
    CHECK(!reissued);
    portal_grant after_revoke;
    CHECK(gate.issue_portal_grant(owner, 5, true, after_revoke) == portal_grant_status::revoked);
    CHECK(!after_revoke);
    CHECK(!after_revoke.release());
}

void test_portal_revocation_deadline_and_moved_operation()
{
    coordinator gate;
    const auto owner = gate.begin_close();
    CHECK(owner != 0);
    CHECK(gate.drain(owner, std::chrono::steady_clock::now() + 1s) == drain_result::drained);
    cyberdeck_sd_io::portal_grant grant;
    CHECK(gate.issue_portal_grant(owner, 3, true, grant) == cyberdeck_sd_io::portal_grant_status::ok);
    auto operation = grant.acquire_operation();
    CHECK(operation);
    CHECK(grant.revoke_and_drain(std::chrono::steady_clock::now()) == drain_result::timed_out);
    CHECK(grant);
    CHECK(!grant.acquire_operation());
    cyberdeck_sd_io::portal_operation moved = std::move(operation);
    CHECK(!operation);
    CHECK(static_cast<bool>(moved));
    operation.release();
    operation.release();
    CHECK(grant.revoke_and_drain(std::chrono::steady_clock::now() + 10ms) == drain_result::timed_out);
    moved.release();
    /* The last release retires the generation; a same-token retry may ACK
     * the completed revocation without reopening portal admission. */
    CHECK(grant.revoke_and_drain(std::chrono::steady_clock::now() + 1s) == drain_result::drained);
    CHECK(!grant);
    CHECK(!grant.acquire_operation());
    CHECK(!gate.reopen(owner));
    CHECK(!gate.acquire(access::read));
    cyberdeck_sd_io::portal_grant after_revoke;
    CHECK(gate.issue_portal_grant(owner, 3, true, after_revoke) == cyberdeck_sd_io::portal_grant_status::revoked);
    CHECK(!after_revoke);
}

void test_portal_grant_release_requires_no_live_operation()
{
    coordinator gate;
    const auto owner = gate.begin_close();
    CHECK(owner != 0);
    CHECK(gate.drain(owner, std::chrono::steady_clock::now() + 1s) == drain_result::drained);
    cyberdeck_sd_io::portal_grant grant;
    CHECK(gate.issue_portal_grant(owner, 2, true, grant) == cyberdeck_sd_io::portal_grant_status::ok);
    auto operation = grant.acquire_operation();
    CHECK(operation);
    /* Releasing the grant while an operation is in flight must be refused so a
     * caller cannot retire admission before the operation finishes. */
    CHECK(!grant.release());
    CHECK(grant);
    CHECK(grant.revoke_and_drain(std::chrono::steady_clock::now()) == drain_result::timed_out);
    CHECK(grant);
    operation.release();
    CHECK(!grant.acquire_operation());
    CHECK(!grant.release());
    CHECK(grant.revoke_and_drain(std::chrono::steady_clock::now() + 1s) == drain_result::drained);
    CHECK(!grant);
    CHECK(!gate.acquire(access::read));
    cyberdeck_sd_io::portal_grant after_revoke;
    CHECK(gate.issue_portal_grant(owner, 2, true, after_revoke) == cyberdeck_sd_io::portal_grant_status::revoked);
    CHECK(!after_revoke);
}

void test_portal_grant_pending_revocation_refuses_new_issue()
{
    coordinator gate;
    const auto owner = gate.begin_close();
    CHECK(owner != 0);
    CHECK(gate.drain(owner, std::chrono::steady_clock::now() + 1s) == drain_result::drained);
    cyberdeck_sd_io::portal_grant grant;
    CHECK(gate.issue_portal_grant(owner, 4, true, grant) == cyberdeck_sd_io::portal_grant_status::ok);
    auto operation = grant.acquire_operation();
    CHECK(operation);
    CHECK(grant.revoke_and_drain(std::chrono::steady_clock::now()) == drain_result::timed_out);
    /* While a timed-out revocation still has an operation in flight, admission
     * is closed and a fresh grant request must be refused with the dedicated
     * status instead of already_active. */
    cyberdeck_sd_io::portal_grant refused;
    CHECK(gate.issue_portal_grant(owner, 5, true, refused) == cyberdeck_sd_io::portal_grant_status::revoked);
    CHECK(!refused);
    CHECK(!gate.acquire(access::read));
    operation.release();
    CHECK(!grant.acquire_operation());
    CHECK(grant.revoke_and_drain(std::chrono::steady_clock::now() + 1s) == drain_result::drained);
    CHECK(!grant);
    CHECK(!gate.reopen(owner));
    CHECK(!gate.acquire(access::write));
    /* R2: cleanup does not clear the sticky revocation. */
    cyberdeck_sd_io::portal_grant after_cleanup;
    CHECK(gate.issue_portal_grant(owner, 5, true, after_cleanup) == cyberdeck_sd_io::portal_grant_status::revoked);
    CHECK(!after_cleanup);
    CHECK(!gate.acquire(access::read));
    CHECK(!gate.acquire(access::write));
}

void test_move_assignment_transfers_and_releases_exactly_once()
{
    coordinator gate;
    auto source = gate.acquire(access::read);
    cyberdeck_sd_io::lease empty;
    CHECK(source);
    CHECK(!empty);
    CHECK(gate.active_leases() == 1);

    empty = std::move(source);
    CHECK(!source);
    CHECK(empty);
    CHECK(gate.active_leases() == 1);

    auto replacement = gate.acquire(access::write);
    CHECK(replacement);
    CHECK(gate.active_leases() == 2);
    empty = std::move(replacement);
    CHECK(!replacement);
    CHECK(empty);
    CHECK(gate.active_leases() == 1);

    auto &self = empty;
    empty = std::move(self);
    CHECK(empty);
    CHECK(gate.active_leases() == 1);
    empty.release();
    CHECK(gate.active_leases() == 0);
}

void test_raii_move_and_idempotent_release()
{
    coordinator gate;
    {
        auto original = gate.acquire(access::read);
        CHECK(original);
        CHECK(gate.active_leases() == 1);
        auto moved = std::move(original);
        CHECK(!original);
        CHECK(moved);
        moved.release();
        moved.release();
        CHECK(!moved);
        CHECK(gate.active_leases() == 0);
    }
    auto writer = gate.acquire(access::write);
    CHECK(writer);
    CHECK(gate.active_leases() == 1);
}

void test_close_blocks_admission_and_owner_controls_reopen()
{
    coordinator gate;
    auto lease = gate.acquire(access::write);
    const auto owner = gate.begin_close();
    CHECK(owner != 0);
    CHECK(gate.state() == gate_state::closing);
    CHECK(!gate.acquire(access::read));
    CHECK(gate.drain(owner + 1, std::chrono::steady_clock::now()) == drain_result::not_owner);
    CHECK(!gate.reopen(owner + 1));
    CHECK(gate.reopen(owner));
    CHECK(gate.state() == gate_state::open);
    CHECK(gate.acquire(access::read));
}

void test_drain_deadline_and_timeout_preserve_active_lease()
{
    coordinator gate;
    auto lease = gate.acquire(access::read);
    const auto owner = gate.begin_close();
    const auto started = std::chrono::steady_clock::now();
    CHECK(gate.drain(owner, started + 25ms) == drain_result::timed_out);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(elapsed < 500ms);
    CHECK(gate.state() == gate_state::closing);
    CHECK(gate.active_leases() == 1);
    CHECK(lease);
    CHECK(!gate.acquire(access::write));
    lease.release();
    CHECK(gate.drain(owner, std::chrono::steady_clock::now() + 100ms) == drain_result::drained);
    CHECK(gate.state() == gate_state::closed);
    CHECK(!gate.acquire(access::read));
    CHECK(!gate.reopen(owner));
}

void test_drain_waits_for_release_and_wrong_owner_is_rejected()
{
    coordinator gate;
    auto lease = gate.acquire(access::write);
    const auto owner = gate.begin_close();
    std::atomic<drain_result> result{drain_result::not_owner};
    std::thread waiter([&] { result.store(gate.drain(owner, std::chrono::steady_clock::now() + 1s)); });
    std::this_thread::sleep_for(10ms);
    CHECK(result.load() == drain_result::not_owner);
    CHECK(!gate.reopen(owner + 1));
    lease.release();
    waiter.join();
    CHECK(result.load() == drain_result::drained);
    CHECK(gate.active_leases() == 0);
}

void test_concurrent_read_and_write_leases_account_for_all_users()
{
    coordinator gate;
    auto reader = gate.acquire(access::read);
    auto writer_while_reading = gate.acquire(access::write);
    CHECK(reader);
    CHECK(writer_while_reading);
    CHECK(gate.active_leases() == 2);

    const auto owner = gate.begin_close();
    CHECK(owner != 0);
    CHECK(!gate.acquire(access::read));
    CHECK(!gate.acquire(access::write));

    std::atomic<bool> drain_finished{false};
    std::atomic<drain_result> drain_status{drain_result::not_owner};
    std::thread drain_waiter([&] {
        drain_status.store(gate.drain(owner, std::chrono::steady_clock::now() + 1s));
        drain_finished.store(true);
    });
    std::this_thread::sleep_for(10ms);
    CHECK(!drain_finished.load());
    writer_while_reading.release();
    std::this_thread::sleep_for(10ms);
    CHECK(!drain_finished.load());
    CHECK(gate.active_leases() == 1);
    reader.release();
    drain_waiter.join();
    CHECK(drain_finished.load());
    CHECK(drain_status.load() == drain_result::drained);
    CHECK(gate.active_leases() == 0);
    CHECK(gate.state() == gate_state::closed);

    coordinator concurrent_gate;
    std::atomic<bool> start{false};
    std::atomic<int> acquired{0};
    std::vector<std::thread> workers;
    for (int i = 0; i < 8; ++i) {
        workers.emplace_back([&, i] {
            while (!start.load()) std::this_thread::yield();
            auto lease = concurrent_gate.acquire(i % 2 ? access::write : access::read);
            if (lease) ++acquired;
            std::this_thread::yield();
        });
    }
    start = true;
    for (auto &worker : workers) worker.join();
    CHECK(acquired == 8);
    CHECK(concurrent_gate.active_leases() == 0);
    const auto concurrent_owner = concurrent_gate.begin_close();
    CHECK(concurrent_gate.drain(concurrent_owner, std::chrono::steady_clock::now() + 50ms) == drain_result::drained);
}
}

void test_portal_grant_sticky_revocation_survives_abandon()
{
    coordinator gate;
    const auto owner = gate.begin_close();
    CHECK(owner != 0);
    CHECK(gate.drain(owner, std::chrono::steady_clock::now() + 1s) == drain_result::drained);
    {
        cyberdeck_sd_io::portal_grant dropped;
        CHECK(gate.issue_portal_grant(owner, 11, true, dropped) == cyberdeck_sd_io::portal_grant_status::ok);
        auto operation = dropped.acquire_operation();
        CHECK(operation);
    }
    cyberdeck_sd_io::portal_grant refused;
    CHECK(gate.issue_portal_grant(owner, 11, true, refused) == cyberdeck_sd_io::portal_grant_status::revoked);
    CHECK(!refused);
    gate.record_persistence_failure();
    CHECK(gate.persistence_failed());
    CHECK(gate.issue_portal_grant(owner, 11, true, refused) == cyberdeck_sd_io::portal_grant_status::revoked);
    CHECK(!gate.reopen(owner));
    CHECK(gate.begin_close() == 0);
    CHECK(gate.state() == gate_state::closed);
    CHECK(!gate.acquire(access::read));
}

void test_portal_grant_new_instance_admits_after_old_revoked()
{
    coordinator old_gate;
    const auto owner = old_gate.begin_close();
    CHECK(owner != 0);
    CHECK(old_gate.drain(owner, std::chrono::steady_clock::now() + 1s) == drain_result::drained);
    cyberdeck_sd_io::portal_grant grant;
    CHECK(old_gate.issue_portal_grant(owner, 21, true, grant) == cyberdeck_sd_io::portal_grant_status::ok);
    CHECK(grant.revoke_and_drain(std::chrono::steady_clock::now() + 1s) == drain_result::drained);

    coordinator fresh_gate;
    const auto fresh_owner = fresh_gate.begin_close();
    CHECK(fresh_owner != 0);
    CHECK(fresh_gate.drain(fresh_owner, std::chrono::steady_clock::now() + 1s) == drain_result::drained);
    cyberdeck_sd_io::portal_grant fresh_grant;
    CHECK(fresh_gate.issue_portal_grant(fresh_owner, 22, true, fresh_grant) ==
          cyberdeck_sd_io::portal_grant_status::ok);
    CHECK(fresh_grant);
    cyberdeck_sd_io::portal_grant still_refused;
    CHECK(old_gate.issue_portal_grant(owner, 21, true, still_refused) ==
          cyberdeck_sd_io::portal_grant_status::revoked);
    CHECK(!still_refused);
    CHECK(!old_gate.reopen(owner));
    CHECK(fresh_grant.release());
}

int main()
{
    {
        CHECK(!cyberdeck_sd_io::acquire_global(access::read));
        CHECK(cyberdeck_sd_io::global_fenced());
        CHECK(!cyberdeck_sd_io::global_normal_access_ready());
        cyberdeck_sd_io::record_global_persistence_failure();
        static coordinator global;
        cyberdeck_sd_io::bind_global(global);
        CHECK(!cyberdeck_sd_io::global_fenced());
        CHECK(cyberdeck_sd_io::global_normal_access_ready());
        CHECK(!global.persistence_failed());
        auto admitted = cyberdeck_sd_io::acquire_global(access::write);
        CHECK(admitted);
        const auto owner = global.begin_close();
        CHECK(cyberdeck_sd_io::global_fenced());
        CHECK(!cyberdeck_sd_io::global_normal_access_ready());
        CHECK(!cyberdeck_sd_io::acquire_global(access::read));
        cyberdeck_sd_io::record_global_persistence_failure();
        CHECK(global.persistence_failed());
        CHECK(!cyberdeck_sd_io::global_normal_access_ready());
        admitted.release();
        CHECK(global.drain(owner, std::chrono::steady_clock::now()) == drain_result::drained);
        CHECK(global.persistence_failed());
        static coordinator replacement;
        cyberdeck_sd_io::bind_global(replacement);
        CHECK(!cyberdeck_sd_io::acquire_global(access::write));
        CHECK(replacement.state() == gate_state::open);
    }
    test_raii_move_and_idempotent_release();
    test_move_assignment_transfers_and_releases_exactly_once();
    test_close_blocks_admission_and_owner_controls_reopen();
    test_drain_deadline_and_timeout_preserve_active_lease();
    test_drain_waits_for_release_and_wrong_owner_is_rejected();
    test_concurrent_read_and_write_leases_account_for_all_users();
    test_portal_grant_requires_closed_drained_mount_and_revokes_before_drain();
    test_reopen_after_portal_requires_revocation_and_allows_next_cycle();
    test_abort_portal_close_reopens_before_any_grant();
    test_abort_portal_close_refuses_after_revocation_or_persistence_failure();
    test_normal_access_ready_refuses_persistence_failure();
    test_portal_grant_boundaries_and_cardinality();
    test_portal_revocation_deadline_and_moved_operation();
    test_portal_grant_sticky_revocation_survives_abandon();
    test_portal_grant_new_instance_admits_after_old_revoked();
    test_portal_grant_release_requires_no_live_operation();
    test_portal_grant_pending_revocation_refuses_new_issue();
    if (failures) return 1;
    std::puts("PASS: cyberdeck_sd_io_coordinator");
    return 0;
}
