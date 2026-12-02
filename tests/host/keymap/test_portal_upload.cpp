#include "apps/portal/cyberdeck_portal_upload.h"

#include "hash_shim/sha256_host.h"

#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace {

using cyberdeck_portal::upload::file_ops;
using cyberdeck_portal::upload::outcome;
using cyberdeck_portal::upload::source_read;
using cyberdeck_portal::upload::status;

int failures = 0;
#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

struct fake_file {
    std::uint64_t declared = 0;
    std::uint64_t served = 0;
    std::size_t chunk = 0;
    std::uint64_t eof_after = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t error_after = std::numeric_limits<std::uint64_t>::max();
    std::string body; /* optional explicit body (used by the NIST end-to-end vectors) */
    bool short_eof = false;
    bool long_source = false;
    bool oversized_read = false;
    bool source_error = false;
    bool mutate_last_byte = false;
};

status fake_read(void *context, std::uint8_t *buffer, std::size_t capacity, std::size_t *read) {
    auto *source = static_cast<fake_file *>(context);
    *read = 0;
    if (source->source_error)
        return status::source_error;
    if (source->served >= source->error_after)
        return status::source_error;
    if (source->oversized_read) {
        *read = capacity + 1;
        return status::ok;
    }
    if (source->short_eof || source->served >= source->eof_after)
        return status::ok;
    if (source->served == source->declared) {
        if (source->long_source) {
            *read = 1;
            buffer[0] = 'x';
            ++source->served;
        }
        return status::ok;
    }
    std::uint64_t remaining = source->declared - source->served;
    if (source->eof_after - source->served < remaining)
        remaining = source->eof_after - source->served;
    if (source->error_after - source->served < remaining)
        remaining = source->error_after - source->served;
    const std::size_t wanted = source->chunk == 0 ? capacity : source->chunk;
    auto amount = static_cast<std::uint64_t>(wanted) < remaining ? wanted : remaining;
    if (!source->body.empty()) {
        if (source->served >= source->body.size())
            return status::ok; /* body exhausted before declared size: short source */
        const auto available = static_cast<std::uint64_t>(source->body.size() - source->served);
        if (available < amount)
            amount = available;
        std::memcpy(buffer, source->body.data() + source->served, static_cast<std::size_t>(amount));
    } else {
        std::memset(buffer, 'u', static_cast<std::size_t>(amount));
    }
    source->served += amount;
    if (source->mutate_last_byte && source->served == source->declared && amount > 0)
        buffer[amount - 1] = 'v'; /* same declared length, one byte different */
    *read = static_cast<std::size_t>(amount);
    return status::ok;
}

/* Deterministic 32-byte pattern used by the counting digest double. */
void counting_digest_bytes(std::uint64_t count, std::uint8_t out[32]) {
    for (std::size_t index = 0; index < 32; ++index) {
        const auto shift = static_cast<unsigned>((index % 8) * 8);
        out[index] = static_cast<std::uint8_t>((count >> shift) ^ static_cast<std::uint8_t>(index * 7 + 1));
    }
}

struct digest_harness {
    bool use_real = true;
    bool fail_start = false;
    bool fail_update = false;
    bool fail_finish = false;
    cyberdeck_host::sha256 real{};
    std::uint64_t counted = 0;
    std::uint64_t hashed_bytes = 0;
    std::size_t start_calls = 0;
    std::size_t update_calls = 0;
    std::size_t finish_calls = 0;

    static digest_harness *self(void *context) {
        return static_cast<digest_harness *>(context);
    }

    static bool start(void *context) {
        auto *harness = self(context);
        ++harness->start_calls;
        harness->hashed_bytes = 0;
        if (harness->fail_start)
            return false;
        if (harness->use_real)
            cyberdeck_host::sha256_init(harness->real);
        harness->counted = 0;
        return true;
    }

    static bool update(void *context, const std::uint8_t *data, std::size_t length) {
        auto *harness = self(context);
        ++harness->update_calls;
        if (harness->fail_update)
            return false;
        if (harness->use_real)
            cyberdeck_host::sha256_update(harness->real, data, length);
        else
            harness->counted += length;
        harness->hashed_bytes += length;
        return true;
    }

    static bool finish(void *context, std::uint8_t *out) {
        auto *harness = self(context);
        ++harness->finish_calls;
        if (harness->fail_finish)
            return false;
        if (harness->use_real)
            cyberdeck_host::sha256_final(harness->real, out);
        else
            counting_digest_bytes(harness->counted, out);
        return true;
    }

    cyberdeck_portal::upload::digest_ops ops() {
        cyberdeck_portal::upload::digest_ops value{};
        value.context = this;
        value.start = start;
        value.update = update;
        value.finish = finish;
        return value;
    }
};

std::string hex_of(const std::uint8_t bytes[32]) {
    static const char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (std::size_t index = 0; index < 32; ++index) {
        hex.push_back(digits[bytes[index] >> 4]);
        hex.push_back(digits[bytes[index] & 0x0F]);
    }
    return hex;
}

/* Expected SHA-256 of the deterministic body the fake source produces. */
void expected_real_digest(std::uint64_t declared, bool mutate_last_byte, std::uint8_t out[32]) {
    cyberdeck_host::sha256 context{};
    cyberdeck_host::sha256_init(context);
    std::uint8_t chunk[4096];
    std::memset(chunk, 'u', sizeof(chunk));
    std::uint64_t remaining = declared;
    while (remaining > 0) {
        const auto amount = remaining < sizeof(chunk) ? static_cast<std::size_t>(remaining) : sizeof(chunk);
        if (mutate_last_byte && amount == remaining)
            chunk[amount - 1] = 'v';
        cyberdeck_host::sha256_update(context, chunk, amount);
        remaining -= amount;
    }
    cyberdeck_host::sha256_final(context, out);
}

