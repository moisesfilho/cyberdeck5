#include "apps/portal/cyberdeck_portal_policy.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>

namespace {

using namespace cyberdeck_portal;
int checks = 0;
int failures = 0;

void check(bool condition, const char *name) {
    ++checks;
    if (!condition) {
        ++failures;
        std::printf("FAIL: %s\n", name);
    }
}

void check_transition(bool condition, mode from, event action, bool locally_authorized) {
    ++checks;
    if (!condition) {
        ++failures;
        std::printf("FAIL: transition from=%u event=%u locally_authorized=%d\n", static_cast<unsigned>(from),
                    static_cast<unsigned>(action), locally_authorized ? 1 : 0);
    }
}

struct random_source {
    std::uint8_t next = 0;
    bool fail = false;
};

bool deterministic_random(std::uint8_t *out, std::size_t length, void *context) {
    auto &source = *static_cast<random_source *>(context);
    if (source.fail)
        return false;
    for (std::size_t i = 0; i < length; ++i)
        out[i] = source.next++;
    return true;
}

bool test_verifier(const std::uint8_t *salt, std::size_t salt_length, const char *password, std::size_t password_length,
                   std::uint8_t *out, std::size_t out_length, void *) {
    if (salt == nullptr || password == nullptr || out == nullptr || out_length == 0)
        return false;
    std::uint32_t state = 2166136261u;
    for (std::size_t i = 0; i < salt_length; ++i)
        state = (state ^ salt[i]) * 16777619u;
    for (std::size_t i = 0; i < password_length; ++i)
        state = (state ^ password[i]) * 16777619u;
    for (std::size_t i = 0; i < out_length; ++i) {
        state = state * 1664525u + 1013904223u;
        out[i] = static_cast<std::uint8_t>(state >> 24);
    }
    return true;
}

// Alphabet size derived from the header: the uniformity checks must follow the
// configured alphabet instead of pinning 32.
constexpr std::size_t k_alphabet_size = sizeof(k_password_alphabet) - 1;

struct cycling_source {
    std::uint8_t value = 0;
};

bool cycling_random(std::uint8_t *out, std::size_t length, void *context) {
    auto &source = *static_cast<cycling_source *>(context);
    for (std::size_t i = 0; i < length; ++i) {
        out[i] = source.value;
        source.value = static_cast<std::uint8_t>(source.value + 1u);
    }
    return true;
}

struct prng_source {
    std::uint32_t state = 0x9E3779B9u;
};

bool prng_random(std::uint8_t *out, std::size_t length, void *context) {
    auto &source = *static_cast<prng_source *>(context);
    for (std::size_t i = 0; i < length; ++i) {
        source.state ^= source.state << 13;
        source.state ^= source.state >> 17;
        source.state ^= source.state << 5;
        out[i] = static_cast<std::uint8_t>(source.state >> 24);
    }
    return true;
}

bool fixed_random(std::uint8_t *out, std::size_t length, void *context) {
    const auto value = *static_cast<std::uint8_t *>(context);
    for (std::size_t i = 0; i < length; ++i)
        out[i] = value;
    return true;
}

struct derive_spy {
    std::size_t calls = 0;
    bool fail = false;
    std::uint8_t salt[k_salt_bytes]{};
    std::size_t salt_length = 0;
    char password[k_password_length + 1]{};
    std::size_t password_length = 0;
    std::size_t out_length = 0;
};

bool spying_verifier(const std::uint8_t *salt, std::size_t salt_length, const char *password,
                     std::size_t password_length, std::uint8_t *out, std::size_t out_length, void *context) {
    auto &spy = *static_cast<derive_spy *>(context);
    ++spy.calls;
    spy.salt_length = salt_length;
    std::memset(spy.salt, 0, sizeof(spy.salt));
    if (salt != nullptr && salt_length <= sizeof(spy.salt))
        std::memcpy(spy.salt, salt, salt_length);
    spy.password_length = password_length;
    std::memset(spy.password, 0, sizeof(spy.password));
    if (password != nullptr && password_length <= k_password_length)
        std::memcpy(spy.password, password, password_length);
    spy.out_length = out_length;
    if (spy.fail)
        return false;
    return test_verifier(salt, salt_length, password, password_length, out, out_length, nullptr);
}

// create_credential shares one caller context between the RNG and the KDF, so
// the context must be a single well-typed object; handing a derive_spy* to the
// RNG would reinterpret its first bytes.
struct credential_context {
    random_source random;
    derive_spy spy;
};

bool context_random(std::uint8_t *out, std::size_t length, void *context) {
    auto &holder = *static_cast<credential_context *>(context);
    return deterministic_random(out, length, &holder.random);
}

bool context_verifier(const std::uint8_t *salt, std::size_t salt_length, const char *password,
                      std::size_t password_length, std::uint8_t *out, std::size_t out_length, void *context) {
    auto &holder = *static_cast<credential_context *>(context);
    return spying_verifier(salt, salt_length, password, password_length, out, out_length, &holder.spy);
}

std::size_t alphabet_position(char symbol) {
    for (std::size_t i = 0; i < k_alphabet_size; ++i) {
        if (k_password_alphabet[i] == symbol)
            return i;
    }
    return k_alphabet_size;
}

void credential_cases() {
    random_source random{};
    char password[k_password_length + 1]{};
    check(generate_password(deterministic_random, &random, password, sizeof(password)), "generate");
    check(std::strlen(password) == k_password_length, "generated exact length");
    for (std::size_t i = 0; i < k_password_length; ++i) {
        bool found = false;
        for (std::size_t j = 0; j + 1 < sizeof(k_password_alphabet); ++j)
            found |= password[i] == k_password_alphabet[j];
        check(found, "generated symbol belongs to alphabet");
    }
    char too_short[k_password_length]{};
    check(!generate_password(deterministic_random, &random, too_short, sizeof(too_short)),
          "short output buffer rejected");
    random.fail = true;
    check(!generate_password(deterministic_random, &random, password, sizeof(password)), "rng failure rejected");
    check(password[0] == '\0', "failed generation clears prior secret buffer");
    random.fail = false;

    constexpr char valid[] = "aBcD23";
    char normalized[k_password_length + 1]{};
    check(normalize_password(valid, sizeof(valid) - 1, normalized, sizeof(normalized)), "ASCII case normalization");
    check(std::strcmp(normalized, "ABCD23") == 0, "normalized uppercase credential");
    const char *invalid[] = {"", "ABCDE", "ABCDEFG", "ABC I2", "ABC0I2", "ABC1I2", "abcé23", "abc%23"};
    for (const char *value : invalid)
        check(!normalize_password(value, std::strlen(value), normalized, sizeof(normalized)),
              "invalid length or alphabet rejected");
    const char nul[] = {'A', 'B', 'C', '\0', '2', '3'};
    check(!normalize_password(nul, sizeof(nul), normalized, sizeof(normalized)), "embedded NUL rejected");

    stored_credential record{};
    check(create_credential(valid, sizeof(valid) - 1, deterministic_random, test_verifier, &random, &record),
          "credential creation");
    check(record.valid, "credential marked valid");
    check(verify_credential(record, "ABCD23", k_password_length, test_verifier, nullptr),
          "credential accepts normalized equivalent");
    check(verify_credential(record, valid, sizeof(valid) - 1, test_verifier, nullptr),
          "credential accepts lowercase input");
    check(!verify_credential(record, "ABCD24", k_password_length, test_verifier, nullptr),
          "credential rejects wrong password");
    check(!verify_credential(record, "ABCDE", 5, test_verifier, nullptr), "credential rejects N-1 length");
    check(!verify_credential(record, "ABCDEFG", 7, test_verifier, nullptr), "credential rejects N+1 length");
    stored_credential rotated{};
    check(create_credential("QWERTY", k_password_length, deterministic_random, test_verifier, &random, &rotated),
          "rotation credential creation");
    check(std::memcmp(record.salt, rotated.salt, sizeof(record.salt)) != 0, "rotation gets fresh salt");
    check(!verify_credential(rotated, valid, sizeof(valid) - 1, test_verifier, nullptr),
          "rotated credential invalidates old secret");
    random.fail = true;
    check(!create_credential(valid, sizeof(valid) - 1, deterministic_random, test_verifier, &random, &rotated),
          "salt RNG failure rejected");
    check(!rotated.valid && !verify_credential(rotated, "QWERTY", k_password_length, test_verifier, nullptr),
          "failed rotation invalidates the previous verifier");
    random.fail = false;
    check(create_credential("ABCD23", k_password_length, deterministic_random, test_verifier, &random, &rotated),
          "rotation retried with a valid credential");
    check(!create_credential("AB", 2, deterministic_random, test_verifier, &random, &rotated),
          "short password rejected by creation");
    check(!rotated.valid && !verify_credential(rotated, "ABCD23", k_password_length, test_verifier, nullptr),
          "invalid-input rotation invalidates the previous verifier");
}

void generation_uniformity_cases() {
    constexpr std::size_t k_byte_domain = static_cast<std::size_t>(std::numeric_limits<std::uint8_t>::max()) + 1;
    check(k_alphabet_size >= 2 && k_password_length > 0, "credential alphabet and length invariants");
    check(k_byte_domain % k_alphabet_size == 0, "byte-to-symbol mapping has no residual modulo bias");

    // Each byte position must index the alphabet with its own draw. Cycling the
    // full byte range in order makes the mapping observable without pinning RNG
    // values: symbol i must be the alphabet entry i.
    cycling_source cycle{};
    char password[k_password_length + 1]{};
    char first_expected[k_password_length + 1]{};
    for (std::size_t i = 0; i < k_password_length; ++i)
        first_expected[i] = k_password_alphabet[i];
    first_expected[k_password_length] = '\0';
    check(generate_password(cycling_random, &cycle, password, sizeof(password)), "generation from a full byte cycle");
    check(std::strcmp(password, first_expected) == 0, "each drawn byte indexes its own alphabet symbol");

    // 256 generations * six bytes = 1536 samples = 6 whole byte cycles, so every
    // symbol must appear exactly the same number of times.
    constexpr std::size_t k_cycles = k_byte_domain;
    constexpr std::size_t k_samples = k_cycles * k_password_length;
    constexpr std::size_t k_expected_per_symbol = k_samples / k_alphabet_size;
    check(k_samples % k_alphabet_size == 0, "uniform sample splits evenly over the alphabet");
    int counts[k_alphabet_size] = {};
    cycle = cycling_source{};
    bool inside_alphabet = true;
    for (std::size_t generation = 0; generation < k_cycles; ++generation) {
        inside_alphabet &= generate_password(cycling_random, &cycle, password, sizeof(password));
        for (std::size_t i = 0; i < k_password_length; ++i) {
            const std::size_t position = alphabet_position(password[i]);
            if (position == k_alphabet_size) {
                inside_alphabet = false;
                continue;
            }
            ++counts[position];
        }
    }
    check(inside_alphabet, "uniform stream never leaves the alphabet");
    bool balanced = true;
    for (std::size_t i = 0; i < k_alphabet_size; ++i)
        balanced &= counts[i] == static_cast<int>(k_expected_per_symbol);
    check(balanced, "every symbol is produced equally often (no bias, no dropped draw)");

    // A working PRNG seam must yield different passwords and vary every position.
    prng_source prng{};
    bool position_symbols[k_password_length][k_alphabet_size] = {};
    std::size_t position_distinct[k_password_length] = {};
    bool symbol_seen[k_alphabet_size] = {};
    bool any_different = false;
    char previous[k_password_length + 1]{};
    bool has_previous = false;
    bool prng_ok = true;
    constexpr std::size_t k_prng_generations = 64;
    for (std::size_t generation = 0; generation < k_prng_generations; ++generation) {
        prng_ok &= generate_password(prng_random, &prng, password, sizeof(password));
        if (has_previous && std::strcmp(previous, password) != 0)
            any_different = true;
        std::memcpy(previous, password, sizeof(previous));
        has_previous = true;
        for (std::size_t i = 0; i < k_password_length; ++i) {
            const std::size_t position = alphabet_position(password[i]);
            if (position == k_alphabet_size) {
                prng_ok = false;
                continue;
            }
            symbol_seen[position] = true;
            if (!position_symbols[i][position]) {
                position_symbols[i][position] = true;
                ++position_distinct[i];
            }
        }
    }
    check(prng_ok, "PRNG-generated passwords stay inside the alphabet");
    check(any_different, "successive activations do not reuse the same password");
    bool every_position_varies = true;
    for (std::size_t i = 0; i < k_password_length; ++i)
        every_position_varies &= position_distinct[i] > 1;
    check(every_position_varies, "positions are distinct draws, not one repeated byte");
    bool dictionary_covered = true;
    for (std::size_t i = 0; i < k_alphabet_size; ++i)
        dictionary_covered &= symbol_seen[i];
    check(dictionary_covered, "sampling explores the whole alphabet");
}

void verifier_failure_cases() {
    random_source random{};
    constexpr char mixed[] = "aBcD23";
    credential_context context{};
    derive_spy &spy = context.spy;
    stored_credential record{};
    check(create_credential(mixed, sizeof(mixed) - 1, context_random, context_verifier, &context, &record),
          "credential created through an injected KDF");
    check(spy.calls == 1 && spy.salt_length == k_salt_bytes && spy.out_length == k_verifier_bytes,
          "KDF receives the full salt and verifier lengths");
    check(std::memcmp(spy.salt, record.salt, sizeof(record.salt)) == 0, "KDF uses the stored salt");
    check(std::strcmp(spy.password, "ABCD23") == 0 && spy.password_length == k_password_length,
          "KDF receives the normalized credential");

    spy.calls = 0;
    check(verify_credential(record, mixed, sizeof(mixed) - 1, spying_verifier, &spy),
          "verification through an injected KDF");
    check(spy.calls == 1 && spy.password_length == k_password_length, "verification derives the normalized credential");

    spy.fail = true;
    check(!verify_credential(record, mixed, sizeof(mixed) - 1, spying_verifier, &spy), "KDF failure never authorizes");
    check(!create_credential(mixed, sizeof(mixed) - 1, context_random, context_verifier, &context, &record),
          "KDF failure aborts credential creation");
    check(!record.valid, "KDF failure invalidates the previous credential");
    spy.fail = false;

    check(!verify_credential(record, mixed, sizeof(mixed) - 1, nullptr, nullptr), "missing KDF is rejected");
    check(!create_credential(mixed, sizeof(mixed) - 1, deterministic_random, nullptr, &random, &record),
          "credential creation without a KDF is rejected");
    check(!create_credential(mixed, sizeof(mixed) - 1, nullptr, test_verifier, &random, &record),
          "credential creation without an RNG is rejected");

    stored_credential unset{};
    check(!verify_credential(unset, mixed, sizeof(mixed) - 1, test_verifier, nullptr),
          "uninitialized credential never verifies");
    stored_credential disabled = record;
    disabled.valid = false;
    check(!verify_credential(disabled, mixed, sizeof(mixed) - 1, test_verifier, nullptr),
          "valid flag gates verification");

    // The comparison must consume every verifier byte: a prefix-only or
    // short-circuit compare would accept one of these tampered copies.
    for (std::size_t i = 0; i < k_verifier_bytes; ++i) {
        stored_credential tampered = record;
        tampered.verifier[i] = static_cast<std::uint8_t>(tampered.verifier[i] ^ 0x01u);
        check(!verify_credential(tampered, mixed, sizeof(mixed) - 1, test_verifier, nullptr),
              "every verifier byte participates in the comparison");
    }
    stored_credential resalted = record;
    resalted.salt[0] = static_cast<std::uint8_t>(resalted.salt[0] ^ 0x01u);
    check(!verify_credential(resalted, mixed, sizeof(mixed) - 1, test_verifier, nullptr),
          "verifier is bound to the stored salt");

    char tight[k_password_length + 1]{};
    check(normalize_password("ABCD23", k_password_length, tight, sizeof(tight)), "exact output capacity accepted");
    char narrow[k_password_length]{};
    check(!normalize_password("ABCD23", k_password_length, narrow, sizeof(narrow)),
          "one-byte-short output capacity rejected");
}

void throttle_cases() {
    rate_limit_state state{};
    const rate_limit_policy policy{3, 100, 20};
    record_auth_failure(state, 10, policy);
    check(!rate_limited(state, 10, policy), "N-2 failures not limited");
    record_auth_failure(state, 11, policy);
    check(!rate_limited(state, 11, policy), "N-1 failures not limited");
    record_auth_failure(state, 12, policy);
    check(rate_limited(state, 12, policy), "N failures start cooldown");
    check(rate_limited(state, 31, policy), "cooldown still applies before boundary");
    check(!rate_limited(state, 32, policy), "cooldown expires at boundary");
    record_auth_failure(state, 132, policy);
    record_auth_failure(state, 132, policy);
    record_auth_failure(state, 132, policy);
    check(rate_limited(state, 132, policy), "throttle recovers and can trigger again");
    record_auth_failure(state, 133, policy);
    check(rate_limited(state, 133, policy), "N+1 failure remains within cooldown");
    clear_rate_limit(state);
    check(!rate_limited(state, 132, policy) && state.failures == 0, "explicit lifecycle reset");

    rate_limit_state window{};
    record_auth_failure(window, 50, policy);
    record_auth_failure(window, 50 + policy.window_us - 1, policy);
    check(window.failures == 2 && !rate_limited(window, 50 + policy.window_us - 1, policy), "window N-1 boundary");
    record_auth_failure(window, 50 + policy.window_us, policy);
    check(window.failures == 1 && !rate_limited(window, 50 + policy.window_us, policy),
          "window N boundary resets interval");
    record_auth_failure(window, 50 + policy.window_us + 1, policy);
    check(window.failures == 2 && !rate_limited(window, 50 + policy.window_us + 1, policy),
          "window N+1 remains same interval");

    const rate_limit_policy invalid_policies[] = {
        {0, policy.window_us, policy.cooldown_us},
        {policy.max_failures, 0, policy.cooldown_us},
        {policy.max_failures, policy.window_us, 0},
    };
    for (const auto &invalid : invalid_policies) {
        check(!valid_rate_limit_policy(invalid), "degenerate rate policy rejected");
        check(rate_limited(window, 0, invalid), "degenerate rate policy blocks authentication");
    }
    // Fail closed at every entry point: a degenerate policy records no failure
    // state and clearing local state cannot re-open authentication.
    rate_limit_state frozen{};
    record_auth_failure(frozen, 500, invalid_policies[1]);
    check(frozen.failures == 0 && !frozen.window_active && frozen.window_started_us == 0,
          "degenerate policy records no failure state");
    clear_rate_limit(frozen);
    check(rate_limited(frozen, 42, invalid_policies[2]), "clearing state cannot bypass a degenerate policy");
    check(valid_rate_limit_policy(policy), "positive rate policy accepted");
}

void throttle_time_cases() {
    // A single-failure budget trips on the first failure: N = 1 boundary.
    const rate_limit_policy single{1, 1000, 500};
    rate_limit_state state{};
    record_auth_failure(state, 7, single);
    check(rate_limited(state, 7, single), "budget of one trips on the first failure");
    check(rate_limited(state, 7 + single.cooldown_us - 1, single), "cooldown holds one tick before expiry");
    check(!rate_limited(state, 7 + single.cooldown_us, single), "cooldown releases exactly at expiry");

    // A cooldown that would overflow the clock must saturate, never wrap into
    // the past and free the budget immediately.
    const std::uint64_t clock_max = std::numeric_limits<std::uint64_t>::max();
    rate_limit_state saturated{};
    record_auth_failure(saturated, clock_max - single.cooldown_us + 1, single);
    check(saturated.cooldown_until_us == clock_max, "overflowing cooldown clamps to the clock limit");
    check(rate_limited(saturated, clock_max - 1, single), "cooldown saturates instead of wrapping");
    check(!rate_limited(saturated, clock_max, single), "saturated cooldown still expires");

    // A clock that jumps backwards restarts the window instead of locking the
    // peer out for an unknown duration.
    const rate_limit_policy policy{2, 100, 10};
    rate_limit_state backwards{};
    record_auth_failure(backwards, 1000, policy);
    record_auth_failure(backwards, 500, policy);
    check(!rate_limited(backwards, 500, policy) && backwards.failures == 1,
          "backward clock restarts the window without phantom cooldown");

    // Attempts made during the cooldown neither accumulate nor extend it.
    rate_limit_state held{};
    record_auth_failure(held, 10, single);
    const std::uint64_t until = held.cooldown_until_us;
    record_auth_failure(held, 11, single);
    check(held.cooldown_until_us == until && held.failures == 0,
          "attempts during cooldown neither extend nor accumulate");
    check(rate_limited(held, until - 1, single) && !rate_limited(held, until, single), "cooldown window is unchanged");

    // After the cooldown the peer gets the full budget again, so recovery is by
    // time and not a permanent lockout: one failure must not relock immediately.
    const rate_limit_policy pair{2, 1000, 500};
    rate_limit_state recovered{};
    record_auth_failure(recovered, 100, pair);
    record_auth_failure(recovered, 100, pair);
    check(rate_limited(recovered, 100, pair), "budget of two trips exactly at N");
    const std::uint64_t release = 100 + pair.cooldown_us;
    record_auth_failure(recovered, release, pair);
    check(!rate_limited(recovered, release, pair), "one failure after cooldown does not relock");
    record_auth_failure(recovered, release, pair);
    check(rate_limited(recovered, release, pair), "post-cooldown budget is full again at N");
}

void session_cases() {
    random_source random{};
    session slots[2]{};
    sessions table(slots, 2, deterministic_random, &random);
    std::uint8_t first[k_session_token_bytes]{};
    std::uint8_t second[k_session_token_bytes]{};
    check(table.create(100, 10, 7, first, sizeof(first)), "first session created");
    check(table.authorize(first, sizeof(first), 100, 7), "session authorized in generation");
    check(!table.authorize(first, sizeof(first), 100, 8), "prior activation generation rejected");
    check(!table.authorize(first, sizeof(first), 110, 7), "session expires at deadline");
    check(table.create(110, 10, 8, second, sizeof(second)), "expired slot reusable");
    check(!table.authorize(first, sizeof(first), 110, 8), "expired token not reused");
    check(table.create(111, 10, 8, first, sizeof(first)), "second active slot can be allocated");
    check(!table.create(112, 10, 8, first, sizeof(first)), "full session storage fails explicitly");
    check(table.revoke(first, sizeof(first)), "one session can be revoked independently");
    check(!table.authorize(first, sizeof(first), 112, 8), "individually revoked token is rejected");
    check(table.authorize(second, sizeof(second), 112, 8), "individual logout preserves another session");
    check(!table.revoke(first, sizeof(first)), "revoking an absent token is reported");
    check(!table.revoke(first, sizeof(first) - 1), "short logout token is rejected");
    check(!table.revoke(nullptr, 0), "null logout token is rejected");
    table.revoke_all();
    check(table.size() == 0, "revoke clears sessions");
    check(!table.authorize(second, sizeof(second), 113, 8), "revoked token rejected");
    check(!table.create(1, UINT64_MAX, 1, first, sizeof(first)), "expiry overflow rejected");
    check(!table.create(1, 1, 1, first, k_session_token_bytes - 1), "short token output rejected");
    random.fail = true;
    std::memset(first, 0xA5, sizeof(first));
    check(!table.create(114, 10, 8, first, sizeof(first)), "session RNG failure rejected");
    bool token_cleared = true;
    for (std::uint8_t byte : first)
        token_cleared &= byte == 0;
    check(token_cleared, "failed session creation clears token output");
}

void session_boundary_cases() {
    // A repeated RNG draw must never issue the same live token twice.
    std::uint8_t repeated = 0x5Au;
    session pair[2]{};
    sessions table(pair, 2, fixed_random, &repeated);
    std::uint8_t first[k_session_token_bytes]{};
    std::uint8_t second[k_session_token_bytes]{};
    check(table.create(10, 50, 3, first, sizeof(first)), "session with a fixed token is created");
    std::memset(second, 0xA5, sizeof(second));
    check(!table.create(10, 50, 3, second, sizeof(second)), "duplicate active token is refused");
    bool cleared = true;
    for (std::size_t i = 0; i < sizeof(second); ++i)
        cleared &= second[i] == 0;
    check(cleared, "refused token output is cleared");
    check(table.size() == 1 && table.authorize(first, sizeof(first), 10, 3),
          "refusal keeps the original session usable");

    // Authorization compares the whole token and the exact length.
    std::uint8_t last_byte[k_session_token_bytes]{};
    std::memcpy(last_byte, first, sizeof(last_byte));
    last_byte[k_session_token_bytes - 1] = static_cast<std::uint8_t>(last_byte[k_session_token_bytes - 1] ^ 0x01u);
    check(!table.authorize(last_byte, sizeof(last_byte), 10, 3), "token differing in the last byte rejected");
    std::uint8_t first_byte[k_session_token_bytes]{};
    std::memcpy(first_byte, first, sizeof(first_byte));
    first_byte[0] = static_cast<std::uint8_t>(first_byte[0] ^ 0x01u);
    check(!table.authorize(first_byte, sizeof(first_byte), 10, 3), "token differing in the first byte rejected");
    std::uint8_t longer[k_session_token_bytes + 1]{};
    std::memcpy(longer, first, k_session_token_bytes);
    check(!table.authorize(longer, sizeof(longer), 10, 3), "token with an extra byte rejected");
    check(!table.authorize(first, k_session_token_bytes - 1, 10, 3), "truncated token rejected");
    check(!table.authorize(nullptr, k_session_token_bytes, 10, 3), "missing token rejected");

    std::uint8_t output[k_session_token_bytes]{};
    check(!table.create(10, 0, 3, output, sizeof(output)), "zero lifetime session rejected");

    // Missing or empty storage must fail closed instead of touching memory.
    sessions missing(nullptr, 4, fixed_random, &repeated);
    check(!missing.create(10, 50, 3, output, sizeof(output)), "missing storage refuses creation");
    check(missing.size() == 0 && !missing.authorize(output, sizeof(output), 10, 3),
          "missing storage authorizes nothing");
    missing.revoke_all();
    session none[1]{};
    sessions empty(none, 0, fixed_random, &repeated);
    check(!empty.create(10, 50, 3, output, sizeof(output)) && empty.size() == 0, "zero capacity refuses sessions");

    // A stale table handed by the caller must not survive construction.
    session stale[2]{};
    std::uint8_t forged[k_session_token_bytes]{};
    for (std::size_t i = 0; i < 2; ++i) {
        stale[i].active = true;
        stale[i].expires_at_us = std::numeric_limits<std::uint64_t>::max();
        stale[i].generation = 9;
        std::memset(stale[i].token, 0x11 + static_cast<int>(i), sizeof(stale[i].token));
    }
    std::memcpy(forged, stale[0].token, sizeof(forged));
    sessions cleaned(stale, 2, fixed_random, &repeated);
    check(cleaned.size() == 0 && !cleaned.authorize(forged, sizeof(forged), 1, 9),
          "constructor discards a stale session table");
}

void state_cases() {
    state_machine state;
    check(state.current() == mode::off && state.normal_firmware_allowed() && !state.portal_allowed(), "boot OFF");
    check(!state.apply(event::activate_local, false) && state.current() == mode::off,
          "unproven remote authorization rejected");
    check(state.apply(event::activate_local, true) && state.current() == mode::activating, "local activation admitted");
    check(!state.apply(event::activate_local, true), "duplicate activation rejected");
    check(!state.portal_allowed() && !state.normal_firmware_allowed(), "activation grants neither runtime");
    check(state.apply(event::activation_complete, false) && state.portal_allowed(),
          "activation completion enters ACTIVE");
    check(!state.normal_firmware_allowed(), "normal firmware suspended in ACTIVE");
    check(state.apply(event::exit_local, true) && state.exit_pending(), "local exit closes portal admission");
    check(!state.portal_allowed() && !state.normal_firmware_allowed(), "EXIT remains closed");
    check(!state.apply(event::activation_complete, true), "EXIT cannot return active");
    check(state.apply(event::exit_complete, false) && state.normal_firmware_allowed(),
          "only completed drain and restore returns normal runtime without reboot");
    check(!state.apply(event::exit_complete, false), "exit completion cannot be replayed");

    state_machine failed;
    check(failed.apply(event::activate_local, true), "second machine activation");
    check(failed.apply(event::activation_failed, false) && failed.exit_pending(),
          "activation failure stays closed until cleanup completes");
    state_machine rolled_back;
    check(rolled_back.apply(event::activate_local, true), "rollback machine activation");
    check(rolled_back.apply(event::activation_rolled_back, false) && rolled_back.current() == mode::off,
          "clean rollback returns OFF");
}

struct transition_expectation {
    mode from;
    event action;
    bool locally_authorized;
    mode to;
};

bool drive_to(state_machine &machine, mode target) {
    switch (target) {
    case mode::off:
        return true;
    case mode::activating:
        return machine.apply(event::activate_local, true);
    case mode::active:
        return machine.apply(event::activate_local, true) && machine.apply(event::activation_complete, false);
    case mode::exit:
        return machine.apply(event::activate_local, true) && machine.apply(event::activation_failed, false);
    }
    return false;
}

void check_runtime_predicates(const state_machine &machine) {
    const mode current = machine.current();
    check(machine.normal_firmware_allowed() == (current == mode::off), "normal firmware only runs in OFF");
    check(machine.portal_allowed() == (current == mode::active), "portal only runs in ACTIVE");
    check(machine.exit_pending() == (current == mode::exit), "EXIT requires a completed cleanup");
    check(!(machine.normal_firmware_allowed() && machine.portal_allowed()), "normal firmware and portal never coexist");
}

void state_transition_cases() {
    // Accepted transitions of the approved policy: local authorization is only
    // needed to start activation and to start the exit; completion, failure and
    // a proven-clean rollback are internal events.
    static constexpr transition_expectation k_accepted[] = {
        {mode::off, event::activate_local, true, mode::activating},
        {mode::activating, event::activation_complete, false, mode::active},
        {mode::activating, event::activation_complete, true, mode::active},
        {mode::activating, event::activation_failed, false, mode::exit},
        {mode::activating, event::activation_failed, true, mode::exit},
        {mode::activating, event::activation_rolled_back, false, mode::off},
        {mode::activating, event::activation_rolled_back, true, mode::off},
        {mode::activating, event::exit_local, true, mode::exit},
        {mode::active, event::exit_local, true, mode::exit},
        {mode::exit, event::exit_complete, false, mode::off},
        {mode::exit, event::exit_complete, true, mode::off},
    };
    static constexpr mode k_modes[] = {mode::off, mode::activating, mode::active, mode::exit};
    static constexpr event k_actions[] = {event::activate_local,    event::activation_complete,
                                          event::activation_failed, event::activation_rolled_back,
                                          event::exit_local,        event::exit_complete};
    static constexpr bool k_authorizations[] = {false, true};

    for (mode from : k_modes) {
        state_machine probe;
        check(drive_to(probe, from) && probe.current() == from, "state machine reaches the sweep source mode");
        check_runtime_predicates(probe);
        for (event action : k_actions) {
            for (bool authorized : k_authorizations) {
                state_machine machine;
                drive_to(machine, from);
                const transition_expectation *expected = nullptr;
                for (const transition_expectation &row : k_accepted) {
                    if (row.from == from && row.action == action && row.locally_authorized == authorized)
                        expected = &row;
                }
                const bool applied = machine.apply(action, authorized);
                if (expected != nullptr) {
                    check_transition(applied && machine.current() == expected->to, from, action, authorized);
                } else {
                    check_transition(!applied && machine.current() == from, from, action, authorized);
                }
            }
        }
    }

    // Every rejection leaves the mode untouched and the runtime predicates must
    // stay consistent after any accepted transition as well.
    state_machine exited;
    check(drive_to(exited, mode::exit), "machine reaches EXIT");
    for (event action : k_actions) {
        if (action == event::exit_complete)
            continue;
        for (bool authorized : k_authorizations) {
            state_machine machine;
            drive_to(machine, mode::exit);
            check_transition(!machine.apply(action, authorized) && machine.current() == mode::exit, mode::exit, action,
                             authorized);
        }
    }
}

} // namespace

int main() {
    credential_cases();
    generation_uniformity_cases();
    verifier_failure_cases();
    throttle_cases();
    throttle_time_cases();
    session_cases();
    session_boundary_cases();
    state_cases();
    state_transition_cases();
    std::printf("portal policy: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
