#include "platform/storage/cyberdeck_sd_io_coordinator.h"

#include <atomic>
#include <utility>

namespace cyberdeck_sd_io {

namespace {
std::atomic<coordinator *> global_owner{nullptr};
}

void bind_global(coordinator &owner) {
    coordinator *expected = nullptr;
    (void)global_owner.compare_exchange_strong(expected, &owner);
}

lease acquire_global(access mode) {
    auto *owner = global_owner.load(std::memory_order_acquire);
    return owner == nullptr ? lease{} : owner->acquire(mode);
}

void record_global_persistence_failure() {
    auto *owner = global_owner.load(std::memory_order_acquire);
    if (owner != nullptr)
        owner->record_persistence_failure();
}

bool global_fenced() {
    auto *owner = global_owner.load(std::memory_order_acquire);
    return owner == nullptr || owner->state() != gate_state::open;
}

bool global_normal_access_ready() {
    auto *owner = global_owner.load(std::memory_order_acquire);
    return owner != nullptr && owner->normal_access_ready();
}

std::uint64_t begin_close_global() {
    auto *owner = global_owner.load(std::memory_order_acquire);
    return owner == nullptr ? 0 : owner->begin_close();
}

drain_result drain_global(std::uint64_t owner_token, std::chrono::steady_clock::time_point deadline) {
    auto *owner = global_owner.load(std::memory_order_acquire);
    return owner == nullptr ? drain_result::not_owner : owner->drain(owner_token, deadline);
}

bool reopen_after_portal_global(std::uint64_t owner_token) {
    auto *owner = global_owner.load(std::memory_order_acquire);
    return owner != nullptr && owner->reopen_after_portal(owner_token);
}

bool abort_portal_close_global(std::uint64_t owner_token) {
    auto *owner = global_owner.load(std::memory_order_acquire);
    return owner != nullptr && owner->abort_portal_close(owner_token);
}

portal_grant_status issue_portal_grant_global(std::uint64_t fence_owner, std::uint64_t portal_owner,
                                              bool mount_present, portal_grant &out) {
    auto *owner = global_owner.load(std::memory_order_acquire);
    if (owner == nullptr)
        return portal_grant_status::invalid_state;
    return owner->issue_portal_grant(fence_owner, portal_owner, mount_present, out);
}

bool persistence_failed_global() {
    auto *owner = global_owner.load(std::memory_order_acquire);
    return owner == nullptr || owner->persistence_failed();
}

bool portal_grant_authorized(const portal_grant &grant) noexcept {
    auto *owner = global_owner.load(std::memory_order_acquire);
    return owner != nullptr && grant.coordinator_ == owner;
}

void coordinator::record_persistence_failure() {
    std::lock_guard<std::mutex> lock(mutex_);
    persistence_failed_ = true;
}

bool coordinator::persistence_failed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return persistence_failed_;
}

bool coordinator::normal_access_ready() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_ == gate_state::open && !portal_grant_live_ && !persistence_failed_;
}

lease::lease(coordinator *owner, std::uint64_t generation, std::uint64_t id) noexcept
    : owner_(owner), generation_(generation), id_(id) {}

lease::~lease() {
    release();
}

lease::lease(lease &&other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)), generation_(other.generation_), id_(other.id_) {}

lease &lease::operator=(lease &&other) noexcept {
    if (this == &other)
        return *this;
    release();
    owner_ = std::exchange(other.owner_, nullptr);
    generation_ = other.generation_;
    id_ = other.id_;
    return *this;
}

portal_operation::portal_operation(coordinator *owner, std::uint64_t owner_id, std::uint64_t generation) noexcept
    : coordinator_(owner), owner_id_(owner_id), generation_(generation) {}

portal_operation::~portal_operation() {
    release();
}

portal_operation::portal_operation(portal_operation &&other) noexcept
    : coordinator_(std::exchange(other.coordinator_, nullptr)), owner_id_(other.owner_id_),
      generation_(other.generation_) {}

portal_operation &portal_operation::operator=(portal_operation &&other) noexcept {
    if (this == &other)
        return *this;
    release();
    coordinator_ = std::exchange(other.coordinator_, nullptr);
    owner_id_ = other.owner_id_;
    generation_ = other.generation_;
    return *this;
}

void portal_operation::release() noexcept {
    if (coordinator_ == nullptr)
        return;
    coordinator *owner = std::exchange(coordinator_, nullptr);
    owner->release_portal_operation(owner_id_, generation_);
}