struct fake_ops {
    bool target_present = false;
    bool target_exists_checked = false;
    std::string existing_temp; /* when it matches a candidate, creation collides */
    std::size_t temp_collisions = 0;
    std::size_t collide_limit = 0; /* first N staging candidates collide */
    status create_status = status::ok;
    std::string staging;
    std::string removed;
    std::string published_temp;
    std::string published_target;
    std::uint64_t bytes_written = 0;
    std::uint64_t verified_size_override = std::numeric_limits<std::uint64_t>::max();
    std::size_t partial_write = 0; /* 0 = full write */
    bool zero_write = false;
    bool oversized_write = false;
    status write_status = status::ok;
    status sync_status = status::ok;
    status close_status = status::ok;
    status publish_status = status::ok;
    status remove_status = status::ok;
    std::size_t close_calls = 0;
    std::size_t sync_calls = 0;
    std::size_t publish_calls = 0;
    int parent_opens = 0;
    int parent_closes = 0;
    unsigned sequence = 0;
    unsigned remove_sequence = 0;
    unsigned parent_close_sequence = 0;

    static fake_ops *self(void *context) {
        return static_cast<fake_ops *>(context);
    }

    static status open_parent(void *context, void *, std::string_view, void **out) {
        auto *ops = self(context);
        ++ops->parent_opens;
        *out = ops;
        return status::ok;
    }

    static void close_parent(void *context, void *) {
        auto *ops = self(context);
        ops->parent_close_sequence = ++ops->sequence;
        ++ops->parent_closes;
    }

    static bool target_exists(void *context, void *, std::string_view) {
        auto *ops = self(context);
        ops->target_exists_checked = true;
        return ops->target_present;
    }

    static status create_exclusive(void *context, void *, std::string_view name, void **out) {
        auto *ops = self(context);
        if (ops->create_status != status::ok)
            return ops->create_status;
        if (ops->collide_limit != 0 && ops->temp_collisions < ops->collide_limit && name.rfind(".upload.", 0) == 0) {
            ++ops->temp_collisions;
            return status::already_exists;
        }
        if (!ops->existing_temp.empty() && name == ops->existing_temp) {
            ++ops->temp_collisions;
            return status::already_exists;
        }
        ops->staging.assign(name);
        *out = ops;
        return status::ok;
    }

    static status write(void *context, void *, const std::uint8_t *, std::size_t length, std::size_t *written) {
        auto *ops = self(context);
        if (ops->write_status != status::ok)
            return ops->write_status;
        if (ops->oversized_write) {
            *written = length + 1;
            return status::ok;
        }
        if (ops->zero_write) {
            *written = 0;
            return status::ok;
        }
        *written = ops->partial_write != 0 && ops->partial_write < length ? ops->partial_write : length;
        ops->bytes_written += *written;
        return status::ok;
    }

    static status sync(void *context, void *) {
        ++self(context)->sync_calls;
        return self(context)->sync_status;
    }

    static status close_verified(void *context, void *, std::uint64_t *size) {
        auto *ops = self(context);
        ++ops->close_calls;
        if (ops->close_status != status::ok)
            return ops->close_status;
        *size = ops->verified_size_override != std::numeric_limits<std::uint64_t>::max() ? ops->verified_size_override
                                                                                         : ops->bytes_written;
        return status::ok;
    }

    static status publish_no_replace(void *context, void *, std::string_view temp, std::string_view target) {
        auto *ops = self(context);
        ++ops->publish_calls;
        if (ops->publish_status != status::ok)
            return ops->publish_status;
        ops->published_temp.assign(temp);
        ops->published_target.assign(target);
        return status::ok;
    }

    static status remove(void *context, void *, std::string_view name) {
        auto *ops = self(context);
        if (ops->remove_status != status::ok)
            return ops->remove_status;
        ops->remove_sequence = ++ops->sequence;
        ops->removed.assign(name);
        return status::ok;
    }

    file_ops ops() {
        file_ops value{};
        value.context = this;
        value.open_parent = open_parent;
        value.close_parent = close_parent;
        value.target_exists = target_exists;
        value.create_exclusive = create_exclusive;
        value.write = write;
        value.sync = sync;
        value.close_verified = close_verified;
        value.publish_no_replace = publish_no_replace;
        value.remove = remove;
        return value;
    }
};

/* Runs one transaction with a source that serves exactly `declared` bytes in
 * `chunk`-sized pieces (0 = full buffer), without allocating per size. */
struct run_config {
    std::uint64_t declared = 0;
    std::size_t buffer_capacity = 512;
    std::size_t chunk = 0;
    std::uint64_t eof_after = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t error_after = std::numeric_limits<std::uint64_t>::max();
    bool short_eof = false;
    bool long_source = false;
    bool oversized_read = false;
    bool source_error = false;
    bool precheck = true;
    std::string body;
    std::string expected_hex_override; /* external oracle (NIST vector) when non-empty */
    enum class digest_mode { correct, mismatch, missing, malformed, start_fail, update_fail, finish_fail };
    digest_mode digest = digest_mode::correct;
    bool force_counting_digest = false;
};

outcome run_with_harness(const run_config &config, fake_ops &ops_impl, digest_harness &harness) {
    static int root = 0;
    std::vector<std::uint8_t> buffer(config.buffer_capacity, 0);
    fake_file source{};
    source.declared = config.declared;
    source.chunk = config.chunk;
    source.eof_after = config.eof_after;
    source.error_after = config.error_after;
    source.body = config.body;
    source.short_eof = config.short_eof;
    source.long_source = config.long_source;
    source.oversized_read = config.oversized_read;
    source.source_error = config.source_error;
    source.mutate_last_byte = config.digest == run_config::digest_mode::mismatch;

    /* A real SHA-256 over a multi-gigabyte body would take tens of seconds:
     * huge sizes use a counting double whose expected value is derived from
     * the byte count, while every realistic size verifies real vectors. */
    harness.use_real = !config.force_counting_digest && config.declared <= (1u << 20);
    std::uint8_t expected[32] = {};
    if (harness.use_real)
        expected_real_digest(config.declared, false, expected);
    else
        counting_digest_bytes(config.declared, expected);
    if (config.digest == run_config::digest_mode::mismatch)
        expected[31] = static_cast<std::uint8_t>(expected[31] ^ 0xFF); /* digest-only mutation */
    harness.fail_start = config.digest == run_config::digest_mode::start_fail;
    harness.fail_update = config.digest == run_config::digest_mode::update_fail;
    harness.fail_finish = config.digest == run_config::digest_mode::finish_fail;

    std::string expected_hex = config.expected_hex_override.empty() ? hex_of(expected) : config.expected_hex_override;
    if (config.digest == run_config::digest_mode::missing)
        expected_hex.clear();
    else if (config.digest == run_config::digest_mode::malformed)
        expected_hex = std::string(63, 'a');

    outcome result;
    file_ops ops = ops_impl.ops();
    if (!config.precheck)
        ops.target_exists = nullptr;
    (void)cyberdeck_portal::upload::receive(&root, "/docs", "movie.bin", config.declared, expected_hex, harness.ops(),
                                            buffer.data(), buffer.size(), fake_read, &source, ops, result);
    return result;
}

