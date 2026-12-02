#include "apps/portal/cyberdeck_portal_upload.h"

#include <cstdio>

namespace cyberdeck_portal::upload {
namespace {

bool valid_target_name(std::string_view name) {
    if (name.empty() || name == "." || name == "..")
        return false;
    for (const char character : name) {
        const auto byte = static_cast<unsigned char>(character);
        if (character == '/' || character == '\\' || byte < 0x20 || byte == 0x7F)
            return false;
    }
    return true;
}

bool constant_time_equal(const std::uint8_t *left, const std::uint8_t *right) {
    std::uint8_t difference = 0;
    for (std::size_t index = 0; index < 32; ++index)
        difference = static_cast<std::uint8_t>(difference | (left[index] ^ right[index]));
    return difference == 0;
}

int hex_value(char character) {
    if (character >= '0' && character <= '9')
        return character - '0';
    if (character >= 'a' && character <= 'f')
        return character - 'a' + 10;
    return -1;
}

bool required_ops(const file_ops &ops) {
    return ops.open_parent != nullptr && ops.close_parent != nullptr && ops.create_exclusive != nullptr &&
           ops.write != nullptr && ops.sync != nullptr && ops.close_verified != nullptr &&
           ops.publish_no_replace != nullptr && ops.remove != nullptr;
}

bool required_digest(const digest_ops &digest) {
    return digest.start != nullptr && digest.update != nullptr && digest.finish != nullptr;
}

void temp_name(char *out, std::size_t capacity, unsigned attempt) {
    (void)std::snprintf(out, capacity, ".upload.%u.tmp", attempt);
}

/* Removes only the staging file created by this transaction. */
void discard(const file_ops &ops, void *parent, std::string_view name, outcome &result) {
    result.temp_removed = ops.remove(ops.context, parent, name) == status::ok;
}

/* Every failure after open_parent() releases the parent exactly once; the
 * staging file is removed before the parent is closed. */
status fail(const file_ops &ops, void *parent, std::string_view staging, outcome &result, status error) {
    discard(ops, parent, staging, result);
    ops.close_parent(ops.context, parent);
    result.final_status = error;
    return error;
}

} // namespace

bool parse_sha256_hex(std::string_view hex, std::uint8_t out[32]) noexcept {
    if (out == nullptr || hex.size() != 64)
        return false;
    for (std::size_t index = 0; index < 32; ++index) {
        const int high = hex_value(hex[index * 2]);
        const int low = hex_value(hex[index * 2 + 1]);
        if (high < 0 || low < 0)
            return false;
        out[index] = static_cast<std::uint8_t>((high << 4) | low);
    }
    return true;
}

status receive(void *root, std::string_view directory, std::string_view target_name, std::uint64_t declared_size,
               std::string_view expected_sha256_hex, const digest_ops &digest, std::uint8_t *buffer,
               std::size_t buffer_capacity, source_read read, void *read_context, const file_ops &ops,
               outcome &result) {
    result = outcome{};
    if (root == nullptr || !fs::valid_path(directory) || !valid_target_name(target_name) || read == nullptr ||
        buffer == nullptr || buffer_capacity == 0 || !required_ops(ops) || !required_digest(digest))
        return result.final_status = status::invalid_request;
    if (expected_sha256_hex.empty())
        return result.final_status = status::missing_digest;
    std::uint8_t expected[32] = {};
    if (!parse_sha256_hex(expected_sha256_hex, expected))
        return result.final_status = status::invalid_digest;
    if (declared_size > k_max_fat_file_size)
        return result.final_status = status::invalid_size;

    void *parent = nullptr;
    status opened = ops.open_parent(ops.context, root, directory, &parent);
    if (opened != status::ok) {
        /* Nothing was created yet, so there is no parent handle to close. */
        return result.final_status = opened;
    }

    if (ops.target_exists != nullptr && ops.target_exists(ops.context, parent, target_name)) {
        ops.close_parent(ops.context, parent);
        return result.final_status = status::already_exists;
    }

    char staging[k_temp_name_capacity] = {};
    void *file = nullptr;
    status created = status::already_exists;
    for (unsigned attempt = 1; attempt <= k_max_temp_attempts; ++attempt) {
        temp_name(staging, sizeof(staging), attempt);
        file = nullptr;
        created = ops.create_exclusive(ops.context, parent, std::string_view(staging), &file);
        if (created != status::already_exists)
            break;
    }
    if (created != status::ok) {
        ops.close_parent(ops.context, parent);
        return result.final_status = created;
    }

    const auto staging_name = std::string_view(staging);
    /* The handle is always consumed by close_verified, including on failure. */
    const auto close_staging = [&] {
        std::uint64_t verified = 0;
        (void)ops.close_verified(ops.context, file, &verified);
    };
    if (!digest.start(digest.context)) {
        close_staging();
        return fail(ops, parent, staging_name, result, status::digest_error);
    }
    std::uint64_t written = 0;
    for (;;) {
        std::size_t got = 0;
        const status read_status = read(read_context, buffer, buffer_capacity, &got);
        if (read_status != status::ok) {
            close_staging();
            return fail(ops, parent, staging_name, result, read_status);
        }
        if (got > buffer_capacity) {
            close_staging();
            return fail(ops, parent, staging_name, result, status::io_error);
        }
        if (got == 0) {
            if (written != declared_size) {
                close_staging();
                return fail(ops, parent, staging_name, result,
                            written < declared_size ? status::short_source : status::long_source);
            }
            break;
        }
        if (written + got > declared_size) {
            close_staging();
            return fail(ops, parent, staging_name, result, status::long_source);
        }
        std::size_t put = 0;
        const status write_status = ops.write(ops.context, file, buffer, got, &put);
        if (write_status != status::ok) {
            close_staging();
            return fail(ops, parent, staging_name, result, write_status);
        }
        if (put != got) {
            /* Zero, short or oversized write: never retried, never published. */
            close_staging();
            return fail(ops, parent, staging_name, result, status::io_error);
        }
        if (!digest.update(digest.context, buffer, got)) {
            close_staging();
            return fail(ops, parent, staging_name, result, status::digest_error);
        }
        written += got;
        result.written = written;
    }

    std::uint8_t computed[32] = {};
    if (!digest.finish(digest.context, computed)) {
        close_staging();
        return fail(ops, parent, staging_name, result, status::digest_error);
    }
    if (!constant_time_equal(computed, expected)) {
        close_staging();
        return fail(ops, parent, staging_name, result, status::digest_mismatch);
    }

    const status sync_status = ops.sync(ops.context, file);
    if (sync_status != status::ok) {
        close_staging();
        return fail(ops, parent, staging_name, result, sync_status);
    }

    std::uint64_t verified_size = 0;
    const status close_status = ops.close_verified(ops.context, file, &verified_size);
    if (close_status != status::ok) {
        return fail(ops, parent, staging_name, result, close_status);
    }
    if (verified_size != declared_size) {
        return fail(ops, parent, staging_name, result, status::size_mismatch);
    }

    const status publish_status = ops.publish_no_replace(ops.context, parent, staging_name, target_name);
    if (publish_status != status::ok) {
        /* The target is never touched: only our staging file is removed. */
        return fail(ops, parent, staging_name, result, publish_status);
    }

    result.published = true;
    result.written = written;
    result.final_status = status::ok;
    ops.close_parent(ops.context, parent);
    return status::ok;
}

} // namespace cyberdeck_portal::upload
