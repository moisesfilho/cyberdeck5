#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace cyberdeck_sd_io {

enum class access { read, write };
enum class gate_state { open, closing, closed };
enum class drain_result { drained, timed_out, not_owner };
enum class portal_grant_status {
    ok,
    invalid_state,
    not_owner,
    not_drained,
    mount_unavailable,
    already_active,
    revoked,
    generation_exhausted
};
inline constexpr std::size_t k_max_live_portal_grants = 1;

class coordinator;

inline constexpr std::chrono::milliseconds k_portal_grant_drain_timeout{5000};

class portal_grant;

/* True only for a grant issued by the coordinator bound at boot. It exposes a
 * single bool: the grant never leaks owner, generation or the coordinator. */
bool portal_grant_authorized(const portal_grant &grant) noexcept;

class portal_operation final {
  public:
    portal_operation() = default;
    ~portal_operation();
    portal_operation(const portal_operation &) = delete;
    portal_operation &operator=(const portal_operation &) = delete;
    portal_operation(portal_operation &&other) noexcept;
    portal_operation &operator=(portal_operation &&other) noexcept;
    explicit operator bool() const noexcept {
        return coordinator_ != nullptr;
    }
    void release() noexcept;

  private:
    friend class coordinator;
    portal_operation(coordinator *owner, std::uint64_t owner_id, std::uint64_t generation) noexcept;
    coordinator *coordinator_ = nullptr;
    std::uint64_t owner_id_ = 0;
    std::uint64_t generation_ = 0;
};

class portal_grant final {
  public:
    portal_grant() = default;
    ~portal_grant();
    portal_grant(const portal_grant &) = delete;
    portal_grant &operator=(const portal_grant &) = delete;
    portal_grant(portal_grant &&other) noexcept;
    portal_grant &operator=(portal_grant &&other) noexcept;
    explicit operator bool() const noexcept {
        return coordinator_ != nullptr;
    }
    portal_operation acquire_operation() const noexcept;
    bool release() noexcept;
    drain_result revoke_and_drain(std::chrono::steady_clock::time_point deadline) noexcept;

  private:
    friend class coordinator;
    friend bool portal_grant_authorized(const portal_grant &grant) noexcept;
    portal_grant(coordinator *coordinator_owner, std::uint64_t owner_id, std::uint64_t generation) noexcept;
    void abandon() noexcept;
    coordinator *coordinator_ = nullptr;
    std::uint64_t owner_id_ = 0;
    std::uint64_t generation_ = 0;
};

class lease final {
  public:
    lease() = default;
    ~lease();
    lease(const lease &) = delete;
    lease &operator=(const lease &) = delete;
    lease(lease &&other) noexcept;
    lease &operator=(lease &&other) noexcept;
    explicit operator bool() const noexcept {
        return owner_ != nullptr;
    }
    void release() noexcept;

  private:
    friend class coordinator;
    lease(coordinator *owner, std::uint64_t generation, std::uint64_t id) noexcept;
    coordinator *owner_ = nullptr;
    std::uint64_t generation_ = 0;
    std::uint64_t id_ = 0;
};

class coordinator final {
  public:
    coordinator() = default;
    coordinator(const coordinator &) = delete;
    coordinator &operator=(const coordinator &) = delete;

    lease acquire(access mode);
    std::uint64_t begin_close();
    drain_result drain(std::uint64_t owner, std::chrono::steady_clock::time_point deadline);
    bool reopen(std::uint64_t owner);
    // Only after the portal grant has been revoked and drained.
    bool reopen_after_portal(std::uint64_t owner);
    // Rollback of a handoff that drained the gate but never issued a grant:
    // reopens from CLOSED only while the activation was never revoked and no
    // portal admission ever opened. A revoked activation still needs reboot.
    bool abort_portal_close(std::uint64_t owner);
    portal_grant_status issue_portal_grant(std::uint64_t fence_owner, std::uint64_t portal_owner, bool mount_present,
                                           portal_grant &out);
    gate_state state() const;
    std::size_t active_leases() const;
    void record_persistence_failure();
    bool persistence_failed() const;
    bool normal_access_ready() const;

  private:
    friend class lease;
    friend class portal_operation;
    friend class portal_grant;
    void release(std::uint64_t generation, std::uint64_t id) noexcept;
    portal_operation acquire_portal_operation(std::uint64_t owner_id, std::uint64_t generation) noexcept;
    void release_portal_operation(std::uint64_t owner_id, std::uint64_t generation) noexcept;
    bool release_portal_grant(std::uint64_t owner_id, std::uint64_t generation) noexcept;
    void abandon_portal_grant(std::uint64_t owner_id, std::uint64_t generation) noexcept;
    drain_result revoke_portal_grant(std::uint64_t owner_id, std::uint64_t generation,
                                     std::chrono::steady_clock::time_point deadline) noexcept;

    mutable std::mutex mutex_;
    std::condition_variable drained_;
    gate_state state_ = gate_state::open;
    std::uint64_t generation_ = 1;
    std::uint64_t next_id_ = 1;
    std::uint64_t close_owner_ = 0;
    std::uint64_t drained_owner_ = 0;
    std::size_t active_ = 0;
    std::uint64_t next_portal_generation_ = 1;
    std::uint64_t portal_owner_id_ = 0;
    std::uint64_t portal_generation_ = 0;
    // Retained only until reopen: a timed-out revocation can be acknowledged
    // after its final operation releases the grant without reviving admission.
    std::uint64_t revoked_portal_owner_id_ = 0;
    std::uint64_t revoked_portal_generation_ = 0;
    std::size_t active_portal_operations_ = 0;
    bool portal_grant_live_ = false;
    bool portal_admission_open_ = false;
    bool portal_activation_revoked_ = false;
    bool persistence_failed_ = false;
};

// Bound once at boot; ownership remains with app_main for the process lifetime.
void bind_global(coordinator &owner);
lease acquire_global(access mode);
void record_global_persistence_failure();
bool global_fenced();
// True only after the portal grant has been revoked and normal SD access reopened.
bool global_normal_access_ready();

/* Portal lifecycle seam over the boot-bound coordinator. Every call is refused
 * when no coordinator was bound, so a partial boot never grants or reopens. */
std::uint64_t begin_close_global();
drain_result drain_global(std::uint64_t owner, std::chrono::steady_clock::time_point deadline);
bool reopen_after_portal_global(std::uint64_t owner);
bool abort_portal_close_global(std::uint64_t owner);
portal_grant_status issue_portal_grant_global(std::uint64_t fence_owner, std::uint64_t portal_owner,
                                              bool mount_present, portal_grant &out);
bool persistence_failed_global();


} // namespace cyberdeck_sd_io