outcome run(const run_config &config, fake_ops &ops_impl) {
    digest_harness harness{};
    return run_with_harness(config, ops_impl, harness);
}

void test_sizes_at_the_chunk_boundary_and_extremes() {
    const std::uint64_t sizes[] = {0,
                                   1,
                                   511,
                                   512,
                                   513,
                                   static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()),
                                   0x80000000ULL,
                                   0xFFFFFFFFULL};
    for (const std::uint64_t declared : sizes) {
        run_config config{};
        config.declared = declared;
        /* Big sizes use a wide buffer: iterations stay in the thousands, not
         * billions, and no memory grows with the declared size. */
        config.buffer_capacity = declared > 1024 ? 1024 * 1024 : 512;
        fake_ops ops_impl{};
        const outcome result = run(config, ops_impl);
        CHECK(result.final_status == status::ok);
        CHECK(result.published);
        CHECK(result.written == declared);
        CHECK(ops_impl.bytes_written == declared);
        CHECK(ops_impl.staging == ".upload.1.tmp");
        CHECK(ops_impl.published_temp == ".upload.1.tmp");
        CHECK(ops_impl.published_target == "movie.bin");
        CHECK(ops_impl.removed.empty());
        CHECK(ops_impl.close_calls == 1);
        CHECK(ops_impl.parent_opens == 1 && ops_impl.parent_closes == 1);
    }
}

void test_fresh_exclusive_staging_survives_collisions() {
    run_config config{};
    config.declared = 10;
    fake_ops ops_impl{};
    ops_impl.existing_temp = ".upload.1.tmp";
    const outcome result = run(config, ops_impl);
    CHECK(result.final_status == status::ok);
    CHECK(ops_impl.temp_collisions == 1);
    CHECK(ops_impl.staging == ".upload.2.tmp");
    CHECK(ops_impl.published_temp == ".upload.2.tmp");
    CHECK(ops_impl.parent_opens == 1);
    CHECK(ops_impl.parent_closes == 1);
}

void test_existing_target_is_never_overwritten() {
    run_config config{};
    config.declared = 4;
    fake_ops ops_impl{};
    ops_impl.target_present = true;
    const outcome result = run(config, ops_impl);
    CHECK(result.final_status == status::already_exists);
    CHECK(!result.published);
    CHECK(ops_impl.staging.empty()); /* no staging file was created */
    CHECK(ops_impl.removed.empty());
    CHECK(ops_impl.target_exists_checked);
    CHECK(ops_impl.parent_opens == 1);
    CHECK(ops_impl.parent_closes == 1);

    /* The publish step itself may report the collision (no-clobber contract):
     * only our staging file is removed and the target is untouched. */
    fake_ops publish_collision{};
    publish_collision.publish_status = status::already_exists;
    const outcome collision = run(config, publish_collision);
    CHECK(collision.final_status == status::already_exists);
    CHECK(!collision.published);
    CHECK(collision.temp_removed);
    CHECK(publish_collision.removed == ".upload.1.tmp");
    CHECK(publish_collision.published_target.empty());
    CHECK(publish_collision.parent_opens == 1);
    CHECK(publish_collision.parent_closes == 1);
}

void test_temp_attempts_are_bounded_availability_not_a_file_cap() {
    run_config config{};
    config.declared = 10;

    fake_ops before_limit{};
    before_limit.collide_limit = cyberdeck_portal::upload::k_max_temp_attempts - 1;
    const outcome succeeded = run(config, before_limit);
    CHECK(succeeded.final_status == status::ok);
    CHECK(succeeded.published);
    CHECK(before_limit.temp_collisions == cyberdeck_portal::upload::k_max_temp_attempts - 1);
    CHECK(before_limit.staging == ".upload." + std::to_string(cyberdeck_portal::upload::k_max_temp_attempts) + ".tmp");
    CHECK(before_limit.parent_opens == 1);
    CHECK(before_limit.parent_closes == 1);

    fake_ops exhausted{};
    exhausted.collide_limit = cyberdeck_portal::upload::k_max_temp_attempts;
    const outcome blocked = run(config, exhausted);
    /* Availability only: a bounded number of staging-name collisions, not a
     * product cap on the accepted file size. */
    CHECK(blocked.final_status == status::already_exists);
    CHECK(!blocked.published);
    CHECK(blocked.written == 0);
    CHECK(exhausted.staging.empty());
    CHECK(exhausted.temp_collisions == cyberdeck_portal::upload::k_max_temp_attempts);
    CHECK(exhausted.removed.empty());
    CHECK(exhausted.parent_opens == 1);
    CHECK(exhausted.parent_closes == 1);

    /* The optional precheck is only an early reject; the publish step alone
     * must honor no-clobber when the callback is absent. */
    run_config no_precheck_config{};
    no_precheck_config.declared = 4;
    no_precheck_config.precheck = false;
    fake_ops no_precheck{};
    no_precheck.target_present = true; /* ignored without the callback */
    CHECK(run(no_precheck_config, no_precheck).final_status == status::ok);
    CHECK(!no_precheck.target_exists_checked);
    CHECK(no_precheck.parent_opens == 1);
    CHECK(no_precheck.parent_closes == 1);

    fake_ops publish_collision{};
    publish_collision.publish_status = status::already_exists;
    const outcome collision = run(no_precheck_config, publish_collision);
    CHECK(collision.final_status == status::already_exists);
    CHECK(!collision.published);
    CHECK(collision.temp_removed);
    CHECK(publish_collision.removed == ".upload.1.tmp");
    CHECK(publish_collision.parent_opens == 1);
    CHECK(publish_collision.parent_closes == 1);

    /* An adapter-side path/CP437 rejection is surfaced typed, the parent is
     * closed, and no staging file is removed because none was created. */
    fake_ops rejected{};
    rejected.create_status = status::invalid_path;
    const outcome invalid = run(config, rejected);
    CHECK(invalid.final_status == status::invalid_path);
    CHECK(!invalid.published);
    CHECK(rejected.staging.empty());
    CHECK(rejected.removed.empty());
    CHECK(rejected.parent_opens == 1);
    CHECK(rejected.parent_closes == 1);
    CHECK(rejected.close_calls == 0);
}