portal_grant::portal_grant(coordinator *owner, std::uint64_t owner_id, std::uint64_t generation) noexcept
    : coordinator_(owner), owner_id_(owner_id), generation_(generation) {}

portal_grant::~portal_grant() {
    abandon();
}

portal_grant::portal_grant(portal_grant &&other) noexcept
    : coordinator_(std::exchange(other.coordinator_, nullptr)), owner_id_(other.owner_id_),
      generation_(other.generation_) {}

portal_grant &portal_grant::operator=(portal_grant &&other) noexcept {
    if (this == &other)
        return *this;
    abandon();
    coordinator_ = std::exchange(other.coordinator_, nullptr);
    owner_id_ = other.owner_id_;
    generation_ = other.generation_;
    return *this;
}

portal_operation portal_grant::acquire_operation() const noexcept {
    return coordinator_ == nullptr ? portal_operation{}
                                   : coordinator_->acquire_portal_operation(owner_id_, generation_);
}

bool portal_grant::release() noexcept {
    if (coordinator_ == nullptr || !coordinator_->release_portal_grant(owner_id_, generation_))
        return false;
    coordinator_ = nullptr;
    return true;
}

drain_result portal_grant::revoke_and_drain(std::chrono::steady_clock::time_point deadline) noexcept {
    if (coordinator_ == nullptr)
        return drain_result::not_owner;
    const drain_result result = coordinator_->revoke_portal_grant(owner_id_, generation_, deadline);
    if (result == drain_result::drained)
        coordinator_ = nullptr;
    return result;
}

void portal_grant::abandon() noexcept {
    if (coordinator_ != nullptr) {
        coordinator *owner = std::exchange(coordinator_, nullptr);
        owner->abandon_portal_grant(owner_id_, generation_);
    }
}

void lease::release() noexcept {
    if (!owner_)
        return;
    coordinator *owner = std::exchange(owner_, nullptr);
    owner->release(generation_, id_);
}

lease coordinator::acquire(access) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != gate_state::open || next_id_ == 0)
        return {};
    const auto id = next_id_++;
    ++active_;
    return lease(this, generation_, id);
}

std::uint64_t coordinator::begin_close() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != gate_state::open || next_id_ == 0)
        return 0;
    state_ = gate_state::closing;
    close_owner_ = next_id_++;
    drained_owner_ = 0;
    return close_owner_;
}

drain_result coordinator::drain(std::uint64_t owner, std::chrono::steady_clock::time_point deadline) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!owner || state_ != gate_state::closing || close_owner_ != owner)
        return drain_result::not_owner;
    if (!drained_.wait_until(lock, deadline, [this] { return active_ == 0; }))
        return drain_result::timed_out;
    state_ = gate_state::closed;
    drained_owner_ = owner;
    return drain_result::drained;
}

bool coordinator::reopen(std::uint64_t owner) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!owner || state_ != gate_state::closing || close_owner_ != owner)
        return false;
    state_ = gate_state::open;
    close_owner_ = 0;
    drained_owner_ = 0;
    return true;
}

bool coordinator::reopen_after_portal(std::uint64_t owner) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!owner || state_ != gate_state::closed || close_owner_ != owner ||
        drained_owner_ != owner || !portal_activation_revoked_ || persistence_failed_ ||
        active_ != 0 || active_portal_operations_ != 0 ||
        portal_grant_live_ || portal_admission_open_)
        return false;
    state_ = gate_state::open;
    close_owner_ = 0;
    drained_owner_ = 0;
    portal_activation_revoked_ = false;
    revoked_portal_owner_id_ = 0;
    revoked_portal_generation_ = 0;
    return true;
}

bool coordinator::abort_portal_close(std::uint64_t owner) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!owner || state_ != gate_state::closed || close_owner_ != owner || drained_owner_ != owner ||
        persistence_failed_ || portal_activation_revoked_ || portal_grant_live_ || portal_admission_open_ ||
        active_ != 0 || active_portal_operations_ != 0)
        return false;
    state_ = gate_state::open;
    close_owner_ = 0;
    drained_owner_ = 0;
    return true;
}

