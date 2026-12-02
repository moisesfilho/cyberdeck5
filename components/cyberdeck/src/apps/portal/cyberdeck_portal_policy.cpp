#include "apps/portal/cyberdeck_portal_policy.h"

#include <cstring>
#include <limits>

namespace cyberdeck_portal {
namespace {

void secure_clear(void *data, std::size_t length) {
    volatile std::uint8_t *bytes = static_cast<volatile std::uint8_t *>(data);
    while (length-- != 0)
        *bytes++ = 0;
}

bool constant_equal(const std::uint8_t *left, const std::uint8_t *right, std::size_t length) {
    if (left == nullptr || right == nullptr)
        return false;
    std::uint8_t difference = 0;
    for (std::size_t i = 0; i < length; ++i)
        difference |= left[i] ^ right[i];
    return difference == 0;
}

int alphabet_index(char value) {
    if (value >= 'a' && value <= 'z')
        value = static_cast<char>(value - 'a' + 'A');
    for (std::size_t i = 0; i + 1 < sizeof(k_password_alphabet); ++i) {
        if (k_password_alphabet[i] == value)
            return static_cast<int>(i);
    }
    return -1;
}

} // namespace

bool generate_password(random_fn random, void *context, char *out, std::size_t capacity) {
    if (out == nullptr || capacity < k_password_length + 1 || random == nullptr)
        return false;
    std::uint8_t bytes[k_password_length]{};
    if (!random(bytes, sizeof(bytes), context)) {
        secure_clear(bytes, sizeof(bytes));
        secure_clear(out, k_password_length + 1);
        return false;
    }
    constexpr std::size_t alphabet_size = sizeof(k_password_alphabet) - 1;
    for (std::size_t i = 0; i < k_password_length; ++i)
        out[i] = k_password_alphabet[bytes[i] % alphabet_size];
    out[k_password_length] = '\0';
    secure_clear(bytes, sizeof(bytes));
    return true;
}

bool normalize_password(const char *input, std::size_t length, char *out, std::size_t capacity) {
    if (out == nullptr || capacity < k_password_length + 1)
        return false;
    if (input == nullptr || length != k_password_length) {
        secure_clear(out, k_password_length + 1);
        return false;
    }
    for (std::size_t i = 0; i < length; ++i) {
        int index = alphabet_index(input[i]);
        if (index < 0) {
            secure_clear(out, k_password_length + 1);
            return false;
        }
        out[i] = k_password_alphabet[index];
    }
    out[length] = '\0';
    return true;
}

bool create_credential(const char *password, std::size_t length, random_fn random, verifier_fn derive, void *context,
                       stored_credential *out) {
    if (out == nullptr)
        return false;
    secure_clear(out, sizeof(*out));
    if (random == nullptr || derive == nullptr)
        return false;
    stored_credential candidate{};
    char normalized[k_password_length + 1]{};
    if (!normalize_password(password, length, normalized, sizeof(normalized)) ||
        !random(candidate.salt, sizeof(candidate.salt), context) ||
        !derive(candidate.salt, sizeof(candidate.salt), normalized, k_password_length, candidate.verifier,
                sizeof(candidate.verifier), context)) {
        secure_clear(normalized, sizeof(normalized));
        secure_clear(&candidate, sizeof(candidate));
        return false;
    }
    candidate.valid = true;
    *out = candidate;
    secure_clear(normalized, sizeof(normalized));
    secure_clear(&candidate, sizeof(candidate));
    return true;
}

bool verify_credential(const stored_credential &credential, const char *password, std::size_t length,
                       verifier_fn derive, void *context) {
    if (!credential.valid || derive == nullptr)
        return false;
    char normalized[k_password_length + 1]{};
    std::uint8_t candidate[k_verifier_bytes]{};
    bool valid = normalize_password(password, length, normalized, sizeof(normalized)) &&
                 derive(credential.salt, sizeof(credential.salt), normalized, k_password_length, candidate,
                        sizeof(candidate), context) &&
                 constant_equal(candidate, credential.verifier, sizeof(candidate));
    secure_clear(normalized, sizeof(normalized));
    secure_clear(candidate, sizeof(candidate));
    return valid;
}

bool valid_rate_limit_policy(const rate_limit_policy &policy) {
    return policy.max_failures != 0 && policy.window_us != 0 && policy.cooldown_us != 0;
}

bool rate_limited(const rate_limit_state &state, std::uint64_t now_us, const rate_limit_policy &policy) {
    if (!valid_rate_limit_policy(policy))
        return true;
    return state.cooldown_until_us != 0 && now_us < state.cooldown_until_us;
}

void record_auth_failure(rate_limit_state &state, std::uint64_t now_us, const rate_limit_policy &policy) {
    if (!valid_rate_limit_policy(policy) || rate_limited(state, now_us, policy))
        return;
    if (!state.window_active || now_us < state.window_started_us ||
        now_us - state.window_started_us >= policy.window_us) {
        state.window_started_us = now_us;
        state.failures = 0;
        state.window_active = true;
    }
    if (state.failures < policy.max_failures)
        ++state.failures;
    if (policy.max_failures != 0 && state.failures >= policy.max_failures) {
        state.cooldown_until_us = now_us > std::numeric_limits<std::uint64_t>::max() - policy.cooldown_us
                                      ? std::numeric_limits<std::uint64_t>::max()
                                      : now_us + policy.cooldown_us;
        state.failures = 0;
        state.window_active = false;
    }
}

void clear_rate_limit(rate_limit_state &state) {
    state = {};
}

sessions::sessions(session *storage, std::size_t capacity, random_fn random, void *context)
    : storage_(storage), capacity_(capacity), random_(random), context_(context) {
    if (storage_ != nullptr) {
        for (std::size_t i = 0; i < capacity_; ++i)
            storage_[i] = {};
    }
}

bool sessions::create(std::uint64_t now_us, std::uint64_t ttl_us, std::uint64_t generation, std::uint8_t *token_out,
                      std::size_t token_capacity) {
    if (storage_ == nullptr || random_ == nullptr || token_out == nullptr || token_capacity < k_session_token_bytes ||
        ttl_us == 0 || now_us > UINT64_MAX - ttl_us)
        return false;
    std::size_t slot = capacity_;
    for (std::size_t i = 0; i < capacity_; ++i) {
        if (!storage_[i].active || now_us >= storage_[i].expires_at_us) {
            slot = i;
            break;
        }
    }
    if (slot == capacity_)
        return false;
    session fresh{};
    if (!random_(fresh.token, sizeof(fresh.token), context_)) {
        secure_clear(&fresh, sizeof(fresh));
        secure_clear(token_out, k_session_token_bytes);
        return false;
    }
    for (std::size_t i = 0; i < capacity_; ++i) {
        if (storage_[i].active && now_us < storage_[i].expires_at_us &&
            constant_equal(fresh.token, storage_[i].token, sizeof(fresh.token))) {
            secure_clear(&fresh, sizeof(fresh));
            secure_clear(token_out, k_session_token_bytes);
            return false;
        }
    }
    fresh.expires_at_us = now_us + ttl_us;
    fresh.generation = generation;
    fresh.active = true;
    storage_[slot] = fresh;
    std::memcpy(token_out, fresh.token, sizeof(fresh.token));
    secure_clear(&fresh, sizeof(fresh));
    return true;
}

bool sessions::authorize(const std::uint8_t *token, std::size_t token_length, std::uint64_t now_us,
                         std::uint64_t generation) const {
    if (storage_ == nullptr || token == nullptr || token_length != k_session_token_bytes)
        return false;
    for (std::size_t i = 0; i < capacity_; ++i) {
        const session &entry = storage_[i];
        if (entry.active && now_us < entry.expires_at_us && entry.generation == generation &&
            constant_equal(token, entry.token, sizeof(entry.token)))
            return true;
    }
    return false;
}

bool sessions::revoke(const std::uint8_t *token, std::size_t token_length) {
    if (storage_ == nullptr || token == nullptr || token_length != k_session_token_bytes)
        return false;
    for (std::size_t i = 0; i < capacity_; ++i) {
        if (!storage_[i].active || !constant_equal(storage_[i].token, token, k_session_token_bytes))
            continue;
        secure_clear(&storage_[i], sizeof(storage_[i]));
        return true;
    }
    return false;
}

void sessions::revoke_all() {
    if (storage_ == nullptr)
        return;
    for (std::size_t i = 0; i < capacity_; ++i)
        secure_clear(&storage_[i], sizeof(storage_[i]));
}

std::size_t sessions::size() const {
    if (storage_ == nullptr)
        return 0;
    std::size_t count = 0;
    for (std::size_t i = 0; i < capacity_; ++i)
        count += storage_[i].active ? 1 : 0;
    return count;
}

bool state_machine::apply(event action, bool locally_authorized) {
    if ((action == event::activate_local || action == event::exit_local) && !locally_authorized)
        return false;
    switch (mode_) {
    case mode::off:
        if (action != event::activate_local)
            return false;
        mode_ = mode::activating;
        return true;
    case mode::activating:
        if (action == event::activation_complete) {
            mode_ = mode::active;
            return true;
        }
        if (action == event::activation_rolled_back) {
            mode_ = mode::off;
            return true;
        }
        if (action == event::activation_failed || action == event::exit_local) {
            mode_ = mode::exit;
            return true;
        }
        return false;
    case mode::active:
        if (action != event::exit_local)
            return false;
        mode_ = mode::exit;
        return true;
    case mode::exit:
        if (action != event::exit_complete)
            return false;
        mode_ = mode::off;
        return true;
    }
    return false;
}

} // namespace cyberdeck_portal