void test_short_and_long_sources_never_publish() {
    run_config short_config{};
    short_config.declared = 100;
    short_config.short_eof = true;
    fake_ops short_ops{};
    const outcome short_result = run(short_config, short_ops);
    CHECK(short_result.final_status == status::short_source);
    CHECK(!short_result.published);
    CHECK(short_result.temp_removed);
    CHECK(short_ops.removed == ".upload.1.tmp");
    CHECK(short_ops.published_target.empty());
    CHECK(short_result.written == 0);
    CHECK(short_ops.close_calls == 1);

    /* EOF after some bytes: the partial total is reported, the temp is removed
     * and nothing is published. */
    run_config partial_eof{};
    partial_eof.declared = 100;
    partial_eof.eof_after = 60;
    fake_ops partial_eof_ops{};
    const outcome partial_eof_result = run(partial_eof, partial_eof_ops);
    CHECK(partial_eof_result.final_status == status::short_source);
    CHECK(partial_eof_result.written == 60);
    CHECK(partial_eof_ops.bytes_written == 60);
    CHECK(!partial_eof_result.published);
    CHECK(partial_eof_result.temp_removed);
    CHECK(partial_eof_ops.removed == ".upload.1.tmp");
    CHECK(partial_eof_ops.close_calls == 1);

    run_config long_config{};
    long_config.declared = 8;
    long_config.long_source = true;
    fake_ops long_ops{};
    const outcome long_result = run(long_config, long_ops);
    CHECK(long_result.final_status == status::long_source);
    CHECK(long_result.written == 8);
    CHECK(!long_result.published);
    CHECK(long_result.temp_removed);
    /* The excess byte is detected before it is written. */
    CHECK(long_ops.bytes_written == 8);
    CHECK(long_ops.close_calls == 1);

    /* A declared-empty body that still sends a byte is a long source and must
     * not publish an empty file. */
    run_config empty_long{};
    empty_long.declared = 0;
    empty_long.long_source = true;
    fake_ops empty_long_ops{};
    const outcome empty_long_result = run(empty_long, empty_long_ops);
    CHECK(empty_long_result.final_status == status::long_source);
    CHECK(empty_long_result.written == 0);
    CHECK(empty_long_ops.bytes_written == 0);
    CHECK(!empty_long_result.published);
    CHECK(empty_long_result.temp_removed);
    CHECK(empty_long_ops.close_calls == 1);

    run_config oversized{};
    oversized.declared = 8;
    oversized.oversized_read = true;
    fake_ops oversized_ops{};
    CHECK(run(oversized, oversized_ops).final_status == status::io_error);
    CHECK(oversized_ops.removed == ".upload.1.tmp");
    CHECK(oversized_ops.close_calls == 1);

    run_config source_error{};
    source_error.declared = 8;
    source_error.source_error = true;
    fake_ops source_error_ops{};
    CHECK(run(source_error, source_error_ops).final_status == status::source_error);
    CHECK(source_error_ops.removed == ".upload.1.tmp");
    CHECK(source_error_ops.close_calls == 1);

    /* A source error after some bytes preserves the partial total and removes
     * only the staging file. */
    run_config partial_error{};
    partial_error.declared = 100;
    partial_error.error_after = 60;
    fake_ops partial_error_ops{};
    const outcome partial_error_result = run(partial_error, partial_error_ops);
    CHECK(partial_error_result.final_status == status::source_error);
    CHECK(partial_error_result.written == 60);
    CHECK(partial_error_ops.bytes_written == 60);
    CHECK(!partial_error_result.published);
    CHECK(partial_error_result.temp_removed);
    CHECK(partial_error_ops.close_calls == 1);
}