portal_grant_status coordinator::issue_portal_grant(std::uint64_t fence_owner, std::uint64_t portal_owner,
                                                    bool mount_present, portal_grant &out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (out.coordinator_ != nullptr)
        return portal_grant_status::invalid_state;
    if (fence_owner == 0 || portal_owner == 0 || close_owner_ != fence_owner)
        return portal_grant_status::not_owner;
    if (!mount_present)
        return portal_grant_status::mount_unavailable;
    if (state_ != gate_state::closed || drained_owner_ != fence_owner || active_ != 0)
        return portal_grant_status::not_drained;
    if (portal_activation_revoked_)
        return portal_grant_status::revoked;
    if (portal_grant_live_)
        return portal_grant_status::already_active;
    if (next_portal_generation_ == 0)
        return portal_grant_status::generation_exhausted;

    portal_generation_ = next_portal_generation_++;
    portal_grant_live_ = true;
    portal_admission_open_ = true;
    portal_owner_id_ = portal_owner;
    portal_activation_revoked_ = false;
    out = portal_grant(this, portal_owner, portal_generation_);
    return portal_grant_status::ok;
}

portal_operation coordinator::acquire_portal_operation(std::uint64_t owner_id, std::uint64_t generation) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != gate_state::closed || !portal_grant_live_ || !portal_admission_open_ || portal_activation_revoked_ ||
        generation == 0 || generation != portal_generation_ || owner_id != portal_owner_id_)
        return {};
    ++active_portal_operations_;
    return portal_operation(this, owner_id, generation);
}

void coordinator::release_portal_operation(std::uint64_t owner_id, std::uint64_t generation) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (owner_id != portal_owner_id_ || generation != portal_generation_ || active_portal_operations_ == 0)
        return;
    --active_portal_operations_;
    if (active_portal_operations_ == 0) {
        if (portal_activation_revoked_) {
            /* The revocation stays sticky: only a fresh coordinator (reboot)
             * admits portal work again, never this activation. */
            portal_grant_live_ = false;
            portal_generation_ = 0;
            portal_owner_id_ = 0;
        }
        drained_.notify_all();
    }
}

bool coordinator::release_portal_grant(std::uint64_t owner_id, std::uint64_t generation) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != gate_state::closed || !portal_grant_live_ || !portal_admission_open_ || portal_activation_revoked_ ||
        owner_id != portal_owner_id_ || generation == 0 || generation != portal_generation_ ||
        active_portal_operations_ != 0)
        return false;
    portal_admission_open_ = false;
    portal_grant_live_ = false;
    portal_generation_ = 0;
    portal_owner_id_ = 0;
    return true;
}

void coordinator::abandon_portal_grant(std::uint64_t owner_id, std::uint64_t generation) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (owner_id != portal_owner_id_ || generation == 0 || generation != portal_generation_ || !portal_grant_live_)
        return;
    portal_admission_open_ = false;
    portal_activation_revoked_ = true;
    revoked_portal_owner_id_ = owner_id;
    revoked_portal_generation_ = generation;
    if (active_portal_operations_ == 0) {
        portal_grant_live_ = false;
        portal_generation_ = 0;
        portal_owner_id_ = 0;
        drained_.notify_all();
    }
}

drain_result coordinator::revoke_portal_grant(std::uint64_t owner_id, std::uint64_t generation,
                                               std::chrono::steady_clock::time_point deadline) noexcept {
    std::unique_lock<std::mutex> lock(mutex_);
    if (generation != 0 && state_ == gate_state::closed && portal_activation_revoked_ &&
        !portal_grant_live_ && active_portal_operations_ == 0 &&
        owner_id == revoked_portal_owner_id_ && generation == revoked_portal_generation_)
        return drain_result::drained;
    if (owner_id != portal_owner_id_ || generation == 0 || generation != portal_generation_ || !portal_grant_live_ ||
        state_ != gate_state::closed)
        return drain_result::not_owner;
    portal_admission_open_ = false;
    portal_activation_revoked_ = true;
    revoked_portal_owner_id_ = owner_id;
    revoked_portal_generation_ = generation;
    if (!drained_.wait_until(lock, deadline, [this, generation] {
            return generation != portal_generation_ || active_portal_operations_ == 0;
        }))
        return drain_result::timed_out;
    if (generation == portal_generation_) {
        portal_grant_live_ = false;
        portal_generation_ = 0;
        portal_owner_id_ = 0;
    }
    return drain_result::drained;
}

gate_state coordinator::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

std::size_t coordinator::active_leases() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
}

void coordinator::release(std::uint64_t generation, std::uint64_t id) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!id || active_ == 0)
        return;
    (void)generation;
    --active_;
    if (active_ == 0)
        drained_.notify_all();
}

} // namespace cyberdeck_sd_io
