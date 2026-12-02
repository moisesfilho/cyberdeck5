#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace cyberdeck_portal::names {

enum class error : std::uint8_t {
    none,
    invalid_path,
    invalid_utf8,
    unrepresentable,
    invalid_character,
    component_too_long,
    path_too_long,
};

struct path_limits {
    std::size_t fat_filename_max;
    std::size_t drive_prefix_bytes;
    std::size_t max_lfn_units;
};

// Derived from the current ESP-IDF 6.1 FAT VFS build: FILENAME_MAX=1024,
// prepend-drive prefix "0:" and tmp_path_buf[FILENAME_MAX + 3]. This is an IDF
// technical bound, not an application quota. Host libc FILENAME_MAX is unrelated.
inline constexpr path_limits k_fat_path_limits{1024, 2, 255};

/* Technical per-component bounds derived from the FatFs LFN limit above: one
 * OEM byte per LFN unit plus the terminator, and up to three UTF-8 bytes per
 * casefolded unit plus the terminator. These are filesystem limits, not an
 * application quota. */
inline constexpr std::size_t k_max_component_bytes = k_fat_path_limits.max_lfn_units + 1;
inline constexpr std::size_t k_max_folded_bytes = k_fat_path_limits.max_lfn_units * 3 + 1;

std::size_t vfs_relative_path_budget(const path_limits &limits);

/* Convert one UTF-8 filename component to the exact OEM bytes consumed by the
 * current FatFs CP437 configuration. Rejects invalid/nonrepresentable names
 * before any VFS call. */
error component_to_cp437(std::string_view utf8, std::string &oem);

/* Convert a directory entry's OEM bytes to UTF-8 using FatFs's configured
 * CP437 decode table. Existing ASCII 8.3 aliases are preserved byte-for-byte. */
error component_from_cp437(std::string_view oem, std::string &utf8);

/* FatFs CP437 uppercase normalization, returned as UTF-8 so equivalent
 * representable names compare identically without locale-dependent behavior. */
error fold_component(std::string_view oem, std::string &folded);

/* Non-allocating variants used by bounds-checked admission paths: the caller
 * provides the destination buffer; `length` excludes the trailing NUL.
 * `component_too_long` is returned when the converted name does not fit. */
error component_to_cp437(std::string_view utf8, char *out, std::size_t capacity, std::size_t &length);
error fold_component(std::string_view oem, char *out, std::size_t capacity, std::size_t &length);

/* Validates an absolute UTF-8 portal path, converts each component to CP437,
 * checks the LFN component bound after conversion, and checks the exact VFS
 * relative-path byte budget before returning the encoded path. Root is valid. */
error path_to_cp437(std::string_view utf8_path, std::string &oem_path, const path_limits &limits = k_fat_path_limits);

} // namespace cyberdeck_portal::names
