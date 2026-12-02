#pragma once

#include <cstddef>
#include <cstdint>

namespace cyberdeck_portal {

constexpr char k_password_alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
constexpr std::size_t k_password_length = 6;
constexpr std::size_t k_salt_bytes = 16;
constexpr std::size_t k_verifier_bytes = 32;
constexpr std::size_t k_session_token_bytes = 32;

using random_fn = bool (*)(std::uint8_t *out, std::size_t length, void *context);
using verifier_fn = bool (*)(const std::uint8_t *salt, std::size_t salt_length, const char *password,
                             std::size_t password_length, std::uint8_t *out, std::size_t out_length, void *context);

struct stored_credential {
    std::uint8_t salt[k_salt_bytes]{};
    std::uint8_t verifier[k_verifier_bytes]{};
    bool valid = false;
};

bool generate_password(random_fn random, void *context, char *out, std::size_t capacity);
bool normalize_password(const char *input, std::size_t length, char *out, std::size_t capacity);
bool create_credential(const char *password, std::size_t length, random_fn random, verifier_fn derive, void *context,
                       stored_credential *out);
bool verify_credential(const stored_credential &credential, const char *password, std::size_t length,
                       verifier_fn derive, void *context);

struct rate_limit_policy {
    std::uint32_t max_failures;
    std::uint64_t window_us;
    std::uint64_t cooldown_us;
};

struct rate_limit_state {
    std::uint64_t window_started_us = 0;
    std::uint64_t cooldown_until_us = 0;
    std::uint32_t failures = 0;
    bool window_active = false;
};

bool valid_rate_limit_policy(const rate_limit_policy &policy);
bool rate_limited(const rate_limit_state &state, std::uint64_t now_us, const rate_limit_policy &policy);
void record_auth_failure(rate_limit_state &state, std::uint64_t now_us, const rate_limit_policy &policy);
void clear_rate_limit(rate_limit_state &state);

struct session {
    std::uint8_t token[k_session_token_bytes]{};
    std::uint64_t expires_at_us = 0;
    std::uint64_t generation = 0;
    bool active = false;
};

class sessions {
  public:
    sessions(session *storage, std::size_t capacity, random_fn random, void *context);
    bool create(std::uint64_t now_us, std::uint64_t ttl_us, std::uint64_t generation, std::uint8_t *token_out,
                std::size_t token_capacity);
    bool authorize(const std::uint8_t *token, std::size_t token_length, std::uint64_t now_us,
                   std::uint64_t generation) const;
    bool revoke(const std::uint8_t *token, std::size_t token_length);
    void revoke_all();
    std::size_t size() const;

  private:
    session *storage_;
    std::size_t capacity_;
    random_fn random_;
    void *context_;
};

enum class mode : std::uint8_t { off, activating, active, exit };
enum class event : std::uint8_t {
    activate_local,
    activation_complete,
    activation_failed,
    activation_rolled_back,
    exit_local,
    /* Internal ACK only after HTTP stops, portal operations drain and normal
     * SD owners are safely restored; a UI button must not emit it directly. */
    exit_complete
};

class state_machine {
  public:
    mode current() const {
        return mode_;
    }
    bool apply(event action, bool locally_authorized);
    bool normal_firmware_allowed() const {
        return mode_ == mode::off;
    }
    bool portal_allowed() const {
        return mode_ == mode::active;
    }
    bool exit_pending() const {
        return mode_ == mode::exit;
    }

  private:
    mode mode_ = mode::off;
};

} // namespace cyberdeck_portal
