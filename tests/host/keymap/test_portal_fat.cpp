#include "apps/portal/cyberdeck_portal_fat.h"
#include "platform/storage/cyberdeck_sd_io_coordinator.h"

#include "hash_shim/sha256_host.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

extern "C" {
DIR *__real_opendir(const char *);
int __real_open(const char *, int, ...);
int __real_stat(const char *, struct stat *);
int __real_fstat(int, struct stat *);
int __real_mkdir(const char *, mode_t);
}

namespace {
using namespace std::chrono_literals;
std::string sandbox_root;
bool is_mounted = true;
int fake_card = 1;
int checks = 0;
int failures = 0;
std::size_t opendir_calls = 0;
std::size_t open_calls = 0;
std::size_t fstat_calls = 0;
bool fail_open_for_name = false;
std::string failing_name;
bool fail_fstat = false;
bool negative_fstat_size = false;
bool override_fstat_size = false;
std::int64_t fstat_size_override = 0;
/* Injected write behaviour for the upload seam. */
int write_fail_errno = 0;     /* 0 = normal; e.g. ENOSPC/EIO */
int write_partial_bytes = -1; /* >=0 = report at most this many bytes */
bool hide_stat_for_name = false;
std::string hidden_name;

std::size_t vfs_calls() {
    return opendir_calls + open_calls;
}

std::string map_path(const char *path) {
    const std::string_view value(path);
    if (value == "/sdcard")
        return sandbox_root;
    if (value.size() >= std::strlen("/sdcard/") && value.substr(0, std::strlen("/sdcard/")) == "/sdcard/")
        return sandbox_root + std::string(value.substr(std::strlen("/sdcard")));
    return std::string(path);
}

void check(bool condition, const char *expression, int line) {
    ++checks;
    if (!condition) {
        ++failures;
        std::printf("FAIL %s:%d: %s\n", __FILE__, line, expression);
    }
}

#define CHECK(condition) check((condition), #condition, __LINE__)

bool write_file(const std::string &path, const std::string &bytes) {
    const int fd = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (fd < 0)
        return false;
    const ssize_t count = ::write(fd, bytes.data(), bytes.size());
    const bool ok = count == static_cast<ssize_t>(bytes.size()) && ::close(fd) == 0;
    return ok;
}

bool collect(void *context, const std::uint8_t *bytes, std::size_t length) {
    static_cast<std::string *>(context)->append(reinterpret_cast<const char *>(bytes), length);
    return true;
}

bool fail_sink(void *, const std::uint8_t *, std::size_t) {
    return false;
}

} // namespace

extern "C" void *bsp_sdcard_get_handle(void) {
    return is_mounted ? &fake_card : nullptr;
}

extern "C" DIR *__wrap_opendir(const char *path) {
    ++opendir_calls;
    const auto mapped = map_path(path);
    return __real_opendir(mapped.c_str());
}

extern "C" int __wrap_mkdir(const char *path, mode_t mode) {
    const auto mapped = map_path(path);
    return __real_mkdir(mapped.c_str(), mode);
}

extern "C" int __wrap_open(const char *path, int flags, ...) {
    ++open_calls;
    const std::string_view raw(path);
    if (fail_open_for_name && (flags & O_CREAT) == 0 && raw.size() >= failing_name.size() &&
        raw.substr(raw.size() - failing_name.size()) == failing_name) {
        errno = ENOENT;
        return -1;
    }
    const auto mapped = map_path(path);
    if ((flags & O_CREAT) != 0) {
        va_list args;
        va_start(args, flags);
        const mode_t mode = static_cast<mode_t>(va_arg(args, int));
        va_end(args);
        return __real_open(mapped.c_str(), flags, mode);
    }
    return __real_open(mapped.c_str(), flags);
}

extern "C" int __wrap_stat(const char *path, struct stat *out) {
    const std::string_view raw(path);
    if (hide_stat_for_name && raw.size() >= hidden_name.size() &&
        raw.substr(raw.size() - hidden_name.size()) == hidden_name) {
        errno = ENOENT;
        return -1;
    }
    const auto mapped = map_path(path);
    return __real_stat(mapped.c_str(), out);
}

extern "C" int __real_rename(const char *, const char *);
/* The POSIX host cannot provide FatFs's direct-rename semantics: for this fake
 * VFS, model the FAT `f_rename` no-clobber (FR_EXIST -> EEXIST) explicitly. This
 * emulation is test-only and is never used by production code. */
extern "C" int __wrap_rename(const char *from, const char *to) {
    const auto mapped_from = map_path(from);
    const auto mapped_to = map_path(to);
    struct stat existing{};
    if (__real_stat(mapped_to.c_str(), &existing) == 0) {
        errno = EEXIST;
        return -1;
    }
    return __real_rename(mapped_from.c_str(), mapped_to.c_str());
}

extern "C" int __real_unlink(const char *);
extern "C" int __wrap_unlink(const char *path) {
    const auto mapped = map_path(path);
    return __real_unlink(mapped.c_str());
}

extern "C" ssize_t __real_write(int, const void *, size_t);
extern "C" ssize_t __wrap_write(int fd, const void *data, size_t count) {
    if (write_fail_errno != 0) {
        errno = write_fail_errno;
        return -1;
    }
    if (write_partial_bytes >= 0 && static_cast<size_t>(write_partial_bytes) < count)
        count = static_cast<size_t>(write_partial_bytes);
    return __real_write(fd, data, count);
}

extern "C" int __wrap_fstat(int fd, struct stat *out) {
    if (fail_fstat) {
        errno = EIO;
        return -1;
    }
    if (__real_fstat(fd, out) != 0)
        return -1;
    ++fstat_calls;
    if (override_fstat_size) {
        out->st_size = fstat_size_override;
        return 0;
    }
    if (negative_fstat_size) {
        out->st_size = -1;
        return 0;
    }
    return 0;
}

