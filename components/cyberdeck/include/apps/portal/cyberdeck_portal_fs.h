#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace cyberdeck_portal::fs {

enum class status : std::uint8_t {
    ok,
    invalid_path,
    not_found,
    not_directory,
    not_regular,
    already_exists,
    not_empty,
    io_error,
    resource_error,
    sink_error,
};

enum class entry_kind : std::uint8_t { regular, directory, symlink, other };

struct entry {
    std::string name;
    entry_kind kind = entry_kind::other;
    /* Size of a regular file, obtained from the opened handle (`fstat`), never
     * from the directory cache or mtime. Directories keep 0. */
    std::uint64_t size = 0;
    std::uint64_t identity_device = 0;
    std::uint64_t identity_object = 0;
};

struct file_info {
    entry_kind kind = entry_kind::other;
    std::uint64_t size = 0;
    std::uint64_t identity_device = 0;
    std::uint64_t identity_object = 0;
};

enum class read_directory_result : std::uint8_t { entry, end, error };

/* The root handle is borrowed. Every other handle is closed by this module.
 * Open callbacks distinguish not_found from wrong type and must keep traversal
 * confined. A backend may use relative atomic no-follow opens (the POSIX host
 * test does); a path-based adapter is valid only when its filesystem has no
 * symlink objects, it validates lexical paths, and it explicitly checks types.
 * That filesystem-specific assumption is not a generic no-follow guarantee.
 * rename_no_replace_at must provide atomic no-clobber; check-then-rename is not
 * a valid implementation. */
struct filesystem_ops {
    void *context = nullptr;
    status (*open_directory_at)(void *context, void *parent, const char *name, std::size_t name_length,
                                void **out_handle) = nullptr;
    status (*open_regular_at)(void *context, void *parent, const char *name, std::size_t name_length,
                              void **out_handle) = nullptr;
    read_directory_result (*read_directory)(void *context, void *directory, entry *out) = nullptr;
    bool (*stat_open_file)(void *context, void *file, file_info *out) = nullptr;
    std::ptrdiff_t (*read_file)(void *context, void *file, std::uint8_t *buffer, std::size_t capacity) = nullptr;
    status (*create_directory_at)(void *context, void *parent, const char *name, std::size_t name_length) = nullptr;
    status (*rename_no_replace_at)(void *context, void *source_parent, const char *source_name,
                                   std::size_t source_length, void *destination_parent, const char *destination_name,
                                   std::size_t destination_length) = nullptr;
    status (*remove_at)(void *context, void *parent, const char *name, std::size_t name_length,
                        bool directory) = nullptr;
    void (*close_handle)(void *context, void *handle) = nullptr;
};

using download_sink = bool (*)(void *context, const std::uint8_t *bytes, std::size_t length);

/* Paths are already URL-decoded once by their caller. Accepted paths are
 * absolute within the portal root; empty components, dot traversal, controls,
 * backslash, NUL, malformed UTF-8 and invalid byte sequences are rejected. */
bool valid_path(std::string_view path);

/* Names are byte-ordered, unique and strictly greater than `after_name`.
 * Symlink and special entries are omitted. The bounded page is supplied by the
 * caller; `has_more` is true only when another eligible name was observed.
 * Every regular entry is opened and sized through `stat_open_file` (fstat of the
 * opened handle); if that open/stat fails the page fails closed with the typed
 * status, publishes nothing and closes every handle it opened. */
status list_page(void *root, std::string_view directory, std::string_view after_name, std::size_t page_capacity,
                 std::vector<entry> &out, bool &has_more, const filesystem_ops &ops);

/* Streams a regular file through a caller-owned fixed buffer; no file-size
 * quota is imposed here. The opened descriptor is checked, not a prior path
 * lookup. Every opened handle is closed on success and failure. */
status download(void *root, std::string_view path, std::uint8_t *buffer, std::size_t buffer_capacity,
                download_sink sink, void *sink_context, std::uint64_t &bytes_sent, const filesystem_ops &ops);

status create_directory(void *root, std::string_view path, const filesystem_ops &ops);
status rename_no_replace(void *root, std::string_view source, std::string_view destination, const filesystem_ops &ops);
status remove_file(void *root, std::string_view path, const filesystem_ops &ops);
status remove_empty_directory(void *root, std::string_view path, const filesystem_ops &ops);

} // namespace cyberdeck_portal::fs