void test_write_sync_close_and_publish_failures_are_fail_closed() {
    const auto expect_failure = [](status injected, status expected, bool from_write = true) {
        run_config config{};
        config.declared = 16;
        fake_ops ops_impl{};
        if (from_write)
            ops_impl.write_status = injected;
        else
            ops_impl.sync_status = injected;
        const outcome result = run(config, ops_impl);
        CHECK(result.final_status == expected);
        CHECK(!result.published);
        CHECK(result.temp_removed);
        CHECK(ops_impl.removed == ".upload.1.tmp");
        CHECK(ops_impl.published_target.empty());
        CHECK(ops_impl.close_calls == 1);
        CHECK(result.written == (from_write ? 0 : 16));
    };
    expect_failure(status::no_space, status::no_space);
    expect_failure(status::io_error, status::io_error);
    expect_failure(status::io_error, status::io_error, false);

    run_config config{};
    config.declared = 16;

    fake_ops partial{};
    partial.partial_write = 3;
    const outcome partial_result = run(config, partial);
    CHECK(partial_result.final_status == status::io_error);
    CHECK(partial_result.written == 0);
    CHECK(!partial_result.published);
    CHECK(partial_result.temp_removed);
    CHECK(partial.close_calls == 1);

    fake_ops zero{};
    zero.zero_write = true;
    const outcome zero_result = run(config, zero);
    CHECK(zero_result.final_status == status::io_error);
    CHECK(zero_result.written == 0);
    CHECK(zero.close_calls == 1);

    fake_ops oversized{};
    oversized.oversized_write = true;
    const outcome oversized_result = run(config, oversized);
    CHECK(oversized_result.final_status == status::io_error);
    CHECK(oversized_result.written == 0);
    CHECK(oversized.close_calls == 1);

    fake_ops close_fails{};
    close_fails.close_status = status::io_error;
    const outcome close_result = run(config, close_fails);
    CHECK(close_result.final_status == status::io_error);
    CHECK(close_result.written == 16);
    CHECK(close_fails.close_calls == 1); /* no second close after a failed close */

    fake_ops wrong_size{};
    wrong_size.verified_size_override = 15;
    const outcome mismatch = run(config, wrong_size);
    CHECK(mismatch.final_status == status::size_mismatch);
    CHECK(mismatch.written == 16);
    CHECK(mismatch.temp_removed);
    CHECK(wrong_size.removed == ".upload.1.tmp");
    CHECK(wrong_size.close_calls == 1);

    fake_ops longer_than_declared{};
    longer_than_declared.verified_size_override = 17;
    CHECK(run(config, longer_than_declared).final_status == status::size_mismatch);
}

void test_domain_and_request_validation() {
    run_config too_large{};
    too_large.declared = 0x100000000ULL;
    fake_ops ops_impl{};
    const outcome result = run(too_large, ops_impl);
    CHECK(result.final_status == status::invalid_size);
    CHECK(ops_impl.parent_opens == 0);
    CHECK(ops_impl.staging.empty());

    run_config giant{};
    giant.declared = std::numeric_limits<std::uint64_t>::max();
    fake_ops giant_ops{};
    CHECK(run(giant, giant_ops).final_status == status::invalid_size);
    CHECK(giant_ops.parent_opens == 0);

    run_config zero_buffer{};
    zero_buffer.declared = 1;
    zero_buffer.buffer_capacity = 0;
    fake_ops zero_buffer_ops{};
    CHECK(run(zero_buffer, zero_buffer_ops).final_status == status::invalid_request);
    CHECK(zero_buffer_ops.parent_opens == 0);

    /* Empty buffer/source, null root, invalid names/paths and every required
     * callback missing are refused before any file is created. */
    static int root = 0;
    std::uint8_t byte = 0;
    fake_ops direct{};
    fake_file source{};
    outcome out;
    digest_harness dummy_digest{};
    const std::string valid_hex(64, '0');
    const auto expect_invalid = [&](void *root_value, std::string_view directory, std::string_view name,
                                    std::uint8_t *buffer_value, std::size_t capacity, source_read read_callback,
                                    const file_ops &ops) {
        direct.parent_opens = 0;
        direct.parent_closes = 0;
        outcome rejected;
        CHECK(cyberdeck_portal::upload::receive(root_value, directory, name, 1, valid_hex, dummy_digest.ops(),
                                                buffer_value, capacity, read_callback, &source, ops,
                                                rejected) == status::invalid_request);
        CHECK(direct.parent_opens == 0 && direct.parent_closes == 0);
        CHECK(rejected.written == 0 && !rejected.published && !rejected.temp_removed);
    };
    expect_invalid(&root, "/docs", "movie.bin", nullptr, 1, fake_read, direct.ops());
    expect_invalid(&root, "/docs", "movie.bin", &byte, 1, nullptr, direct.ops());
    expect_invalid(&root, "/docs", "movie.bin", &byte, 0, fake_read, direct.ops());
    expect_invalid(nullptr, "/docs", "movie.bin", &byte, 1, fake_read, direct.ops());
    expect_invalid(&root, "/docs", "", &byte, 1, fake_read, direct.ops());
    expect_invalid(&root, "/docs", ".", &byte, 1, fake_read, direct.ops());
    expect_invalid(&root, "/docs", "..", &byte, 1, fake_read, direct.ops());
    expect_invalid(&root, "/docs", "dir/movie.bin", &byte, 1, fake_read, direct.ops());
    expect_invalid(&root, "/docs", "back\\slash.bin", &byte, 1, fake_read, direct.ops());
    expect_invalid(&root, "/docs", std::string_view("bad\x01name", 8), &byte, 1, fake_read, direct.ops());
    expect_invalid(&root, "/docs", std::string_view("bad\x7fname", 8), &byte, 1, fake_read, direct.ops());
    expect_invalid(&root, "docs", "movie.bin", &byte, 1, fake_read, direct.ops());
    expect_invalid(&root, "/../escape", "movie.bin", &byte, 1, fake_read, direct.ops());

    const file_ops complete = direct.ops();
    file_ops missing = complete;
    missing.open_parent = nullptr;
    expect_invalid(&root, "/docs", "movie.bin", &byte, 1, fake_read, missing);
    missing = complete;
    missing.close_parent = nullptr;
    expect_invalid(&root, "/docs", "movie.bin", &byte, 1, fake_read, missing);
    missing = complete;
    missing.create_exclusive = nullptr;
    expect_invalid(&root, "/docs", "movie.bin", &byte, 1, fake_read, missing);
    missing = complete;
    missing.write = nullptr;
    expect_invalid(&root, "/docs", "movie.bin", &byte, 1, fake_read, missing);
    missing = complete;
    missing.sync = nullptr;
    expect_invalid(&root, "/docs", "movie.bin", &byte, 1, fake_read, missing);
    missing = complete;
    missing.close_verified = nullptr;
    expect_invalid(&root, "/docs", "movie.bin", &byte, 1, fake_read, missing);
    missing = complete;
    missing.publish_no_replace = nullptr;
    expect_invalid(&root, "/docs", "movie.bin", &byte, 1, fake_read, missing);
    missing = complete;
    missing.remove = nullptr;
    expect_invalid(&root, "/docs", "movie.bin", &byte, 1, fake_read, missing);
    CHECK(direct.parent_opens == 0 && direct.parent_closes == 0);

    /* A cleanup failure keeps the original error and reports the temp as not
     * removed (the caller can then surface the residual). */
    run_config source_error{};
    source_error.declared = 4;
    source_error.source_error = true;
    fake_ops cleanup_fails{};
    cleanup_fails.remove_status = status::io_error;
    const outcome residual = run(source_error, cleanup_fails);
    CHECK(residual.final_status == status::source_error);
    CHECK(!residual.temp_removed);
    CHECK(cleanup_fails.close_calls == 1);

    /* A close failure on a failure path preserves the original error and does
     * not attempt a second close; the temp is still removed by this module. */
    fake_ops source_close_fails{};
    source_close_fails.close_status = status::io_error;
    const outcome close_on_error = run(source_error, source_close_fails);
    CHECK(close_on_error.final_status == status::source_error);
    CHECK(close_on_error.temp_removed);
    CHECK(source_close_fails.removed == ".upload.1.tmp");
    CHECK(source_close_fails.close_calls == 1);
}