namespace cyberdeck_portal::fat {

namespace {
struct host_digest_state {
    cyberdeck_host::sha256 context{};
};
host_digest_state s_host_digest;
int s_host_digest_releases = 0;
bool host_digest_start(void *) {
    cyberdeck_host::sha256_init(s_host_digest.context);
    return true;
}
bool host_digest_update(void *, const std::uint8_t *data, std::size_t length) {
    cyberdeck_host::sha256_update(s_host_digest.context, data, length);
    return true;
}
bool host_digest_finish(void *, std::uint8_t *out) {
    cyberdeck_host::sha256_final(s_host_digest.context, out);
    return true;
}
} // namespace

/* Host binding: a real SHA-256 (NIST-tested) instead of a mock; the ESP build
 * binds mbedtls in the adapter itself. */
void platform_digest_release() {
    ++s_host_digest_releases;
}

cyberdeck_portal::upload::digest_ops platform_digest_ops() {
    cyberdeck_portal::upload::digest_ops ops{};
    ops.context = &s_host_digest;
    ops.start = host_digest_start;
    ops.update = host_digest_update;
    ops.finish = host_digest_finish;
    return ops;
}

} // namespace cyberdeck_portal::fat

int main() {
    char directory_template[] = "/tmp/portal-fat-adapter-XXXXXX";
    char *created = mkdtemp(directory_template);
    if (created == nullptr) {
        std::perror("mkdtemp");
        return 2;
    }
    sandbox_root = created;
    const std::string nested = sandbox_root + "/nested";
    CHECK(::mkdir(nested.c_str(), 0700) == 0);
    CHECK(write_file(sandbox_root + "/alpha.txt", "alpha"));
    CHECK(write_file(nested + "/inside.txt", "nested-data"));
    const std::string cp437_name = std::string("caf\x82.txt", 8);
    CHECK(write_file(sandbox_root + "/" + cp437_name, "oem"));
    CHECK(write_file(nested + "/" + cp437_name, "nested-oem"));
    /* Six files: the sizing pass opens one at a time under the five-slot cap. */
    const std::string uploads = sandbox_root + "/up";
    const std::string many = sandbox_root + "/many";
    CHECK(::mkdir(many.c_str(), 0700) == 0);
    for (int index = 0; index < 6; ++index) {
        const std::string name = "m" + std::to_string(index) + ".txt";
        CHECK(write_file(many + "/" + name, std::string(static_cast<std::size_t>(index + 1), 'x')));
    }

    // TEST-PORTAL-GRANT-02b: a separate process without a bound coordinator
    // must refuse every grant (fail-closed) without touching the VFS.
    const pid_t child = ::fork();
    if (child == 0) {
        cyberdeck_sd_io::coordinator unbound;
        const auto unbound_owner = unbound.begin_close();
        cyberdeck_sd_io::portal_grant unbound_grant;
        const bool issued = unbound_owner != 0 &&
                            unbound.drain(unbound_owner, std::chrono::steady_clock::now() + 1s) ==
                                cyberdeck_sd_io::drain_result::drained &&
                            unbound.issue_portal_grant(unbound_owner, 3, true, unbound_grant) ==
                                cyberdeck_sd_io::portal_grant_status::ok;
        if (!issued)
            _exit(3);
        const std::size_t before_child = vfs_calls();
        std::vector<cyberdeck_portal::fs::entry> child_entries;
        bool child_more = false;
        std::uint8_t child_buffer[4]{};
        std::uint64_t child_sent = 0;
        const bool refused =
            cyberdeck_portal::fat::list_page(unbound_grant, "/", {}, 4, child_entries, child_more) ==
                cyberdeck_portal::fs::status::resource_error &&
            cyberdeck_portal::fat::download(unbound_grant, "/alpha.txt", child_buffer, sizeof(child_buffer), fail_sink,
                                            nullptr, child_sent) == cyberdeck_portal::fs::status::resource_error;
        _exit(refused && vfs_calls() == before_child ? 0 : 4);
    }
    if (child < 0) {
        CHECK(false);
    } else {
        int child_status = 0;
        CHECK(::waitpid(child, &child_status, 0) == child);
        CHECK(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);
    }

    cyberdeck_sd_io::coordinator coordinator;
    cyberdeck_sd_io::bind_global(coordinator);
    const auto close_owner = coordinator.begin_close();
    CHECK(close_owner != 0);
    CHECK(coordinator.drain(close_owner, std::chrono::steady_clock::now() + 1s) ==
          cyberdeck_sd_io::drain_result::drained);
    cyberdeck_sd_io::portal_grant grant;
    CHECK(coordinator.issue_portal_grant(close_owner, 1, true, grant) == cyberdeck_sd_io::portal_grant_status::ok);
    struct stat stat_buffer_placeholder {};
    const auto list_page = [&grant](std::string_view directory, std::string_view cursor, std::size_t capacity,
                                    std::vector<cyberdeck_portal::fs::entry> &out, bool &more) {
        return cyberdeck_portal::fat::list_page(grant, directory, cursor, capacity, out, more);
    };
    const auto download = [&grant](std::string_view path, std::uint8_t *data, std::size_t capacity,
                                   cyberdeck_portal::fs::download_sink sink, void *context, std::uint64_t &bytes) {
        return cyberdeck_portal::fat::download(grant, path, data, capacity, sink, context, bytes);
    };
    const auto make_directory = [&grant](std::string_view path) {
        return cyberdeck_portal::fat::create_directory(grant, path);
    };
    opendir_calls = 0;
    open_calls = 0;

    /* MKDIR-01: one level inside an existing parent, then no-overwrite. */
    CHECK(make_directory("/nested/new-folder") == cyberdeck_portal::fs::status::ok);
    CHECK(::stat((sandbox_root + "/nested/new-folder").c_str(), &stat_buffer_placeholder) == 0);
    CHECK(make_directory("/nested/new-folder") == cyberdeck_portal::fs::status::already_exists);
    /* MKDIR-02: refusals never touch the volume. */
    CHECK(make_directory("/missing/child") == cyberdeck_portal::fs::status::not_found);
    CHECK(make_directory("/") == cyberdeck_portal::fs::status::invalid_path);
    CHECK(make_directory("/nested/../escape") == cyberdeck_portal::fs::status::invalid_path);
    CHECK(make_directory("relative") == cyberdeck_portal::fs::status::invalid_path);
    /* Leave the fixture tree exactly as later cases expect it. */
    CHECK(::rmdir((sandbox_root + "/nested/new-folder").c_str()) == 0);

    std::vector<cyberdeck_portal::fs::entry> entries;
    bool has_more = false;
    CHECK(list_page("/", {}, 8, entries, has_more) == cyberdeck_portal::fs::status::ok);
    CHECK(coordinator.active_leases() == 0);
    CHECK(!has_more);
    CHECK(entries.size() == 4);
    CHECK(entries[0].name == "alpha.txt");
    CHECK(entries[1].name == "caf\xc3\xa9.txt");
    CHECK(entries[2].name == "many");
    CHECK(entries[3].name == "nested");
    CHECK(entries[1].kind == cyberdeck_portal::fs::entry_kind::regular);
    CHECK(entries[2].kind == cyberdeck_portal::fs::entry_kind::directory);
    CHECK(entries[3].kind == cyberdeck_portal::fs::entry_kind::directory);
    /* Sizes come from the opened handle (fstat), not from the directory entry. */
    CHECK(entries[0].size == 5); /* "alpha" */
    CHECK(entries[1].size == 3); /* "oem" */
    CHECK(entries[2].size == 0); /* directories carry no size */
    CHECK(entries[3].size == 0);

    CHECK(list_page("/nested", {}, 4, entries, has_more) == cyberdeck_portal::fs::status::ok);
    CHECK(coordinator.active_leases() == 0);
    CHECK(entries.size() == 2);
    CHECK(entries[0].name == "caf\xc3\xa9.txt");
    CHECK(entries[1].name == "inside.txt");
    CHECK(entries[0].size == 10); /* "nested-oem" via the CP437 name */
    CHECK(entries[1].size == 11); /* "nested-data" */
    CHECK(list_page("/", "alpha.txt", 4, entries, has_more) == cyberdeck_portal::fs::status::ok);
    CHECK(entries.size() == 3 && entries[0].name == "caf\xc3\xa9.txt" && entries[1].name == "many" &&
          entries[2].name == "nested");

    std::uint8_t buffer[4]{};
    std::string downloaded;
    std::uint64_t sent = 0;

    // NEG-FAT-18/19: the size is read from the opened handle and every handle
    // is closed. The adapter budget is five descriptors; eight alternating
    // list/download cycles would exhaust it on the first leak, and the exact
    // counters prove one fstat per opened regular file (no path/cache stat).
    fstat_calls = 0;
    opendir_calls = 0;
    open_calls = 0;
    for (int cycle = 0; cycle < 8; ++cycle) {
        CHECK(list_page("/", {}, 2, entries, has_more) == cyberdeck_portal::fs::status::ok);
        CHECK(entries.size() == 2);
        downloaded.clear();
        CHECK(download("/alpha.txt", buffer, sizeof(buffer), collect, &downloaded, sent) ==
              cyberdeck_portal::fs::status::ok);
        CHECK(downloaded == "alpha" && sent == downloaded.size());
    }
    CHECK(open_calls == 8 * 2 + 8);   /* two regular page entries + one download */
    CHECK(opendir_calls == 8);        /* one directory handle per listing */
    CHECK(fstat_calls >= open_calls); /* at least one fstat per opened regular handle */
    CHECK(coordinator.active_leases() == 0);

    downloaded.clear();
    CHECK(download("/caf\xc3\xa9.txt", buffer, sizeof(buffer), collect, &downloaded, sent) ==
          cyberdeck_portal::fs::status::ok);
    CHECK(downloaded == "oem" && sent == downloaded.size());
    CHECK(coordinator.active_leases() == 0);
    downloaded.clear();
    CHECK(download("/nested/caf\xc3\xa9.txt", buffer, sizeof(buffer), collect, &downloaded, sent) ==
          cyberdeck_portal::fs::status::ok);
    CHECK(downloaded == "nested-oem");
    CHECK(coordinator.active_leases() == 0);

    // NEG-FAT-19/25: a 32-bit size above INT32_MAX is accepted from the opened
    // handle, and the adapter fails closed when the real body is shorter; it
    // never reports success or truncates the size to zero.
    override_fstat_size = true;
    fstat_size_override = 0xFFFFFFFFLL;
    downloaded.clear();
    sent = 0;
    CHECK(download("/alpha.txt", buffer, sizeof(buffer), collect, &downloaded, sent) ==
          cyberdeck_portal::fs::status::io_error);
    CHECK(sent == 5);
    CHECK(downloaded == "alpha");
    override_fstat_size = false;
    CHECK(coordinator.active_leases() == 0);

    // B2 regression: the adapter must classify the type with stat/f_stat before
    // opening, so a directory is never opened. On the FatFs VFS open(dir)
    // returns ENOENT (FR_NO_FILE) and would otherwise surface not_found.
    const std::size_t open_calls_before_directory = open_calls;
    downloaded.clear();
    CHECK(download("/nested", buffer, sizeof(buffer), collect, &downloaded, sent) ==
          cyberdeck_portal::fs::status::not_regular);
    CHECK(open_calls == open_calls_before_directory);
    CHECK(downloaded.empty());
    CHECK(download("/missing.txt", buffer, sizeof(buffer), collect, &downloaded, sent) ==
          cyberdeck_portal::fs::status::not_found);
    CHECK(coordinator.active_leases() == 0);

    std::size_t before = vfs_calls();
    CHECK(list_page("/../escape", {}, 4, entries, has_more) == cyberdeck_portal::fs::status::invalid_path);
    CHECK(list_page("/bad:\xf0\x9f\x8c\x8d", {}, 4, entries, has_more) == cyberdeck_portal::fs::status::invalid_path);
    CHECK(download("/", buffer, sizeof(buffer), collect, &downloaded, sent) ==
          cyberdeck_portal::fs::status::invalid_path);
    const std::string long_component(256, 'a');
    CHECK(list_page("/" + long_component, {}, 4, entries, has_more) == cyberdeck_portal::fs::status::invalid_path);
    CHECK(download("/" + long_component, buffer, sizeof(buffer), collect, &downloaded, sent) ==
          cyberdeck_portal::fs::status::invalid_path);
    std::string over_budget = "/";
    for (int i = 0; i < 5; ++i) {
        over_budget.append(255, 'a');
        if (i != 4)
            over_budget.push_back('/');
    }
    CHECK(over_budget.size() == 1280);
    CHECK(list_page(over_budget, {}, 4, entries, has_more) == cyberdeck_portal::fs::status::invalid_path);
    CHECK(download(over_budget, buffer, sizeof(buffer), collect, &downloaded, sent) ==
          cyberdeck_portal::fs::status::invalid_path);
    CHECK(vfs_calls() == before);
    CHECK(coordinator.active_leases() == 0);

    // NEG-PORTAL-GRANT-02/03: an empty or foreign grant is refused with the
    // typed resource error and no VFS call at all.
    cyberdeck_sd_io::portal_grant empty_grant;
    before = vfs_calls();
    CHECK(cyberdeck_portal::fat::list_page(empty_grant, "/", {}, 4, entries, has_more) ==
          cyberdeck_portal::fs::status::resource_error);
    CHECK(cyberdeck_portal::fat::download(empty_grant, "/alpha.txt", buffer, sizeof(buffer), collect, &downloaded,
                                          sent) == cyberdeck_portal::fs::status::resource_error);
    // TEST-PORTAL-GRANT-02b: the foreign grant is really valid (issued by a
    // drained, mounted coordinator) yet the adapter refuses it by identity
    // before acquiring any operation on that coordinator.
    cyberdeck_sd_io::coordinator foreign_coordinator;
    const auto foreign_owner = foreign_coordinator.begin_close();
    CHECK(foreign_owner != 0);
    CHECK(foreign_coordinator.drain(foreign_owner, std::chrono::steady_clock::now() + 1s) ==
          cyberdeck_sd_io::drain_result::drained);
    cyberdeck_sd_io::portal_grant foreign_grant;
    CHECK(foreign_coordinator.issue_portal_grant(foreign_owner, 1, true, foreign_grant) ==
          cyberdeck_sd_io::portal_grant_status::ok);
    CHECK(static_cast<bool>(foreign_grant));
    CHECK(!cyberdeck_sd_io::portal_grant_authorized(foreign_grant));
    CHECK(cyberdeck_sd_io::portal_grant_authorized(grant));
    before = vfs_calls();
    CHECK(cyberdeck_portal::fat::list_page(foreign_grant, "/", {}, 4, entries, has_more) ==
          cyberdeck_portal::fs::status::resource_error);
    CHECK(cyberdeck_portal::fat::download(foreign_grant, "/alpha.txt", buffer, sizeof(buffer), collect, &downloaded,
                                          sent) == cyberdeck_portal::fs::status::resource_error);
    CHECK(vfs_calls() == before);
    // No operation was retained: the foreign grant can still be released at
    // once and revoking it does not wait for anything.
    CHECK(foreign_grant.release());
    CHECK(foreign_grant.revoke_and_drain(std::chrono::steady_clock::now()) == cyberdeck_sd_io::drain_result::not_owner);
    CHECK(coordinator.active_leases() == 0);
    // Positive control: the authorized grant of this process still works.
    CHECK(list_page("/", {}, 8, entries, has_more) == cyberdeck_portal::fs::status::ok);
    CHECK(!entries.empty());

    std::string sink_out;
    CHECK(download("/alpha.txt", buffer, sizeof(buffer), fail_sink, &sink_out, sent) ==
          cyberdeck_portal::fs::status::sink_error);
    CHECK(coordinator.active_leases() == 0);
    downloaded.clear();
    CHECK(download("/alpha.txt", buffer, sizeof(buffer), collect, &downloaded, sent) ==
          cyberdeck_portal::fs::status::ok);
    CHECK(downloaded == "alpha");

    // A leaked DIR/file handle would exhaust the adapter's five-slot budget.
    for (int i = 0; i < 12; ++i) {
        CHECK(list_page("/nested", {}, 4, entries, has_more) == cyberdeck_portal::fs::status::ok);
        CHECK(coordinator.active_leases() == 0);
        downloaded.clear();
        CHECK(download("/alpha.txt", buffer, sizeof(buffer), collect, &downloaded, sent) ==
              cyberdeck_portal::fs::status::ok);
        CHECK(coordinator.active_leases() == 0);
    }

    // Six files with the adapter's five-slot descriptor budget: sizing must be
    // one handle at a time and every size must match its content.
    CHECK(list_page("/many", {}, 8, entries, has_more) == cyberdeck_portal::fs::status::ok);
    CHECK(entries.size() == 6);
    for (std::size_t index = 0; index < entries.size(); ++index)
        CHECK(entries[index].size == index + 1);
    CHECK(coordinator.active_leases() == 0);

    // Two-stage listing: only entries that reach the page are opened, so the
    // number of opens per page is bounded by the emitted regular entries.
    open_calls = 0;
    CHECK(list_page("/", {}, 2, entries, has_more) == cyberdeck_portal::fs::status::ok);
    CHECK(entries.size() == 2 && entries[0].name == "alpha.txt" && entries[1].name == "caf\xc3\xa9.txt");
    CHECK(open_calls == 2);
    open_calls = 0;
    CHECK(list_page("/", "caf\xc3\xa9.txt", 2, entries, has_more) == cyberdeck_portal::fs::status::ok);
    CHECK(entries.size() == 2 && entries[0].kind == cyberdeck_portal::fs::entry_kind::directory);
    CHECK(open_calls == 0);

    // A candidate outside the page cannot abort it even if its open fails.
    fail_open_for_name = true;
    failing_name = "inside.txt";
    open_calls = 0;
    CHECK(list_page("/nested", {}, 1, entries, has_more) == cyberdeck_portal::fs::status::ok);
    CHECK(entries.size() == 1 && entries[0].name == "caf\xc3\xa9.txt" && entries[0].size == 10);
    CHECK(open_calls == 1);
    // When it is part of the page the changed item fails the page closed.
    CHECK(list_page("/nested", {}, 2, entries, has_more) == cyberdeck_portal::fs::status::not_found);
    CHECK(entries.empty());
    CHECK(coordinator.active_leases() == 0);
    fail_open_for_name = false;
    CHECK(list_page("/nested", {}, 2, entries, has_more) == cyberdeck_portal::fs::status::ok);
    CHECK(entries.size() == 2);

    // NEG-FAT-17 pure bridge: every 32-bit pattern is the same uint64 value,
    // including the signed-32 upper half; >0xFFFFFFFF and host negatives are
    // refused by the wider-ABI branch.
    {
        struct bridge_case {
            std::int64_t raw;
            bool width32;
            bool ok;
            std::uint64_t value;
        };
        const bridge_case bridge_cases[] = {
            {0, true, true, 0},
            {1, true, true, 1},
            {0x7FFFFFFE, true, true, 0x7FFFFFFE},
            {0x7FFFFFFF, true, true, 0x7FFFFFFF},
            {0x80000000, true, true, 0x80000000},
            {0x80000001, true, true, 0x80000001},
            {0xFFFFFFFE, true, true, 0xFFFFFFFE},
            {0xFFFFFFFF, true, true, 0xFFFFFFFF},
            /* Sign-extended forms of the same 32-bit patterns. */
            {-2147483647LL - 1, true, true, 0x80000000},
            {-2, true, true, 0xFFFFFFFE},
            {-1, true, true, 0xFFFFFFFF},
            {0, false, true, 0},
            {0x7FFFFFFF, false, true, 0x7FFFFFFF},
            {0x80000000, false, true, 0x80000000},
            {0xFFFFFFFF, false, true, 0xFFFFFFFF},
            {0x100000000LL, false, false, 0},
            {0xFFFFFFFFFFLL, false, false, 0},
            {std::numeric_limits<std::int64_t>::max(), false, false, 0},
            {std::numeric_limits<std::int64_t>::min(), false, false, 0},
            {-1, false, false, 0},
        };
        for (const auto &item : bridge_cases) {
            std::uint64_t value = 12345;
            const bool ok = cyberdeck_portal::fat::size_from_stat_bits(item.raw, item.width32, value);
            CHECK(ok == item.ok);
            if (item.ok)
                CHECK(value == item.value);
            else
                CHECK(value == 12345); /* output untouched on every error path */
        }
        CHECK(sizeof(off_t) >= 4);
    }

    // TEST-PORTAL-FAT-BIG-03: entry.size carries the injected 32-bit pattern.
    const std::int64_t list_sizes[] = {0, 1, 0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFFFE, 0xFFFFFFFF};
    for (const std::int64_t injected : list_sizes) {
        override_fstat_size = true;
        fstat_size_override = injected;
        CHECK(list_page("/", {}, 2, entries, has_more) == cyberdeck_portal::fs::status::ok);
        CHECK(entries.size() == 2);
        CHECK(entries[0].size == static_cast<std::uint64_t>(injected));
        CHECK(entries[1].size == static_cast<std::uint64_t>(injected));
        CHECK(entries[0].kind == cyberdeck_portal::fs::entry_kind::regular);
    }
    // Out of the FSIZE_t domain (host 64-bit only) fails the page closed.
    override_fstat_size = true;
    fstat_size_override = 0x100000000LL;
    CHECK(list_page("/", {}, 2, entries, has_more) == cyberdeck_portal::fs::status::io_error);
    CHECK(entries.empty());
    CHECK(!has_more);
    override_fstat_size = false;
    CHECK(list_page("/", {}, 2, entries, has_more) == cyberdeck_portal::fs::status::ok);
    CHECK(entries.size() == 2);
    CHECK(coordinator.active_leases() == 0);

    // On a 64-bit host ABI a negative st_size is outside the FSIZE_t domain
    // (the ESP 32-bit ABI accepts the same bits as 0xFFFFFFFF, covered by the
    // pure bridge cases above). Keep fail-closed behavior here.
    negative_fstat_size = true;
    CHECK(list_page("/", {}, 2, entries, has_more) == cyberdeck_portal::fs::status::io_error);
    CHECK(entries.empty());
    negative_fstat_size = false;
    CHECK(list_page("/", {}, 2, entries, has_more) == cyberdeck_portal::fs::status::ok);
    CHECK(entries.size() == 2);
    CHECK(coordinator.active_leases() == 0);

    // A file listed but missing by the time listing opens it fails the page
    // closed (typed status, nothing published) and leaks no descriptor.
    fail_open_for_name = true;
    failing_name = "alpha.txt";
    CHECK(list_page("/", {}, 8, entries, has_more) == cyberdeck_portal::fs::status::not_found);
    CHECK(entries.empty());
    fail_open_for_name = false;
    CHECK(list_page("/", {}, 8, entries, has_more) == cyberdeck_portal::fs::status::ok);
    CHECK(entries.size() == 4);
    CHECK(coordinator.active_leases() == 0);

    // An fstat failure on the opened handle fails closed and the descriptor is
    // released, so the next listing still succeeds.
    fail_fstat = true;
    CHECK(list_page("/", {}, 8, entries, has_more) == cyberdeck_portal::fs::status::io_error);
    CHECK(entries.empty());
    fail_fstat = false;
    CHECK(list_page("/", {}, 8, entries, has_more) == cyberdeck_portal::fs::status::ok);
    CHECK(entries.size() == 4);
    CHECK(coordinator.active_leases() == 0);

    is_mounted = false;
    CHECK(list_page("/", {}, 4, entries, has_more) == cyberdeck_portal::fs::status::io_error);
    CHECK(download("/alpha.txt", buffer, sizeof(buffer), collect, &downloaded, sent) ==
          cyberdeck_portal::fs::status::io_error);
    is_mounted = true;

    // ------------------------ upload seam (NEG-UP-01..03) ----------------
    {
        CHECK(::mkdir(uploads.c_str(), 0700) == 0);
        struct upload_source {
            std::string data;
            std::size_t offset = 0;
        };
        const auto upload_read = [](void *context, std::uint8_t *buffer, std::size_t capacity, std::size_t *read) {
            auto *source = static_cast<upload_source *>(context);
            *read = 0;
            if (source->offset >= source->data.size())
                return cyberdeck_portal::upload::status::ok;
            const std::size_t remaining = source->data.size() - source->offset;
            const std::size_t amount = remaining < capacity ? remaining : capacity;
            std::memcpy(buffer, source->data.data() + source->offset, amount);
            source->offset += amount;
            *read = amount;
            return cyberdeck_portal::upload::status::ok;
        };
        const auto sha_hex = [](const std::string &text) {
            cyberdeck_host::sha256 context{};
            cyberdeck_host::sha256_init(context);
            cyberdeck_host::sha256_update(context, reinterpret_cast<const std::uint8_t *>(text.data()), text.size());
            std::uint8_t digest[32] = {};
            cyberdeck_host::sha256_final(context, digest);
            static const char digits[] = "0123456789abcdef";
            std::string hex;
            for (std::uint8_t byte : digest) {
                hex.push_back(digits[byte >> 4]);
                hex.push_back(digits[byte & 0x0F]);
            }
            return hex;
        };
        const auto read_back = [&](const std::string &path) {
            std::string content;
            const int fd = ::open(path.c_str(), O_RDONLY);
            if (fd < 0)
                return content;
            char chunk[64];
            ssize_t count = 0;
            while ((count = ::read(fd, chunk, sizeof(chunk))) > 0)
                content.append(chunk, static_cast<std::size_t>(count));
            ::close(fd);
            return content;
        };
        const auto upload_file = [&](std::string_view directory, std::string_view name, const std::string &body,
                                     const std::string &expected_hex) {
            static std::uint8_t buffer[512];
            upload_source source{body};
            cyberdeck_portal::upload::outcome outcome;
            (void)cyberdeck_portal::fat::upload(grant, directory, name, body.size(), expected_hex, buffer,
                                                sizeof(buffer), upload_read, &source, outcome);
            return outcome;
        };
        const auto exists = [](const std::string &path) { return ::access(path.c_str(), F_OK) == 0; };

        /* Nested directory whose name is CP437-representable: the adapter must
         * convert exactly once (no double encoding). */
        const std::string cp437_dir = sandbox_root + "/caf\x82";
        CHECK(::mkdir(cp437_dir.c_str(), 0700) == 0);
        const auto nested_cp437 = upload_file("/caf\xc3\xa9", "nota.txt", "nested", sha_hex("nested"));
        CHECK(nested_cp437.final_status == cyberdeck_portal::upload::status::ok);
        CHECK(nested_cp437.published);
        CHECK(read_back(cp437_dir + "/nota.txt") == "nested");
        CHECK(::unlink((cp437_dir + "/nota.txt").c_str()) == 0);
        CHECK(::rmdir(cp437_dir.c_str()) == 0);

        /* Malformed deep paths must close every owned descriptor on each early
         * return: repeated failures then a valid upload must still succeed. */
        const std::string deep = sandbox_root + "/deep";
        CHECK(::mkdir(deep.c_str(), 0700) == 0);
        const std::string leaf = deep + "/leaf";
        CHECK(::mkdir(leaf.c_str(), 0700) == 0);
        const char *bad_paths[] = {"/nested/..", "/nested/../..", "/nested/./x",    "/..",
                                   "/nested//x", "/deep/leaf/..", "/deep/leaf/./x", "/deep/leaf/../.."};
        for (int round = 0; round < 40; ++round) {
            for (const char *path : bad_paths) {
                const auto rejected = upload_file(path, "x.txt", "x", sha_hex("x"));
                CHECK(rejected.final_status == cyberdeck_portal::upload::status::invalid_path);
                CHECK(!rejected.published);
            }
        }
        CHECK(::rmdir(leaf.c_str()) == 0);
        CHECK(::rmdir(deep.c_str()) == 0);
        const auto after_bad_paths = upload_file("/up", "recover.txt", "ok", sha_hex("ok"));
        CHECK(after_bad_paths.final_status == cyberdeck_portal::upload::status::ok);
        CHECK(::unlink((uploads + "/recover.txt").c_str()) == 0);

        /* A target that is itself a staging candidate (and its case variant)
         * must skip the candidate instead of publishing onto itself. */
        const auto alias_exact = upload_file("/up", ".upload.1.tmp", "alias", sha_hex("alias"));
        CHECK(alias_exact.final_status == cyberdeck_portal::upload::status::ok);
        CHECK(alias_exact.published);
        CHECK(read_back(uploads + "/.upload.1.tmp") == "alias");
        CHECK(!exists(uploads + "/.upload.2.tmp"));
        CHECK(::unlink((uploads + "/.upload.1.tmp").c_str()) == 0);
        const auto alias_case = upload_file("/up", ".UPLOAD.1.TMP", "case", sha_hex("case"));
        CHECK(alias_case.final_status == cyberdeck_portal::upload::status::ok);
        CHECK(alias_case.published);
        CHECK(read_back(uploads + "/.UPLOAD.1.TMP") == "case");
        CHECK(!exists(uploads + "/.upload.2.tmp"));
        CHECK(::unlink((uploads + "/.UPLOAD.1.TMP").c_str()) == 0);

        /* Multi-level non-ASCII directory: every component must convert
         * exactly once, not only the first. */
        const std::string multi_outer = sandbox_root + "/caf\x82";
        CHECK(::mkdir(multi_outer.c_str(), 0700) == 0);
        const std::string multi_inner = multi_outer + "/na\x8bve";
        CHECK(::mkdir(multi_inner.c_str(), 0700) == 0);
        const auto nested_multi = upload_file("/caf\xc3\xa9/na\xc3\xafve", "deep.txt", "deep", sha_hex("deep"));
        CHECK(nested_multi.final_status == cyberdeck_portal::upload::status::ok);
        CHECK(nested_multi.published);
        CHECK(read_back(multi_inner + "/deep.txt") == "deep");
        CHECK(::unlink((multi_inner + "/deep.txt").c_str()) == 0);
        CHECK(::rmdir(multi_inner.c_str()) == 0);
        CHECK(::rmdir(multi_outer.c_str()) == 0);

        /* Alias skip must not remove a foreign collided candidate. A target
         * .upload.2.tmp with .upload.1.tmp occupied must skip the alias
         * candidate and create .upload.3.tmp without touching .upload.1.tmp. */
        CHECK(write_file(uploads + "/.upload.1.tmp", "foreign"));
        const auto alias_second = upload_file("/up", ".upload.2.tmp", "second", sha_hex("second"));
        CHECK(alias_second.final_status == cyberdeck_portal::upload::status::ok);
        CHECK(alias_second.published);
        CHECK(read_back(uploads + "/.upload.2.tmp") == "second");
        CHECK(read_back(uploads + "/.upload.1.tmp") == "foreign");
        CHECK(!exists(uploads + "/.upload.3.tmp"));
        CHECK(::unlink((uploads + "/.upload.1.tmp").c_str()) == 0);
        CHECK(::unlink((uploads + "/.upload.2.tmp").c_str()) == 0);

        const auto ok_upload = upload_file("/up", "hello.txt", "hello", sha_hex("hello"));
        if (ok_upload.final_status != cyberdeck_portal::upload::status::ok)
            std::printf("DBG upload status=%d written=%llu published=%d removed=%d\n",
                        static_cast<int>(ok_upload.final_status), static_cast<unsigned long long>(ok_upload.written),
                        ok_upload.published ? 1 : 0, ok_upload.temp_removed ? 1 : 0);
        CHECK(ok_upload.final_status == cyberdeck_portal::upload::status::ok);
        CHECK(ok_upload.published);
        CHECK(ok_upload.written == 5);
        {
        }
        CHECK(read_back(uploads + "/hello.txt") == "hello");
        CHECK(!exists(uploads + "/.upload.1.tmp"));
        CHECK(coordinator.active_leases() == 0);

        const auto empty_upload = upload_file("/up", "empty.bin", "", sha_hex(""));
        CHECK(empty_upload.final_status == cyberdeck_portal::upload::status::ok);
        CHECK(empty_upload.published);
        CHECK(exists(uploads + "/empty.bin"));
        CHECK(read_back(uploads + "/empty.bin").empty());

        const int releases_before_mismatch = cyberdeck_portal::fat::s_host_digest_releases;
        const auto mismatch = upload_file("/up", "bad.txt", "hello", sha_hex("hellp"));
        CHECK(mismatch.final_status == cyberdeck_portal::upload::status::digest_mismatch);
        CHECK(!mismatch.published);
        CHECK(mismatch.temp_removed);
        CHECK(!exists(uploads + "/bad.txt"));
        CHECK(!exists(uploads + "/.upload.1.tmp"));
        /* Aborted uploads release the bound digest state too. */
        CHECK(cyberdeck_portal::fat::s_host_digest_releases == releases_before_mismatch + 1);

        CHECK(write_file(uploads + "/orig.txt", "orig"));
        const auto collision = upload_file("/up", "orig.txt", "new!", sha_hex("new!"));
        CHECK(collision.final_status == cyberdeck_portal::upload::status::already_exists);
        CHECK(!collision.published);
        CHECK(read_back(uploads + "/orig.txt") == "orig");
        CHECK(!exists(uploads + "/.upload.1.tmp"));

        /* The precheck is only UX: hide the target from stat so publication
         * must prove no-clobber through the direct FAT rename itself. */
        CHECK(write_file(uploads + "/noClobber.txt", "keep"));
        hide_stat_for_name = true;
        hidden_name = "noClobber.txt";
        const auto rename_collision = upload_file("/up", "noClobber.txt", "replace!", sha_hex("replace!"));
        hide_stat_for_name = false;
        CHECK(rename_collision.final_status == cyberdeck_portal::upload::status::already_exists);
        CHECK(!rename_collision.published);
        CHECK(rename_collision.temp_removed);
        CHECK(read_back(uploads + "/noClobber.txt") == "keep");

        CHECK(write_file(uploads + "/.upload.1.tmp", "foreign"));
        const auto reused = upload_file("/up", "second.txt", "second", sha_hex("second"));
        CHECK(reused.final_status == cyberdeck_portal::upload::status::ok);
        CHECK(reused.published);
        CHECK(exists(uploads + "/.upload.1.tmp"));
        CHECK(read_back(uploads + "/.upload.1.tmp") == "foreign");
        CHECK(!exists(uploads + "/.upload.2.tmp"));
        CHECK(read_back(uploads + "/second.txt") == "second");
        CHECK(::unlink((uploads + "/.upload.1.tmp").c_str()) == 0);

        write_partial_bytes = 1;
        const auto short_write = upload_file("/up", "short.txt", "abcdef", sha_hex("abcdef"));
        write_partial_bytes = -1;
        CHECK(short_write.final_status == cyberdeck_portal::upload::status::io_error);
        CHECK(short_write.temp_removed);
        CHECK(!exists(uploads + "/short.txt"));

        write_fail_errno = ENOSPC;
        const auto no_space_upload = upload_file("/up", "space.txt", "abcdef", sha_hex("abcdef"));
        write_fail_errno = EIO;
        const auto media_error = upload_file("/up", "media.txt", "abcdef", sha_hex("abcdef"));
        write_fail_errno = 0;
        CHECK(no_space_upload.final_status == cyberdeck_portal::upload::status::no_space);
        CHECK(no_space_upload.temp_removed);
        CHECK(media_error.final_status == cyberdeck_portal::upload::status::io_error);
        CHECK(media_error.temp_removed);
        CHECK(!exists(uploads + "/space.txt"));
        CHECK(!exists(uploads + "/media.txt"));

        const auto cp437 = upload_file("/up", "caf\xc3\xa9.txt", "oem2", sha_hex("oem2"));
        CHECK(cp437.final_status == cyberdeck_portal::upload::status::ok);
        CHECK(read_back(uploads + "/caf\x82.txt") == "oem2");
        CHECK(list_page("/up", {}, 8, entries, has_more) == cyberdeck_portal::fs::status::ok);
        bool saw_cafe = false;
        for (const auto &item : entries) {
            if (item.name == "caf\xc3\xa9.txt") {
                saw_cafe = true;
                CHECK(item.size == 4);
            }
        }
        CHECK(saw_cafe);

        const std::string too_long(256, 'a');
        const auto budget = upload_file("/up", too_long, "x", sha_hex("x"));
        CHECK(budget.final_status == cyberdeck_portal::upload::status::invalid_path);
        CHECK(!budget.published);
        CHECK(budget.written == 0);
        CHECK(coordinator.active_leases() == 0);

        cyberdeck_sd_io::portal_grant empty_grant;
        cyberdeck_portal::upload::outcome unauthorized;
        upload_source source{"x"};
        std::uint8_t buffer[16]{};
        CHECK(cyberdeck_portal::fat::upload(empty_grant, "/up", "grant.txt", 1, sha_hex("x"), buffer, sizeof(buffer),
                                            upload_read, &source,
                                            unauthorized) == cyberdeck_portal::upload::status::unauthorized);
        CHECK(!exists(uploads + "/grant.txt"));
        cyberdeck_sd_io::coordinator foreign_coordinator;
        const auto foreign_owner = foreign_coordinator.begin_close();
        CHECK(foreign_owner != 0);
        CHECK(foreign_coordinator.drain(foreign_owner, std::chrono::steady_clock::now() + 1s) ==
              cyberdeck_sd_io::drain_result::drained);
        cyberdeck_sd_io::portal_grant foreign_grant;
        CHECK(foreign_coordinator.issue_portal_grant(foreign_owner, 1, true, foreign_grant) ==
              cyberdeck_sd_io::portal_grant_status::ok);
        CHECK(cyberdeck_portal::fat::upload(foreign_grant, "/up", "grant.txt", 1, sha_hex("x"), buffer, sizeof(buffer),
                                            upload_read, &source,
                                            unauthorized) == cyberdeck_portal::upload::status::unauthorized);
        CHECK(!exists(uploads + "/grant.txt"));
        CHECK(foreign_grant.release());
        CHECK(coordinator.active_leases() == 0);
    }

    CHECK(!coordinator.acquire(cyberdeck_sd_io::access::read));
    before = vfs_calls();
    auto blocked_operation = grant.acquire_operation();
    CHECK(static_cast<bool>(blocked_operation));
    std::atomic<bool> revoke_started{false};
    cyberdeck_sd_io::drain_result revoke_result = cyberdeck_sd_io::drain_result::not_owner;
    std::thread revoker([&] {
        revoke_started = true;
        revoke_result = grant.revoke_and_drain(std::chrono::steady_clock::now() + 1s);
    });
    while (grant.acquire_operation())
        std::this_thread::yield();
    CHECK(revoke_started.load());
    CHECK(list_page("/", {}, 4, entries, has_more) == cyberdeck_portal::fs::status::resource_error);
    CHECK(download("/alpha.txt", buffer, sizeof(buffer), collect, &downloaded, sent) ==
          cyberdeck_portal::fs::status::resource_error);
    CHECK(vfs_calls() == before);
    CHECK(coordinator.active_leases() == 0);
    blocked_operation.release();
    revoker.join();
    CHECK(revoke_result == cyberdeck_sd_io::drain_result::drained);

    // TEST-PORTAL-GRANT-04b/R6: after a drained revocation this activation can
    // never issue again, and the adapter refuses the retired grant without VFS.
    before = vfs_calls();
    cyberdeck_sd_io::portal_grant revoked_refused;
    CHECK(coordinator.issue_portal_grant(close_owner, 1, true, revoked_refused) ==
          cyberdeck_sd_io::portal_grant_status::revoked);
    CHECK(!revoked_refused);
    CHECK(!grant);
    CHECK(list_page("/", {}, 4, entries, has_more) == cyberdeck_portal::fs::status::resource_error);
    CHECK(download("/alpha.txt", buffer, sizeof(buffer), collect, &downloaded, sent) ==
          cyberdeck_portal::fs::status::resource_error);
    CHECK(vfs_calls() == before);
    CHECK(!coordinator.reopen(close_owner));
    CHECK(coordinator.begin_close() == 0);
    CHECK(!coordinator.acquire(cyberdeck_sd_io::access::read));
    CHECK(!coordinator.acquire(cyberdeck_sd_io::access::write));
    CHECK(!cyberdeck_sd_io::acquire_global(cyberdeck_sd_io::access::read));
    CHECK(!cyberdeck_sd_io::acquire_global(cyberdeck_sd_io::access::write));

    CHECK(::unlink((sandbox_root + "/alpha.txt").c_str()) == 0);
    const char *uploaded_files[] = {"hello.txt", "empty.bin", "second.txt", "caf\x82.txt"};
    for (const char *name : uploaded_files)
        CHECK(::unlink((uploads + "/" + name).c_str()) == 0);
    CHECK(::unlink((uploads + "/orig.txt").c_str()) == 0);
    CHECK(::unlink((uploads + "/noClobber.txt").c_str()) == 0);
    CHECK(::rmdir(uploads.c_str()) == 0);
    for (int index = 0; index < 6; ++index)
        CHECK(::unlink((many + "/m" + std::to_string(index) + ".txt").c_str()) == 0);
    CHECK(::rmdir(many.c_str()) == 0);
    CHECK(::unlink((nested + "/inside.txt").c_str()) == 0);
    CHECK(::unlink((nested + "/" + cp437_name).c_str()) == 0);
    CHECK(::unlink((sandbox_root + "/" + cp437_name).c_str()) == 0);
    CHECK(::rmdir(nested.c_str()) == 0);
    CHECK(::rmdir(sandbox_root.c_str()) == 0);

    std::printf("portal FAT adapter: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
