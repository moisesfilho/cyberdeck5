#pragma once

#include "apps/portal/cyberdeck_portal_fs.h"
#include "apps/portal/cyberdeck_portal_upload.h"
#include "platform/storage/cyberdeck_sd_io_coordinator.h"

#include <cstdint>

namespace cyberdeck_portal::fat {

using fs::download_sink;
using fs::entry;
using fs::status;

/* Read-only adapter for the already-mounted /sdcard FAT volume. Each operation
 * takes the shared SD read lease and is serialized with other portal operations.
 * It never mounts, creates, renames, removes, or writes filesystem objects. */
/* Pure size bridge for the FAT adapter (NEG-FAT-17). `raw` is the value read
 * from `stat::st_size` sign-extended to 64 bits; `width32` says whether the
 * proven ABI stores that field as a 32-bit pattern (the ESP build). With 32-bit
 * ABI every bit pattern 0..0xFFFFFFFF is a valid FSIZE_t size, including the
 * signed-32 upper half; on a wider ABI only that same domain is accepted and
 * negatives/values above 0xFFFFFFFF are refused. No negative is interpreted as
 * "size unknown" here and the pure filesystem layer never converts negatives. */
bool size_from_stat_bits(std::int64_t raw, bool width32, std::uint64_t &out) noexcept;

status list_page(const cyberdeck_sd_io::portal_grant &grant, std::string_view directory, std::string_view after_name,
                 std::size_t page_capacity, std::vector<entry> &out, bool &has_more);

/* Creates one directory inside an existing parent under the authorized grant.
 * Never recursive, never overwrites: an existing name is `already_exists`. */
status create_directory(const cyberdeck_sd_io::portal_grant &grant, std::string_view path);

status download(const cyberdeck_sd_io::portal_grant &grant, std::string_view path, std::uint8_t *buffer,
                std::size_t buffer_capacity, download_sink sink, void *sink_context, std::uint64_t &bytes_sent);

/* ESP builds bind the real incremental SHA-256 (mbedtls_md, the same primitive
 * used by OTA/control) here. Host builds must provide this exact symbol with a
 * real SHA-256 implementation; no mock digest is ever shipped on the target.
 * Uploads are serialized by the adapter, so one bound context is enough. */
cyberdeck_portal::upload::digest_ops platform_digest_ops();
/* Frees any bound digest state left by an aborted transaction. The adapter
 * calls it after every upload; ESP releases the mbedtls context immediately,
 * so a mismatch/error path cannot keep a hash context alive. */
void platform_digest_release();

/* Whole-file upload into `directory` with `target_name`, under the authorized
 * portal grant and the same operation mutex used by list/download. The staging
 * file is fresh/exclusive in the target's parent, `close_verified` reads the
 * size from that handle, the digest is verified before publication, and
 * publication is a direct FAT rename (no-clobber for this VFS); the target is
 * never removed and only this transaction's staging file is cleaned up. */
upload::status upload(const cyberdeck_sd_io::portal_grant &grant, std::string_view directory,
                      std::string_view target_name, std::uint64_t declared_size, std::string_view expected_sha256_hex,
                      std::uint8_t *buffer, std::size_t buffer_capacity, upload::source_read read, void *read_context,
                      upload::outcome &result);

} // namespace cyberdeck_portal::fat