/* Regression: every failure after open_parent() must release the parent
 * handle exactly once (and still own/remove only the staging file). */
void test_parent_handle_is_released_exactly_once() {
    struct case_config {
        const char *name;
        status expected;
        bool create_staging;
        void (*setup)(fake_ops &);
        void (*setup_source)(run_config &);
    };
    const case_config cases[] = {
        {"success", status::ok, true, nullptr, nullptr},
        {"target_exists", status::already_exists, false, [](fake_ops &ops_impl) { ops_impl.target_present = true; },
         nullptr},
        {"source_error", status::source_error, true, nullptr, [](run_config &config) { config.source_error = true; }},
        {"short_source", status::short_source, true, nullptr, [](run_config &config) { config.short_eof = true; }},
        {"long_source", status::long_source, true, nullptr, [](run_config &config) { config.long_source = true; }},
        {"oversized_read", status::io_error, true, nullptr, [](run_config &config) { config.oversized_read = true; }},
        {"write_partial", status::io_error, true, [](fake_ops &ops_impl) { ops_impl.partial_write = 3; }, nullptr},
        {"write_zero", status::io_error, true, [](fake_ops &ops_impl) { ops_impl.zero_write = true; }, nullptr},
        {"write_oversized", status::io_error, true, [](fake_ops &ops_impl) { ops_impl.oversized_write = true; },
         nullptr},
        {"write_no_space", status::no_space, true, [](fake_ops &ops_impl) { ops_impl.write_status = status::no_space; },
         nullptr},
        {"sync_error", status::io_error, true, [](fake_ops &ops_impl) { ops_impl.sync_status = status::io_error; },
         nullptr},
        {"close_error", status::io_error, true, [](fake_ops &ops_impl) { ops_impl.close_status = status::io_error; },
         nullptr},
        {"size_mismatch", status::size_mismatch, true, [](fake_ops &ops_impl) { ops_impl.verified_size_override = 3; },
         nullptr},
        {"publish_exists", status::already_exists, true,
         [](fake_ops &ops_impl) { ops_impl.publish_status = status::already_exists; }, nullptr},
        {"publish_error", status::io_error, true,
         [](fake_ops &ops_impl) { ops_impl.publish_status = status::io_error; }, nullptr},
    };
    for (const auto &test_case : cases) {
        run_config config{};
        config.declared = 16;
        config.chunk = 8;
        if (test_case.setup_source != nullptr)
            test_case.setup_source(config);
        fake_ops ops_impl{};
        if (test_case.setup != nullptr)
            test_case.setup(ops_impl);
        const outcome result = run(config, ops_impl);
        if (result.final_status != test_case.expected)
            std::printf("FAIL parent cleanup case %s: %d\n", test_case.name, static_cast<int>(result.final_status));
        CHECK(result.final_status == test_case.expected);
        if (ops_impl.parent_opens != 1 || ops_impl.parent_closes != 1)
            std::printf("FAIL parent cleanup case %s: opens=%d closes=%d\n", test_case.name, ops_impl.parent_opens,
                        ops_impl.parent_closes);
        CHECK(ops_impl.parent_opens == 1);
        CHECK(ops_impl.parent_closes == 1);
        if (!test_case.create_staging) {
            CHECK(ops_impl.staging.empty());
            CHECK(ops_impl.removed.empty());
            continue;
        }
        CHECK(ops_impl.staging == ".upload.1.tmp");
        if (result.final_status == status::ok) {
            CHECK(result.published);
            CHECK(ops_impl.removed.empty());
        } else {
            CHECK(!result.published);
            CHECK(result.temp_removed);
            CHECK(ops_impl.removed == ".upload.1.tmp");
            CHECK(ops_impl.published_target.empty());
            CHECK(ops_impl.remove_sequence != 0);
            CHECK(ops_impl.remove_sequence < ops_impl.parent_close_sequence);
        }
    }
}

/* NEG-UP-DIG-01: the expected digest is mandatory and canonical before any
 * staging file exists; 64 zeros is well-formed, not "missing". */
