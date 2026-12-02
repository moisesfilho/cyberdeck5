#include "apps/portal/cyberdeck_portal_fat.h"

#include "apps/portal/cyberdeck_portal_fs.h"

#include "apps/portal/cyberdeck_portal_names.h"
#include "platform/storage/cyberdeck_sd_io_coordinator.h"

#include "bsp/esp-bsp.h"

#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#if defined(ESP_PLATFORM)
#include "mbedtls/md.h"
#endif

namespace cyberdeck_portal::fat {
namespace {

using fs::entry_kind;
using fs::file_info;
using fs::read_directory_result;

/* The bridge below is ABI-specific: on the ESP target the VFS copies FatFs's
 * 32-bit unsigned FSIZE_t directly into st_size (vfs_fat.c fstat), so every
 * bit pattern is a valid size. The assertion fails closed if a future toolchain
 * widens the field without revisiting the bridge. */
static_assert(sizeof(decltype(stat::st_size)) == sizeof(std::int32_t) ||
                  sizeof(decltype(stat::st_size)) == sizeof(std::int64_t),
              "portal FAT size bridge: unexpected st_size width");
#if defined(CYBERDECK_PORTAL_FAT_ABI_HOST_PROBE) && !defined(CYBERDECK_HOST_TEST_ABI)
#error "CYBERDECK_PORTAL_FAT_ABI_HOST_PROBE is test-only; it requires CYBERDECK_HOST_TEST_ABI"
#endif
#if defined(ESP_PLATFORM)
/* The host lifecycle harness defines both CYBERDECK_PORTAL_FAT_ABI_HOST_PROBE
 * and CYBERDECK_HOST_TEST_ABI to exercise the ESP digest branch while keeping
 * the host's 64-bit off_t. Both are test-only; defining either in a firmware
 * build fails closed above (or keeps the asserts below active). */
#if !defined(CYBERDECK_HOST_TEST_ABI)
static_assert(sizeof(off_t) == 4, "portal FAT size bridge requires 32-bit off_t on ESP");
static_assert(sizeof(decltype(stat::st_size)) == 4, "portal FAT size bridge requires 32-bit st_size on ESP");
#endif
#endif
constexpr bool k_stat_size_is_32bit = sizeof(decltype(stat::st_size)) == 4;

constexpr std::string_view k_mount_path = "/sdcard";
constexpr std::size_t k_max_open_descriptors = 5;

enum class handle_kind { root, directory, file };

struct handle {
    handle_kind kind;
    std::string oem_path;
    DIR *directory = nullptr;
    int descriptor = -1;
};

handle s_root{handle_kind::root, std::string(k_mount_path)};
std::mutex s_operation_mutex;
std::size_t s_open_descriptors = 0;
status s_cleanup_status = status::ok;

status status_from_errno(int error) {
    switch (error) {
    case ENOENT:
        return status::not_found;
    case ENOTDIR:
        return status::not_directory;
    case EEXIST:
        return status::already_exists;
    case ENOMEM:
    case EMFILE:
    case ENFILE:
        return status::resource_error;
    default:
        return status::io_error;
    }
}

bool mounted() {
    return bsp_sdcard_get_handle() != nullptr;
}

bool reserve_descriptor() {
    if (s_open_descriptors >= k_max_open_descriptors)
        return false;
    ++s_open_descriptors;
    return true;
}

void release_descriptor() {
    if (s_open_descriptors != 0)
        --s_open_descriptors;
}

bool append_path(const handle &parent, std::string_view name, std::string &path) {
    std::string encoded_name;
    if (names::component_to_cp437(name, encoded_name) != names::error::none)
        return false;
    path = parent.oem_path;
    if (path.back() != '/')
        path.push_back('/');
    path.append(encoded_name);
    const std::string_view relative(path.data() + k_mount_path.size(), path.size() - k_mount_path.size());
    return relative.size() <= names::vfs_relative_path_budget(names::k_fat_path_limits);
}

entry_kind kind_from_mode(mode_t mode) {
    if (S_ISDIR(mode))
        return entry_kind::directory;
    if (S_ISREG(mode))
        return entry_kind::regular;
    return entry_kind::other;
}

status open_directory_at(void *, void *parent_value, const char *name, std::size_t name_length, void **out) {
    *out = nullptr;
    if (!mounted())
        return status::io_error;
    auto *parent = static_cast<handle *>(parent_value);
    if (parent == nullptr || (parent->kind != handle_kind::root && parent->kind != handle_kind::directory))
        return status::not_directory;

    std::string path;
    if (parent->kind == handle_kind::root && std::string_view(name, name_length) == ".") {
        path = parent->oem_path;
    } else if (!append_path(*parent, std::string_view(name, name_length), path)) {
        return status::invalid_path;
    }
    if (!reserve_descriptor())
        return status::resource_error;
    DIR *opened = opendir(path.c_str());
    if (opened == nullptr) {
        const status result = status_from_errno(errno);
        release_descriptor();
        return result;
    }
    auto *child = new (std::nothrow) handle{handle_kind::directory, std::move(path), opened, -1};
    if (child == nullptr) {
        closedir(opened);
        release_descriptor();
        return status::resource_error;
    }
    *out = child;
    return status::ok;
}

status open_regular_at(void *, void *parent_value, const char *name, std::size_t name_length, void **out) {
    *out = nullptr;
    if (!mounted())
        return status::io_error;
    auto *parent = static_cast<handle *>(parent_value);
    if (parent == nullptr || (parent->kind != handle_kind::root && parent->kind != handle_kind::directory))
        return status::not_directory;
    std::string path;
    if (!append_path(*parent, std::string_view(name, name_length), path))
        return status::invalid_path;
    struct stat path_info{};
    if (stat(path.c_str(), &path_info) != 0)
        return status_from_errno(errno);
    if (!S_ISREG(path_info.st_mode))
        return status::not_regular;
    if (!reserve_descriptor())
        return status::resource_error;
    const int descriptor = open(path.c_str(), O_RDONLY);
    if (descriptor < 0) {
        const status result = status_from_errno(errno);
        release_descriptor();
        return result;
    }
    struct stat info{};
    if (fstat(descriptor, &info) != 0) {
        const status result = status_from_errno(errno);
        close(descriptor);
        release_descriptor();
        return result;
    }
    if (!S_ISREG(info.st_mode)) {
        close(descriptor);
        release_descriptor();
        return status::not_regular;
    }
    auto *opened = new (std::nothrow) handle{handle_kind::file, std::move(path), nullptr, descriptor};
    if (opened == nullptr) {
        close(descriptor);
        release_descriptor();
        return status::resource_error;
    }
    *out = opened;
    return status::ok;
}

read_directory_result read_directory(void *, void *directory_value, entry *out) {
    auto *directory = static_cast<handle *>(directory_value);
    if (directory == nullptr || directory->kind != handle_kind::directory || out == nullptr)
        return read_directory_result::error;
    if (!mounted())
        return read_directory_result::error;

    errno = 0;
    dirent *item = readdir(directory->directory);
    if (item == nullptr)
        return errno == 0 ? read_directory_result::end : read_directory_result::error;
    const std::string_view oem_name(item->d_name);
    if (oem_name == "." || oem_name == "..")
        return read_directory_result::entry;

    std::string utf8_name;
    if (names::component_from_cp437(oem_name, utf8_name) != names::error::none)
        return read_directory_result::error;
    std::string full_path;
    if (!append_path(*directory, utf8_name, full_path))
        return read_directory_result::error;
    // FatFs has no symlink objects. This is a lexical confined path followed
    // by an explicit VFS type check, not a generic no-follow/dirfd guarantee.
    struct stat info{};
    if (stat(full_path.c_str(), &info) != 0)
        return read_directory_result::error;
    out->name = std::move(utf8_name);
    out->kind = kind_from_mode(info.st_mode);
    out->identity_device = 0;
    out->identity_object = 0;
    return read_directory_result::entry;
}

bool stat_open_file(void *, void *file_value, file_info *out) {
    auto *file = static_cast<handle *>(file_value);
    if (file == nullptr || file->kind != handle_kind::file || out == nullptr)
        return false;
    if (!mounted())
        return false;
    struct stat info{};
    if (fstat(file->descriptor, &info) != 0)
        return false;
    std::uint64_t size = 0;
    if (!cyberdeck_portal::fat::size_from_stat_bits(static_cast<std::int64_t>(info.st_size), k_stat_size_is_32bit,
                                                    size))
        return false;
    out->kind = kind_from_mode(info.st_mode);
    out->size = size;
    out->identity_device = 0;
    out->identity_object = 0;
    return true;
}

std::ptrdiff_t read_file(void *, void *file_value, std::uint8_t *buffer, std::size_t capacity) {
    auto *file = static_cast<handle *>(file_value);
    if (file == nullptr || file->kind != handle_kind::file || buffer == nullptr)
        return -1;
    if (!mounted())
        return -1;
    const ssize_t count = read(file->descriptor, buffer, capacity);
    return count < 0 ? -1 : static_cast<std::ptrdiff_t>(count);
}

void close_handle(void *, void *value) {
    auto *opened = static_cast<handle *>(value);
    if (opened == nullptr)
        return;
    int result = 0;
    if (opened->kind == handle_kind::directory)
        result = closedir(opened->directory);
    else if (opened->kind == handle_kind::file)
        result = close(opened->descriptor);
    else
        return;
    if (result != 0 && s_cleanup_status == status::ok)
        s_cleanup_status = status_from_errno(errno);
    delete opened;
    release_descriptor();
}

status create_directory_at(void *, void *parent_value, const char *name, std::size_t name_length) {
    if (!mounted())
        return status::io_error;
    auto *parent = static_cast<handle *>(parent_value);
    if (parent == nullptr || (parent->kind != handle_kind::root && parent->kind != handle_kind::directory))
        return status::not_directory;
    const std::string_view leaf(name, name_length);
    /* "." is the parent itself: it exists and is never re-created. */
    if (parent->kind == handle_kind::root && leaf == ".")
        return status::already_exists;
    std::string path;
    if (!append_path(*parent, leaf, path))
        return status::invalid_path;
    if (mkdir(path.c_str(), 0777) != 0)
        return status_from_errno(errno);
    return status::ok;
}

const fs::filesystem_ops k_read_ops{
    nullptr,   open_directory_at, open_regular_at, read_directory, stat_open_file,
    read_file, nullptr,           nullptr,         nullptr,        close_handle,
};

const fs::filesystem_ops k_create_ops{
    nullptr,   open_directory_at,   open_regular_at, read_directory, stat_open_file,
    read_file, create_directory_at, nullptr,         nullptr,        close_handle,
};

} // namespace

bool size_from_stat_bits(std::int64_t raw, bool width32, std::uint64_t &out) noexcept {
    if (width32) {
        /* Reinterpret the observed 32-bit pattern; never sign-extend it. */
        out = static_cast<std::uint64_t>(static_cast<std::uint32_t>(static_cast<std::uint64_t>(raw)));
        return true;
    }
    if (raw < 0)
        return false;
    const auto value = static_cast<std::uint64_t>(raw);
    if (value > std::numeric_limits<std::uint32_t>::max())
        return false;
    out = value;
    return true;
}

status list_page(const cyberdeck_sd_io::portal_grant &grant, std::string_view directory, std::string_view after_name,
                 std::size_t page_capacity, std::vector<entry> &out, bool &has_more) {
    std::lock_guard<std::mutex> lock(s_operation_mutex);
    out.clear();
    has_more = false;
    /* Only the coordinator bound at boot may drive this adapter; a valid grant
     * from another instance is refused before any operation is acquired there. */
    if (!cyberdeck_sd_io::portal_grant_authorized(grant))
        return status::resource_error;
    auto operation = grant.acquire_operation();
    if (!operation)
        return status::resource_error;
    if (!mounted())
        return status::io_error;
    std::string encoded_path;
    if (names::path_to_cp437(directory, encoded_path) != names::error::none)
        return status::invalid_path;
    if (!after_name.empty()) {
        std::string encoded_cursor;
        if (names::component_to_cp437(after_name, encoded_cursor) != names::error::none)
            return status::invalid_path;
    }
    s_cleanup_status = status::ok;
    const status result = fs::list_page(&s_root, directory, after_name, page_capacity, out, has_more, k_read_ops);
    return s_cleanup_status == status::ok ? result : s_cleanup_status;
}

namespace {

using upload_status = cyberdeck_portal::upload::status;

/* Resolves an absolute portal directory path to a directory handle. The root
 * handle is borrowed; intermediate handles are closed by the walk. */
upload_status open_directory_path(std::string_view directory, void *&out) {
    out = nullptr;
    if (directory.empty() || directory.front() != '/')
        return upload_status::invalid_path;
    /* Closes every owned intermediate handle on any early return. The root
     * handle is borrowed and never closed here. */
    struct directory_guard {
        void *handle = nullptr;
        bool owned = false;
        ~directory_guard() {
            if (owned && handle != nullptr)
                close_handle(nullptr, handle);
        }
        void replace(void *next) {
            if (owned && handle != nullptr)
                close_handle(nullptr, handle);
            handle = next;
            owned = true;
        }
        void *release() {
            owned = false;
            return handle;
        }
    } current{&s_root, false};

    std::size_t start = 1;
    while (start < directory.size()) {
        const std::size_t slash = directory.find('/', start);
        const std::size_t end = slash == std::string_view::npos ? directory.size() : slash;
        const std::string_view component = directory.substr(start, end - start);
        if (component.empty() || component == "." || component == "..")
            return upload_status::invalid_path;
        /* open_directory_at converts to CP437 exactly once (append_path); the
         * component must stay UTF-8 here or the name is encoded twice. */
        void *next = nullptr;
        if (open_directory_at(nullptr, current.handle, component.data(), component.size(), &next) != status::ok)
            return upload_status::invalid_path;
        current.replace(next);
        if (slash == std::string_view::npos)
            break;
        start = slash + 1;
    }
    out = current.release();
    return upload_status::ok;
}

struct upload_context {
    handle *parent = nullptr;
    handle *staging = nullptr;
    std::string temp_name;
    std::string temp_path;
    std::string target_path;
    std::string target_folded;
    bool parent_closed = false;
};

upload_status map_upload_errno(int error) {
    if (error == EEXIST)
        return upload_status::already_exists;
    if (error == ENOENT)
        return upload_status::invalid_path;
    if (error == ENOSPC)
        return upload_status::no_space;
    if (error == ENOMEM || error == EMFILE || error == ENFILE)
        return upload_status::unsupported;
    return upload_status::io_error;
}

upload_status upload_open_parent(void *context, void *, std::string_view, void **out_parent) {
    auto *state = static_cast<upload_context *>(context);
    if (out_parent != nullptr)
        *out_parent = state->parent;
    return state->parent != nullptr ? upload_status::ok : upload_status::io_error;
}

void upload_close_parent(void *context, void *) {
    auto *state = static_cast<upload_context *>(context);
    if (state->parent == nullptr || state->parent_closed)
        return;
    close_handle(nullptr, state->parent);
    state->parent = nullptr;
    state->parent_closed = true;
}

bool upload_target_exists(void *context, void *, std::string_view) {
    auto *state = static_cast<upload_context *>(context);
    struct stat info{};
    return stat(state->target_path.c_str(), &info) == 0;
}

upload_status upload_create_exclusive(void *context, void *, std::string_view name, void **out_file) {
    auto *state = static_cast<upload_context *>(context);
    *out_file = nullptr;
    /* A staging name that FAT casefold-folds to the target would publish onto
     * itself: skip the candidate (never remove anything). */
    std::string folded;
    if (names::fold_component(std::string(name), folded) != names::error::none)
        return upload_status::invalid_path;
    if (folded == state->target_folded)
        return upload_status::already_exists;
    std::string path;
    if (!append_path(*state->parent, name, path))
        return upload_status::invalid_path;
    if (!reserve_descriptor())
        return upload_status::unsupported;
    /* FAT has no symlinks and ignores O_NOFOLLOW; exclusivity comes from
     * FA_CREATE_NEW behind O_EXCL (f_open returns FR_EXIST). */
    /* Mode is ignored by FatFs but matters for the POSIX host harness. */
    const int descriptor = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (descriptor < 0) {
        const upload_status mapped = map_upload_errno(errno);
        release_descriptor();
        return mapped == upload_status::no_space
                   ? mapped
                   : (errno == EEXIST ? upload_status::already_exists : upload_status::io_error);
    }
    auto *opened = new (std::nothrow) handle{handle_kind::file, std::move(path), nullptr, descriptor};
    if (opened == nullptr) {
        close(descriptor);
        release_descriptor();
        return upload_status::unsupported;
    }
    state->temp_name.assign(name);
    state->temp_path = opened->oem_path;
    *out_file = opened;
    return upload_status::ok;
}

upload_status upload_write(void *context, void *file, const std::uint8_t *bytes, std::size_t length,
                           std::size_t *written) {
    (void)context;
    auto *opened = static_cast<handle *>(file);
    *written = 0;
    if (opened == nullptr || opened->kind != handle_kind::file)
        return upload_status::io_error;
    const ssize_t count = write(opened->descriptor, bytes, length);
    if (count < 0)
        return map_upload_errno(errno);
    *written = static_cast<std::size_t>(count);
    return upload_status::ok;
}

upload_status upload_sync(void *, void *file) {
    auto *opened = static_cast<handle *>(file);
    if (opened == nullptr || fsync(opened->descriptor) != 0)
        return map_upload_errno(errno);
    return upload_status::ok;
}

upload_status upload_close_verified(void *, void *file, std::uint64_t *size) {
    auto *opened = static_cast<handle *>(file);
    if (opened == nullptr || opened->kind != handle_kind::file || size == nullptr)
        return upload_status::io_error;
    struct stat info{};
    upload_status result = upload_status::ok;
    if (fstat(opened->descriptor, &info) != 0) {
        result = map_upload_errno(errno);
    } else {
        std::uint64_t bridged = 0;
        if (!size_from_stat_bits(static_cast<std::int64_t>(info.st_size), k_stat_size_is_32bit, bridged)) {
            result = upload_status::io_error;
        } else {
            *size = bridged;
        }
    }
    if (close(opened->descriptor) != 0 && result == upload_status::ok)
        result = map_upload_errno(errno);
    delete opened;
    release_descriptor();
    return result;
}

upload_status upload_publish_no_replace(void *context, void *, std::string_view, std::string_view) {
    auto *state = static_cast<upload_context *>(context);
    /* Direct FAT rename: f_rename returns FR_EXIST for another object, mapped to
     * EEXIST by the VFS. No unlink of the target, no check-then-rename. */
    if (rename(state->temp_path.c_str(), state->target_path.c_str()) != 0)
        return map_upload_errno(errno);
    return upload_status::ok;
}

upload_status upload_remove(void *context, void *, std::string_view name) {
    auto *state = static_cast<upload_context *>(context);
    if (name != state->temp_name || state->temp_path.empty())
        return upload_status::io_error;
    if (unlink(state->temp_path.c_str()) != 0)
        return map_upload_errno(errno);
    state->temp_path.clear();
    state->temp_name.clear();
    return upload_status::ok;
}

} // namespace

upload_status upload(const cyberdeck_sd_io::portal_grant &grant, std::string_view directory,
                     std::string_view target_name, std::uint64_t declared_size, std::string_view expected_sha256_hex,
                     std::uint8_t *buffer, std::size_t buffer_capacity, cyberdeck_portal::upload::source_read read,
                     void *read_context, cyberdeck_portal::upload::outcome &result) {
    result = cyberdeck_portal::upload::outcome{};
    std::lock_guard<std::mutex> lock(s_operation_mutex);
    if (!cyberdeck_sd_io::portal_grant_authorized(grant))
        return result.final_status = upload_status::unauthorized;
    auto operation = grant.acquire_operation();
    if (!operation)
        return result.final_status = upload_status::busy;
    if (!mounted())
        return result.final_status = upload_status::io_error;

    void *parent_handle = nullptr;
    if (open_directory_path(directory, parent_handle) != upload_status::ok)
        return result.final_status = upload_status::invalid_path;
    upload_context state{};
    state.parent = static_cast<handle *>(parent_handle);

    std::string target_path;
    if (!append_path(*state.parent, target_name, target_path)) {
        close_handle(nullptr, state.parent);
        return result.final_status = upload_status::invalid_path;
    }
    state.target_path = std::move(target_path);
    std::string encoded_target;
    if (names::component_to_cp437(target_name, encoded_target) != names::error::none ||
        names::fold_component(encoded_target, state.target_folded) != names::error::none) {
        close_handle(nullptr, state.parent);
        return result.final_status = upload_status::invalid_path;
    }

    cyberdeck_portal::upload::file_ops ops{};
    ops.context = &state;
    ops.open_parent = upload_open_parent;
    ops.close_parent = upload_close_parent;
    ops.target_exists = upload_target_exists;
    ops.create_exclusive = upload_create_exclusive;
    ops.write = upload_write;
    ops.sync = upload_sync;
    ops.close_verified = upload_close_verified;
    ops.publish_no_replace = upload_publish_no_replace;
    ops.remove = upload_remove;

    const upload_status status_value = cyberdeck_portal::upload::receive(
        &s_root, directory, target_name, declared_size, expected_sha256_hex, platform_digest_ops(), buffer,
        buffer_capacity, read, read_context, ops, result);
    if (state.parent != nullptr && !state.parent_closed)
        upload_close_parent(&state, nullptr);
    /* Aborted transactions (mismatch/write/sync/size) may exit before finish;
     * the bound context is released here instead of lingering. */
    platform_digest_release();
    return status_value;
}

status create_directory(const cyberdeck_sd_io::portal_grant &grant, std::string_view path) {
    std::lock_guard<std::mutex> lock(s_operation_mutex);
    if (!cyberdeck_sd_io::portal_grant_authorized(grant))
        return status::resource_error;
    auto operation = grant.acquire_operation();
    if (!operation)
        return status::resource_error;
    if (!mounted())
        return status::io_error;
    /* Reject anything the adapter cannot encode before touching the volume. */
    std::string encoded_path;
    if (names::path_to_cp437(path, encoded_path) != names::error::none)
        return status::invalid_path;
    return fs::create_directory(&s_root, path, k_create_ops);
}

status download(const cyberdeck_sd_io::portal_grant &grant, std::string_view path, std::uint8_t *buffer,
                std::size_t buffer_capacity, download_sink sink, void *sink_context, std::uint64_t &bytes_sent) {
    std::lock_guard<std::mutex> lock(s_operation_mutex);
    bytes_sent = 0;
    if (!cyberdeck_sd_io::portal_grant_authorized(grant))
        return status::resource_error;
    auto operation = grant.acquire_operation();
    if (!operation)
        return status::resource_error;
    if (!mounted())
        return status::io_error;
    std::string encoded_path;
    if (names::path_to_cp437(path, encoded_path) != names::error::none)
        return status::invalid_path;
    s_cleanup_status = status::ok;
    const status result =
        fs::download(&s_root, path, buffer, buffer_capacity, sink, sink_context, bytes_sent, k_read_ops);
    return s_cleanup_status == status::ok ? result : s_cleanup_status;
}

#if defined(ESP_PLATFORM)
namespace {

/* One bound incremental SHA-256 for the adapter. Uploads are serialized by
 * s_operation_mutex, so a single context cannot be re-entered. */
struct mbed_digest_state {
    mbedtls_md_context_t context{};
    bool initialized = false;
    bool active = false;
};

mbed_digest_state s_bound_digest;

void bound_digest_reset() {
    /* Safe after mbedtls_md_init even when setup/starts failed. */
    if (s_bound_digest.initialized) {
        mbedtls_md_free(&s_bound_digest.context);
        s_bound_digest.initialized = false;
    }
    s_bound_digest.active = false;
}

bool bound_digest_start(void *) {
    bound_digest_reset();
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (info == nullptr)
        return false;
    mbedtls_md_init(&s_bound_digest.context);
    /* Marked immediately: mbedtls_md_free is valid after init even if setup or
     * starts fail, and reset() must be reachable in those paths. */
    s_bound_digest.initialized = true;
    if (mbedtls_md_setup(&s_bound_digest.context, info, 0) != 0 || mbedtls_md_starts(&s_bound_digest.context) != 0) {
        bound_digest_reset();
        return false;
    }
    s_bound_digest.active = true;
    return true;
}

bool bound_digest_update(void *, const std::uint8_t *data, std::size_t length) {
    return s_bound_digest.active && data != nullptr && mbedtls_md_update(&s_bound_digest.context, data, length) == 0;
}

bool bound_digest_finish(void *, std::uint8_t *out) {
    const bool ok = s_bound_digest.active && out != nullptr && mbedtls_md_finish(&s_bound_digest.context, out) == 0;
    bound_digest_reset();
    return ok;
}

} // namespace

cyberdeck_portal::upload::digest_ops platform_digest_ops() {
    cyberdeck_portal::upload::digest_ops ops{};
    ops.context = &s_bound_digest;
    ops.start = bound_digest_start;
    ops.update = bound_digest_update;
    ops.finish = bound_digest_finish;
    return ops;
}

void platform_digest_release() {
    bound_digest_reset();
}
#endif

} // namespace cyberdeck_portal::fat
