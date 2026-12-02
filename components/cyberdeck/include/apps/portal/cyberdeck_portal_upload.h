#pragma once

#include "apps/portal/cyberdeck_portal_fs.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace cyberdeck_portal::upload {

enum class status : std::uint8_t {
    ok,
    invalid_request,
    invalid_path,
    invalid_size,
    already_exists,
    no_space,
    io_error,
    source_error,
    short_source,
    long_source,
    size_mismatch,
    unsupported,
    /* Integrity (NEG-UP-DIG-01..04): the expected SHA-256 is mandatory and is
     * compared with a constant-time check before publishing. */
    missing_digest,
    invalid_digest,
    digest_mismatch,
    digest_error,
    /* Adapter-level refusals (the pure transaction never produces them). */
    unauthorized,
    busy,
};

/* Injected SHA-256 primitive. Production supplies the project's portable hash
 * (mbedtls on the ESP target); the host provides a vector-tested
 * implementation. The module never implements cryptography itself and never
 * trusts a client-computed digest: it recomputes over the received bytes. */
struct digest_ops {
    void *context = nullptr;
    bool (*start)(void *context) = nullptr;
    bool (*update)(void *context, const std::uint8_t *data, std::size_t length) = nullptr;
    bool (*finish)(void *context, std::uint8_t *out) = nullptr;
};

/* Full FAT capacity: FatFs stores the file size in a 32-bit unsigned DWORD
 * (FSIZE_t), so 0..0xFFFFFFFF is the whole domain. This is a filesystem limit,
 * not a product quota. */
inline constexpr std::uint64_t k_max_fat_file_size = 0xFFFFFFFFULL;
inline constexpr std::size_t k_temp_name_capacity = 32;
/* Bounded attempts to create a fresh exclusive staging name. */
inline constexpr unsigned k_max_temp_attempts = 8;

/* Source stream of the accepted body: fills at most `capacity` bytes, sets
 * `*read` and returns a status. `*read == 0` with status ok is EOF. */
using source_read = status (*)(void *context, std::uint8_t *buffer, std::size_t capacity, std::size_t *read);

/* File seam that the FAT VFS adapter can implement. Handles are opaque and
 * `root` is a borrowed root handle. There is no seek, append or truncate
 * callback: the staging file is always written from offset 0.
 *
 * `publish_no_replace` must be an atomic no-clobber operation for the backend
 * it is implemented on (FatFs provides it through a direct rename in this
 * version); this seam makes no claim about other filesystems or about
 * atomicity against power loss/card removal. `close_verified` must report the
 * size observed from the staging file's own handle (fstat) and always consume
 * the handle. `remove` is only ever called for the staging name created by this
 * transaction. */
struct file_ops {
    void *context = nullptr;
    status (*open_parent)(void *context, void *root, std::string_view directory, void **out_parent) = nullptr;
    void (*close_parent)(void *context, void *parent) = nullptr;
    /* Optional early check only: it is never the no-clobber guarantee. */
    bool (*target_exists)(void *context, void *parent, std::string_view name) = nullptr;
    status (*create_exclusive)(void *context, void *parent, std::string_view name, void **out_file) = nullptr;
    status (*write)(void *context, void *file, const std::uint8_t *bytes, std::size_t length,
                    std::size_t *written) = nullptr;
    status (*sync)(void *context, void *file) = nullptr;
    status (*close_verified)(void *context, void *file, std::uint64_t *size) = nullptr;
    status (*publish_no_replace)(void *context, void *parent, std::string_view temp_name,
                                 std::string_view target_name) = nullptr;
    status (*remove)(void *context, void *parent, std::string_view name) = nullptr;
};

/* Canonical authenticated-envelope form: exactly 64 lowercase hex digits
 * (`[0-9a-f]{64}`), no spaces/`0x`/NUL. Returns false for anything else,
 * including uppercase; no silent normalization. */
bool parse_sha256_hex(std::string_view hex, std::uint8_t out[32]) noexcept;

struct outcome {
    status final_status = status::invalid_request;
    std::uint64_t written = 0;
    bool published = false;
    bool temp_removed = false;
};

/* Whole-file upload from offset 0 into `directory` with the exact
 * `target_name`. `declared_size` must be 0..0xFFFFFFFF (FSIZE_t domain);
 * values above are refused before any staging file exists. The body is
 * streamed through the caller-owned fixed buffer, so memory does not grow with
 * the declared size. The staging file is fresh/exclusive in the target's
 * parent, never the target itself, and it is removed on every failure. */
status receive(void *root, std::string_view directory, std::string_view target_name, std::uint64_t declared_size,
               std::string_view expected_sha256_hex, const digest_ops &digest, std::uint8_t *buffer,
               std::size_t buffer_capacity, source_read read, void *read_context, const file_ops &ops, outcome &result);

} // namespace cyberdeck_portal::upload