void test_sha256_hex_contract_and_missing_digest() {
    std::uint8_t parsed[32] = {};
    CHECK(cyberdeck_portal::upload::parse_sha256_hex(std::string(64, '0'), parsed));
    for (std::size_t index = 0; index < 32; ++index)
        CHECK(parsed[index] == 0);
    CHECK(cyberdeck_portal::upload::parse_sha256_hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
                                                     parsed));
    CHECK(parsed[0] == 0xBA && parsed[31] == 0xAD);
    CHECK(!cyberdeck_portal::upload::parse_sha256_hex("", parsed));
    CHECK(!cyberdeck_portal::upload::parse_sha256_hex(std::string(63, 'a'), parsed));
    CHECK(!cyberdeck_portal::upload::parse_sha256_hex(std::string(65, 'a'), parsed));
    CHECK(!cyberdeck_portal::upload::parse_sha256_hex(std::string(64, 'A'), parsed));
    CHECK(!cyberdeck_portal::upload::parse_sha256_hex(std::string(64, ' '), parsed));
    CHECK(!cyberdeck_portal::upload::parse_sha256_hex("0x" + std::string(62, 'a'), parsed));
    CHECK(!cyberdeck_portal::upload::parse_sha256_hex(std::string(63, 'a') + "g", parsed));
    CHECK(!cyberdeck_portal::upload::parse_sha256_hex(std::string(64, '\0'), parsed));
    CHECK(!cyberdeck_portal::upload::parse_sha256_hex(std::string(64, '\x7f'), parsed));
    CHECK(!cyberdeck_portal::upload::parse_sha256_hex(std::string(64, 'a').c_str(), parsed) == false);

    run_config missing{};
    missing.declared = 4;
    missing.digest = run_config::digest_mode::missing;
    fake_ops missing_ops{};
    const outcome missing_result = run(missing, missing_ops);
    CHECK(missing_result.final_status == status::missing_digest);
    CHECK(!missing_ops.parent_opens && !missing_ops.parent_closes);
    CHECK(missing_ops.staging.empty() && missing_ops.removed.empty());

    run_config malformed{};
    malformed.declared = 4;
    malformed.digest = run_config::digest_mode::malformed;
    fake_ops malformed_ops{};
    const outcome malformed_result = run(malformed, malformed_ops);
    CHECK(malformed_result.final_status == status::invalid_digest);
    CHECK(!malformed_ops.parent_opens);
    CHECK(malformed_ops.staging.empty());

    /* 64 zeros is well-formed: it reaches the comparison and mismatches. */
    fake_ops zeros_ops{};
    outcome zeros_result;
    std::vector<std::uint8_t> buffer(64, 0);
    fake_file zeros_source{};
    zeros_source.declared = 4;
    digest_harness zeros_digest{};
    zeros_digest.use_real = false;
    static int root = 0;
    CHECK(cyberdeck_portal::upload::receive(&root, "/docs", "movie.bin", 4, std::string(64, '0'), zeros_digest.ops(),
                                            buffer.data(), buffer.size(), fake_read, &zeros_source, zeros_ops.ops(),
                                            zeros_result) == status::digest_mismatch);
    CHECK(zeros_result.temp_removed);
    CHECK(zeros_ops.removed == ".upload.1.tmp");
    CHECK(zeros_ops.published_target.empty());
}

/* Real vectors: the host SHA-256 double must match NIST strings, and the
 * module must verify them before publish. */
void test_real_sha256_vectors_and_same_length_mutation() {
    const struct {
        const char *text;
        const char *hex;
    } vectors[] = {
        {"", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
         "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
    };
    for (const auto &vector : vectors) {
        cyberdeck_host::sha256 context{};
        cyberdeck_host::sha256_init(context);
        cyberdeck_host::sha256_update(context, reinterpret_cast<const std::uint8_t *>(vector.text),
                                      std::strlen(vector.text));
        std::uint8_t digest[32] = {};
        cyberdeck_host::sha256_final(context, digest);
        CHECK(hex_of(digest) == vector.hex);
    }

    /* End-to-end external oracle: the module hashes a real NIST body and the
     * expected value is the published vector, not a digest generated by the
     * same primitive over the same bytes. */
    run_config exact{};
    exact.declared = 3;
    exact.buffer_capacity = 8;
    exact.body = "abc";
    exact.expected_hex_override = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    fake_ops exact_ops{};
    digest_harness exact_harness{};
    const outcome exact_result = run_with_harness(exact, exact_ops, exact_harness);
    CHECK(exact_result.final_status == status::ok);
    CHECK(exact_result.published && exact_result.written == 3);
    CHECK(exact_ops.publish_calls == 1);
    CHECK(exact_harness.start_calls == 1 && exact_harness.finish_calls == 1);
    CHECK(exact_harness.update_calls == 1 && exact_harness.hashed_bytes == 3);

    /* Same declared length, corrupted last payload byte, original NIST digest:
     * the server must recompute over the received bytes and fail before
     * sync/publish. (The existing mismatch case changes both body and expected
     * digest; this one isolates the payload corruption.) */
    run_config corrupted = exact;
    corrupted.body = "abd";
    fake_ops corrupted_ops{};
    digest_harness corrupted_harness{};
    const outcome corrupted_result = run_with_harness(corrupted, corrupted_ops, corrupted_harness);
    CHECK(corrupted_result.final_status == status::digest_mismatch);
    CHECK(!corrupted_result.published);
    CHECK(corrupted_result.temp_removed);
    CHECK(corrupted_ops.removed == ".upload.1.tmp");
    CHECK(corrupted_ops.sync_calls == 0 && corrupted_ops.publish_calls == 0);
    CHECK(corrupted_ops.parent_opens == 1 && corrupted_ops.parent_closes == 1);
    CHECK(corrupted_harness.finish_calls == 1 && corrupted_harness.hashed_bytes == 3);

    /* Same declared length, one byte different: digest_mismatch with staging
     * cleanup, no sync and no publish. */
    run_config config{};
    config.declared = 512;
    config.chunk = 128;
    config.digest = run_config::digest_mode::mismatch;
    fake_ops ops_impl{};
    const outcome result = run(config, ops_impl);
    CHECK(result.final_status == status::digest_mismatch);
    CHECK(!result.published);
    CHECK(result.temp_removed);
    CHECK(ops_impl.removed == ".upload.1.tmp");
    CHECK(ops_impl.published_target.empty());
    CHECK(ops_impl.publish_calls == 0);
    CHECK(ops_impl.sync_calls == 0); /* digest is checked before sync/publish */
    CHECK(ops_impl.close_calls == 1);
    CHECK(ops_impl.parent_opens == 1 && ops_impl.parent_closes == 1);

    /* Chunk boundaries with the correct real digest publish normally. */
    for (const std::size_t chunk : {static_cast<std::size_t>(1), static_cast<std::size_t>(511),
                                    static_cast<std::size_t>(512), static_cast<std::size_t>(513)}) {
        run_config boundary{};
        boundary.declared = 700;
        boundary.buffer_capacity = 1024;
        boundary.chunk = chunk;
        fake_ops boundary_ops{};
        const outcome boundary_result = run(boundary, boundary_ops);
        CHECK(boundary_result.final_status == status::ok);
        CHECK(boundary_result.published);
        CHECK(boundary_ops.publish_calls == 1);
    }
}

/* NEG-UP-DIG-04: empty body with its known constant digest. */
void test_zero_byte_digest() {
    run_config empty{};
    empty.declared = 0;
    fake_ops ops_impl{};
    const outcome result = run(empty, ops_impl);
    CHECK(result.final_status == status::ok);
    CHECK(result.published);
    CHECK(result.written == 0);
    CHECK(ops_impl.bytes_written == 0);
    CHECK(ops_impl.publish_calls == 1);

    /* The empty-body digest is the published SHA-256 constant, not a value
     * generated by the same primitive over the same empty input. */
    run_config literal{};
    literal.declared = 0;
    literal.expected_hex_override = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    fake_ops literal_ops{};
    digest_harness literal_harness{};
    const outcome literal_result = run_with_harness(literal, literal_ops, literal_harness);
    CHECK(literal_result.final_status == status::ok);
    CHECK(literal_result.published && literal_result.written == 0);
    CHECK(literal_ops.publish_calls == 1);
    CHECK(literal_harness.start_calls == 1 && literal_harness.finish_calls == 1);
    CHECK(literal_harness.update_calls == 0 && literal_harness.hashed_bytes == 0);

    /* Empty body with a wrong (counting) digest must not publish. */
    run_config wrong{};
    wrong.declared = 0;
    wrong.digest = run_config::digest_mode::mismatch;
    wrong.force_counting_digest = true;
    fake_ops wrong_ops{};
    CHECK(run(wrong, wrong_ops).final_status == status::digest_mismatch);
    CHECK(!wrong_ops.publish_calls);
    CHECK(wrong_ops.removed == ".upload.1.tmp");
}

/* Digest primitive failures are typed, clean the staging and never publish. */
void test_digest_primitive_failures() {
    const run_config::digest_mode modes[] = {run_config::digest_mode::start_fail, run_config::digest_mode::update_fail,
                                             run_config::digest_mode::finish_fail};
    for (const auto mode : modes) {
        run_config config{};
        config.declared = 32;
        config.digest = mode;
        fake_ops ops_impl{};
        digest_harness harness{};
        const outcome result = run_with_harness(config, ops_impl, harness);
        CHECK(result.final_status == status::digest_error);
        CHECK(!result.published);
        CHECK(result.temp_removed);
        CHECK(ops_impl.removed == ".upload.1.tmp");
        CHECK(ops_impl.sync_calls == 0); /* no sync/publish after a digest failure */
        CHECK(ops_impl.publish_calls == 0);
        CHECK(ops_impl.close_calls == 1);
        CHECK(ops_impl.parent_opens == 1 && ops_impl.parent_closes == 1);
        CHECK(harness.start_calls == 1);
        if (mode == run_config::digest_mode::start_fail) {
            CHECK(harness.update_calls == 0 && harness.finish_calls == 0);
            CHECK(harness.hashed_bytes == 0);
            CHECK(result.written == 0);
        } else if (mode == run_config::digest_mode::update_fail) {
            CHECK(harness.update_calls >= 1 && harness.finish_calls == 0);
            CHECK(harness.hashed_bytes == 0);
            CHECK(result.written == 0);
            CHECK(ops_impl.bytes_written == 32); /* the chunk was written before update failed */
        } else {
            CHECK(harness.update_calls >= 1 && harness.finish_calls == 1);
            CHECK(harness.hashed_bytes == 32);
            CHECK(result.written == 32);
        }
    }
}

/* Full-domain sizes use a counting digest double (real SHA-256 of 4 GiB is not
 * a host-unit budget). This proves the bounded plumbing and exactly which bytes
 * reached the digest callback; it does **not** claim a real SHA-256 at 4 GiB. */
void test_digest_covers_the_full_size_domain() {
    const std::uint64_t sizes[] = {0x80000000ULL, 0xFFFFFFFFULL};
    for (const std::uint64_t declared : sizes) {
        run_config config{};
        config.declared = declared;
        config.buffer_capacity = 1024 * 1024;
        fake_ops ops_impl{};
        digest_harness harness{};
        const outcome result = run_with_harness(config, ops_impl, harness);
        CHECK(result.final_status == status::ok);
        CHECK(result.published);
        CHECK(result.written == declared);
        CHECK(ops_impl.bytes_written == declared);
        CHECK(!harness.use_real); /* explicit counting double, not SHA-256 */
        CHECK(harness.start_calls == 1 && harness.finish_calls == 1);
        CHECK(harness.hashed_bytes == declared); /* exact bytes routed to the digest */
    }
}

} // namespace

int main() {
    test_sizes_at_the_chunk_boundary_and_extremes();
    test_fresh_exclusive_staging_survives_collisions();
    test_existing_target_is_never_overwritten();
    test_temp_attempts_are_bounded_availability_not_a_file_cap();
    test_short_and_long_sources_never_publish();
    test_write_sync_close_and_publish_failures_are_fail_closed();
    test_domain_and_request_validation();
    test_parent_handle_is_released_exactly_once();
    test_sha256_hex_contract_and_missing_digest();
    test_real_sha256_vectors_and_same_length_mutation();
    test_zero_byte_digest();
    test_digest_primitive_failures();
    test_digest_covers_the_full_size_domain();
    if (failures)
        return 1;
    std::puts("PASS: cyberdeck_portal_upload");
    return 0;
}
