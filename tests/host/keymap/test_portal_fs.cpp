#include "apps/portal/cyberdeck_portal_fs.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace {

using namespace cyberdeck_portal::fs;
int checks = 0;
int failures = 0;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

struct handle {
    int fd = -1;
    DIR *directory = nullptr;
};

struct test_fs {
    bool swap_directory_before_open = false;
    bool swap_file_before_open = false;
    int directory_reads_before_failure = -1;
    int file_reads_before_failure = -1;
    bool truncate_before_read = false;
    bool swap_link_before_rename = false;
    bool swap_link_before_remove = false;
    bool vanish_file_before_open = false;
    std::string replace_regular_before_open;
    bool fail_stat_open = false;
    std::string fail_open_component;
    int regular_opens = 0;
    int stat_open_calls = 0;
    int live_handles = 0;
    std::string root_path;
    std::string outside_path;
};

bool info_from_stat(const struct stat &metadata, file_info &out) {
    out.kind = S_ISREG(metadata.st_mode)   ? entry_kind::regular
               : S_ISDIR(metadata.st_mode) ? entry_kind::directory
               : S_ISLNK(metadata.st_mode) ? entry_kind::symlink
                                           : entry_kind::other;
    out.size = metadata.st_size < 0 ? 0 : static_cast<std::uint64_t>(metadata.st_size);
    out.identity_device = static_cast<std::uint64_t>(metadata.st_dev);
    out.identity_object = static_cast<std::uint64_t>(metadata.st_ino);
    return true;
}

status map_open_error(int error, bool opening_directory) {
    if (error == EEXIST)
        return status::already_exists;
    if (error == ENOENT)
        return status::not_found;
    if (error == ENOTDIR || (opening_directory && error == ELOOP))
        return status::not_directory;
    if (!opening_directory && (error == ELOOP || error == EISDIR))
        return status::not_regular;
    return status::io_error;
}

status open_directory_at(void *opaque, void *parent_opaque, const char *name, std::size_t length, void **out_handle) {
    *out_handle = nullptr;
    auto &context = *static_cast<test_fs *>(opaque);
    auto &parent = *static_cast<handle *>(parent_opaque);
    const std::string component(name, length);
    if (context.swap_directory_before_open && component == "sub") {
        context.swap_directory_before_open = false;
        const std::string old = context.root_path + "/sub-old";
        if (rename((context.root_path + "/sub").c_str(), old.c_str()) != 0 ||
            symlink(context.outside_path.c_str(), (context.root_path + "/sub").c_str()) != 0)
            return status::io_error;
    }
    int fd = openat(parent.fd, component.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return map_open_error(errno, true);
    auto *opened = new handle{};
    opened->fd = fd;
    opened->directory = fdopendir(fd);
    if (opened->directory == nullptr) {
        close(fd);
        delete opened;
        return status::io_error;
    }
    ++context.live_handles;
    *out_handle = opened;
    return status::ok;
}

status open_regular_at(void *opaque, void *parent_opaque, const char *name, std::size_t length, void **out_handle) {
    *out_handle = nullptr;
    auto &context = *static_cast<test_fs *>(opaque);
    auto &parent = *static_cast<handle *>(parent_opaque);
    const std::string component(name, length);
    ++context.regular_opens;
    if (!context.fail_open_component.empty() && component == context.fail_open_component)
        return status::not_found;
    if (context.vanish_file_before_open && component == "b.txt") {
        /* The entry was listed but disappears before the listing opens it. */
        context.vanish_file_before_open = false;
        (void)unlink((context.root_path + "/b.txt").c_str());
        return status::not_found;
    }
    if (!context.replace_regular_before_open.empty() && component == context.replace_regular_before_open) {
        /* Replace the listed name with a brand-new file of the same size before
         * the second stage opens it: a new inode is guaranteed because the old
         * file still exists while the replacement is created. */
        context.replace_regular_before_open.clear();
        const std::string fresh = component + ".fresh";
        const int writer = openat(parent.fd, fresh.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (writer < 0)
            return status::io_error;
        const char payload[] = "bravo\n";
        const bool written = write(writer, payload, sizeof(payload) - 1) == static_cast<ssize_t>(sizeof(payload) - 1);
        if (close(writer) != 0 || !written) {
            (void)unlinkat(parent.fd, fresh.c_str(), 0);
            return status::io_error;
        }
        if (renameat(parent.fd, fresh.c_str(), parent.fd, component.c_str()) != 0)
            return status::io_error;
    }
    if (context.swap_file_before_open && component == "target.txt") {
        context.swap_file_before_open = false;
        const std::string old = context.root_path + "/target-old.txt";
        if (rename((context.root_path + "/target.txt").c_str(), old.c_str()) != 0 ||
            symlink((context.outside_path + "/secret.txt").c_str(), (context.root_path + "/target.txt").c_str()) != 0)
            return status::io_error;
    }
    int fd = openat(parent.fd, component.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return map_open_error(errno, false);
    struct stat metadata{};
    if (fstat(fd, &metadata) != 0 || !S_ISREG(metadata.st_mode)) {
        close(fd);
        return S_ISDIR(metadata.st_mode) ? status::not_regular : status::io_error;
    }
    auto *opened = new handle{};
    opened->fd = fd;
    ++context.live_handles;
    *out_handle = opened;
    return status::ok;
}

read_directory_result read_directory(void *opaque, void *handle_opaque, entry *out) {
    auto &context = *static_cast<test_fs *>(opaque);
    if (context.directory_reads_before_failure == 0) {
        context.directory_reads_before_failure = -1;
        return read_directory_result::error;
    }
    if (context.directory_reads_before_failure > 0)
        --context.directory_reads_before_failure;
    auto &directory = *static_cast<handle *>(handle_opaque);
    errno = 0;
    dirent *item = readdir(directory.directory);
    if (item == nullptr)
        return errno == 0 ? read_directory_result::end : read_directory_result::error;
    out->name = item->d_name;
    struct stat metadata{};
    if (fstatat(directory.fd, item->d_name, &metadata, AT_SYMLINK_NOFOLLOW) != 0)
        return read_directory_result::error;
    file_info details{};
    info_from_stat(metadata, details);
    out->kind = details.kind;
    out->identity_device = details.identity_device;
    out->identity_object = details.identity_object;
    return read_directory_result::entry;
}

bool stat_open_file(void *opaque, void *handle_opaque, file_info *out) {
    auto &context = *static_cast<test_fs *>(opaque);
    ++context.stat_open_calls;
    if (context.fail_stat_open)
        return false;
    struct stat metadata{};
    return fstat(static_cast<handle *>(handle_opaque)->fd, &metadata) == 0 && info_from_stat(metadata, *out);
}

std::ptrdiff_t read_file(void *opaque, void *handle_opaque, std::uint8_t *buffer, std::size_t capacity) {
    auto &context = *static_cast<test_fs *>(opaque);
    if (context.truncate_before_read) {
        context.truncate_before_read = false;
        const int writer = open((context.root_path + "/b.txt").c_str(), O_WRONLY | O_CLOEXEC);
        if (writer < 0)
            return -1;
        const int truncate_result = ftruncate(writer, 2);
        close(writer);
        if (truncate_result != 0)
            return -1;
    }
    if (context.file_reads_before_failure == 0) {
        context.file_reads_before_failure = -1;
        return -1;
    }
    if (context.file_reads_before_failure > 0)
        --context.file_reads_before_failure;
    return read(static_cast<handle *>(handle_opaque)->fd, buffer, capacity);
}

void close_handle(void *opaque, void *handle_opaque) {
    auto &context = *static_cast<test_fs *>(opaque);
    auto *opened = static_cast<handle *>(handle_opaque);
    if (opened->directory != nullptr)
        closedir(opened->directory);
    else if (opened->fd >= 0)
        close(opened->fd);
    delete opened;
    --context.live_handles;
}

status create_directory_at(void *, void *parent_opaque, const char *name, std::size_t length) {
    const std::string component(name, length);
    if (mkdirat(static_cast<handle *>(parent_opaque)->fd, component.c_str(), 0700) == 0)
        return status::ok;
    return errno == EEXIST ? status::already_exists : map_open_error(errno, true);
}

status rename_no_replace_at(void *opaque, void *source_parent_opaque, const char *source_name,
                            std::size_t source_length, void *destination_parent_opaque, const char *destination_name,
                            std::size_t destination_length) {
    auto &context = *static_cast<test_fs *>(opaque);
    const std::string source(source_name, source_length);
    const std::string destination(destination_name, destination_length);
    if (context.swap_link_before_rename && source == "swappable.txt") {
        context.swap_link_before_rename = false;
        const std::string root = context.root_path + "/rw";
        if (rename((root + "/swappable.txt").c_str(), (root + "/swappable-old.txt").c_str()) != 0 ||
            symlink((context.outside_path + "/secret.txt").c_str(), (root + "/swappable.txt").c_str()) != 0)
            return status::io_error;
    }
    const long result =
        syscall(SYS_renameat2, static_cast<handle *>(source_parent_opaque)->fd, source.c_str(),
                static_cast<handle *>(destination_parent_opaque)->fd, destination.c_str(), RENAME_NOREPLACE);
    if (result == 0)
        return status::ok;
    return map_open_error(errno, false);
}

status remove_at(void *opaque, void *parent_opaque, const char *name, std::size_t length, bool directory) {
    auto &context = *static_cast<test_fs *>(opaque);
    const std::string component(name, length);
    if (context.swap_link_before_remove && component == "swappable.txt") {
        context.swap_link_before_remove = false;
        const std::string root = context.root_path + "/rw";
        if (rename((root + "/swappable.txt").c_str(), (root + "/swappable-old.txt").c_str()) != 0 ||
            symlink((context.outside_path + "/secret.txt").c_str(), (root + "/swappable.txt").c_str()) != 0)
            return status::io_error;
    }
    if (unlinkat(static_cast<handle *>(parent_opaque)->fd, component.c_str(), directory ? AT_REMOVEDIR : 0) == 0)
        return status::ok;
    if (errno == ENOENT)
        return status::not_found;
    if (errno == ENOTEMPTY)
        return status::not_empty;
    if (errno == EEXIST)
        return status::not_empty;
    if (errno == ENOTDIR || errno == EISDIR)
        return directory ? status::not_directory : status::not_regular;
    return status::io_error;
}

status failing_create(void *, void *, const char *, std::size_t) {
    return status::io_error;
}

status failing_rename(void *, void *, const char *, std::size_t, void *, const char *, std::size_t) {
    return status::io_error;
}

status failing_remove(void *, void *, const char *, std::size_t, bool) {
    return status::io_error;
}

filesystem_ops make_ops(test_fs &context) {
    return {&context,  open_directory_at,    open_regular_at,       read_directory, stat_open_file,
            read_file, &create_directory_at, &rename_no_replace_at, &remove_at,     close_handle};
}

bool write_file(const std::string &path, std::string_view bytes) {
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    const auto written = write(fd, bytes.data(), bytes.size());
    const bool ok = written == static_cast<ssize_t>(bytes.size());
    close(fd);
    return ok;
}

bool read_whole(const std::string &path, std::string &out) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    out.clear();
    char chunk[64];
    for (;;) {
        const ssize_t count = read(fd, chunk, sizeof(chunk));
        if (count < 0) {
            close(fd);
            return false;
        }
        if (count == 0)
            break;
        out.append(chunk, static_cast<std::size_t>(count));
    }
    close(fd);
    return true;
}

bool path_exists(const std::string &path) {
    struct stat metadata{};
    return lstat(path.c_str(), &metadata) == 0;
}

bool is_symlink(const std::string &path) {
    struct stat metadata{};
    return lstat(path.c_str(), &metadata) == 0 && S_ISLNK(metadata.st_mode);
}

struct fixture {
    std::string path;
    std::string outside;
    handle root;
    test_fs context;

    fixture() {
        char root_template[] = "/tmp/opencode/portal-fs-XXXXXX";
        char outside_template[] = "/tmp/opencode/portal-outside-XXXXXX";
        char *made_root = mkdtemp(root_template);
        char *made_outside = mkdtemp(outside_template);
        if (made_root == nullptr || made_outside == nullptr)
            return;
        path = made_root;
        outside = made_outside;
        mkdir((path + "/sub").c_str(), 0700);
        mkdir((path + "/empty").c_str(), 0700);
        mkdir((outside + "/sub").c_str(), 0700);
        write_file(path + "/a.txt", "alpha\n");
        write_file(path + "/b.txt", "bravo\n");
        write_file(path + "/c.txt", "charlie\n");
        write_file(path + "/target.txt", "inside");
        write_file(path + "/sub/nested.txt", "nested");
        write_file(outside + "/secret.txt", "outside-secret");
        symlink((outside + "/secret.txt").c_str(), (path + "/linked.txt").c_str());
        symlink(outside.c_str(), (path + "/linkdir").c_str());
        root.fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        context.root_path = path;
        context.outside_path = outside;
    }

    ~fixture() {
        if (root.fd >= 0)
            close(root.fd);
        if (!path.empty()) {
            const std::string command = "rm -rf -- '" + path + "' '" + outside + "'";
            std::system(command.c_str());
        }
    }

    bool ready() const {
        return root.fd >= 0;
    }
};

struct collected {
    std::string bytes;
    bool reject = false;
    int reject_after_published = -1;
};

bool collect(void *opaque, const std::uint8_t *bytes, std::size_t length) {
    auto &result = *static_cast<collected *>(opaque);
    if (result.reject || (result.reject_after_published >= 0 &&
                          result.bytes.size() >= static_cast<std::size_t>(result.reject_after_published)))
        return false;
    result.bytes.append(reinterpret_cast<const char *>(bytes), length);
    return true;
}

void path_cases() {
    CHECK(valid_path("/"));
    CHECK(valid_path("/dir/file.txt"));
    CHECK(valid_path("/caf\xc3\xa9.txt"));
    const std::string invalid[] = {"",
                                   "relative",
                                   "/../x",
                                   "/a/./b",
                                   "/a//b",
                                   "/a/",
                                   "/a\\b",
                                   std::string("/a\0b", 4),
                                   std::string("/\xc0\xaf", 3),
                                   std::string("/\xed\xa0\x80", 4)};
    for (const auto &path : invalid)
        CHECK(!valid_path(path));
}

void listing_cases(fixture &fs) {
    auto ops = make_ops(fs.context);
    std::vector<entry> page;
    bool more = false;
    CHECK(list_page(&fs.root, "/", {}, 2, page, more, ops) == status::ok);
    CHECK(page.size() == 2 && page[0].name == "a.txt" && page[1].name == "b.txt");
    CHECK(more);
    CHECK(list_page(&fs.root, "/", "b.txt", 2, page, more, ops) == status::ok);
    CHECK(page.size() == 2 && page[0].name == "c.txt" && page[1].name == "empty");
    CHECK(more);
    CHECK(list_page(&fs.root, "/", "empty", 2, page, more, ops) == status::ok);
    CHECK(page.size() == 2 && page[0].name == "sub" && page[1].name == "target.txt" && !more);
    CHECK(list_page(&fs.root, "/sub", {}, 1, page, more, ops) == status::ok);
    CHECK(page.size() == 1 && !more);
    CHECK(list_page(&fs.root, "/empty", {}, 1, page, more, ops) == status::ok);
    CHECK(page.empty() && !more);
    CHECK(std::none_of(page.begin(), page.end(),
                       [](const entry &item) { return item.name == "linked.txt" || item.name == "linkdir"; }));
    CHECK(list_page(&fs.root, "/linkdir", {}, 2, page, more, ops) == status::not_directory);
    CHECK(list_page(&fs.root, "/missing", {}, 2, page, more, ops) == status::not_found);
    CHECK(page.empty() && !more);
    CHECK(list_page(&fs.root, "/sub/../", {}, 2, page, more, ops) == status::invalid_path);
    fs.context.directory_reads_before_failure = 1;
    CHECK(list_page(&fs.root, "/", {}, 2, page, more, ops) == status::io_error);
    CHECK(page.empty() && !more);
    CHECK(fs.context.live_handles == 0);
}

void download_cases(fixture &fs) {
    auto ops = make_ops(fs.context);
    std::uint8_t buffer[3]{};
    std::uint64_t bytes = 99;
    collected output{};
    CHECK(download(&fs.root, "/sub/nested.txt", buffer, sizeof(buffer), collect, &output, bytes, ops) == status::ok);
    CHECK(output.bytes == "nested" && bytes == output.bytes.size());
    CHECK(download(&fs.root, "/", buffer, sizeof(buffer), collect, &output, bytes, ops) == status::invalid_path);
    CHECK(download(&fs.root, "/linkdir/secret.txt", buffer, sizeof(buffer), collect, &output, bytes, ops) ==
          status::not_directory);
    CHECK(download(&fs.root, "/linked.txt", buffer, sizeof(buffer), collect, &output, bytes, ops) ==
          status::not_regular);
    CHECK(download(&fs.root, "/missing.txt", buffer, sizeof(buffer), collect, &output, bytes, ops) ==
          status::not_found);
    CHECK(download(&fs.root, "/sub", buffer, sizeof(buffer), collect, &output, bytes, ops) == status::not_regular);
    output.reject = true;
    CHECK(download(&fs.root, "/target.txt", buffer, sizeof(buffer), collect, &output, bytes, ops) ==
          status::sink_error);
    output.reject = false;
    output.bytes.clear();
    fs.context.swap_directory_before_open = true;
    CHECK(download(&fs.root, "/sub/nested.txt", buffer, sizeof(buffer), collect, &output, bytes, ops) ==
          status::not_directory);
    CHECK(output.bytes.empty());

    fs.context.swap_file_before_open = true;
    CHECK(download(&fs.root, "/target.txt", buffer, sizeof(buffer), collect, &output, bytes, ops) ==
          status::not_regular);
    CHECK(output.bytes.empty());
    CHECK(fs.context.live_handles == 0);

    output = collected{};
    fs.context.truncate_before_read = true;
    CHECK(download(&fs.root, "/b.txt", buffer, sizeof(buffer), collect, &output, bytes, ops) == status::io_error);
    CHECK(output.bytes == "br" && bytes == 2);
    CHECK(fs.context.live_handles == 0);
}

void pagination_stability_cases(fixture &fs) {
    auto ops = make_ops(fs.context);
    const std::string dir = fs.path + "/page";
    CHECK(mkdir(dir.c_str(), 0700) == 0);
    write_file(dir + "/a.txt", "a");
    write_file(dir + "/b.txt", "b");
    write_file(dir + "/c.txt", "c");

    std::vector<entry> page;
    bool more = true;
    CHECK(list_page(&fs.root, "/page", {}, 0, page, more, ops) == status::invalid_path);
    CHECK(page.empty() && !more);
    CHECK(list_page(&fs.root, "/page", "a/b", 2, page, more, ops) == status::invalid_path);
    CHECK(list_page(&fs.root, "/page", "..", 2, page, more, ops) == status::invalid_path);
    CHECK(fs.context.live_handles == 0);

    CHECK(list_page(&fs.root, "/page", {}, 2, page, more, ops) == status::ok);
    CHECK(page.size() == 2 && page[0].name == "a.txt" && page[1].name == "b.txt" && more);
    // Cursor is the last emitted name, so an entry created between pages shows
    // up exactly once and no eligible name is repeated or skipped.
    CHECK(write_file(dir + "/b2.txt", "b2"));
    CHECK(list_page(&fs.root, "/page", "b.txt", 2, page, more, ops) == status::ok);
    CHECK(page.size() == 2 && page[0].name == "b2.txt" && page[1].name == "c.txt" && !more);
    CHECK(list_page(&fs.root, "/page", "c.txt", 2, page, more, ops) == status::ok);
    CHECK(page.empty() && !more);
    CHECK(fs.context.live_handles == 0);

    // An entry removed between pages disappears without aborting the walk.
    const std::string vanish = fs.path + "/vanish";
    CHECK(mkdir(vanish.c_str(), 0700) == 0);
    write_file(vanish + "/a.txt", "a");
    write_file(vanish + "/b.txt", "b");
    write_file(vanish + "/c.txt", "c");
    CHECK(list_page(&fs.root, "/vanish", {}, 2, page, more, ops) == status::ok);
    CHECK(page.size() == 2 && page[0].name == "a.txt" && page[1].name == "b.txt" && more);
    CHECK(unlink((vanish + "/c.txt").c_str()) == 0);
    CHECK(list_page(&fs.root, "/vanish", "b.txt", 2, page, more, ops) == status::ok);
    CHECK(page.empty() && !more);
    CHECK(fs.context.live_handles == 0);
}

void utf8_cursor_cases(fixture &fs) {
    auto ops = make_ops(fs.context);
    const std::string dir = fs.path + "/utf8";
    CHECK(mkdir(dir.c_str(), 0700) == 0);
    write_file(dir + "/caf\xc3\xa9.txt", "cafe");
    write_file(dir + "/zz.txt", "zz");

    std::vector<entry> page;
    bool more = true;
    CHECK(list_page(&fs.root, "/utf8", {}, 1, page, more, ops) == status::ok);
    CHECK(page.size() == 1 && page[0].name == "caf\xc3\xa9.txt" && page[0].kind == entry_kind::regular && more);
    const std::string cursor = page[0].name;
    CHECK(list_page(&fs.root, "/utf8", cursor, 1, page, more, ops) == status::ok);
    CHECK(page.size() == 1 && page[0].name == "zz.txt" && !more);

    // A name that is not valid UTF-8 is never listed and never becomes a
    // cursor, so it cannot hide a valid entry behind it.
    CHECK(write_file(dir + "/\xff.bin", "bad"));
    CHECK(list_page(&fs.root, "/utf8", {}, 2, page, more, ops) == status::ok);
    CHECK(page.size() == 2 && page[1].name == "zz.txt" && !more);
    std::uint8_t buffer[8]{};
    std::uint64_t bytes = 5;
    collected output{};
    CHECK(download(&fs.root, "/utf8/\xff.bin", buffer, sizeof(buffer), collect, &output, bytes, ops) ==
          status::invalid_path);
    CHECK(bytes == 0 && output.bytes.empty());
    CHECK(fs.context.live_handles == 0);
}

void download_stream_error_cases(fixture &fs) {
    auto ops = make_ops(fs.context);
    std::uint8_t buffer[3]{};
    std::uint64_t bytes = 99;
    collected output{};
    // "alpha\n" is read in two chunks; the second sink call fails, so only the
    // published prefix is accounted and the descriptor must still be closed.
    output.reject_after_published = 3;
    CHECK(download(&fs.root, "/a.txt", buffer, sizeof(buffer), collect, &output, bytes, ops) == status::sink_error);
    CHECK(output.bytes == "alp" && bytes == 3);
    CHECK(fs.context.live_handles == 0);

    output = collected{};
    fs.context.file_reads_before_failure = 1;
    CHECK(download(&fs.root, "/a.txt", buffer, sizeof(buffer), collect, &output, bytes, ops) == status::io_error);
    CHECK(output.bytes == "alp" && bytes == 3);
    CHECK(fs.context.live_handles == 0);

    bytes = 5;
    output = collected{};
    CHECK(download(&fs.root, "/", buffer, sizeof(buffer), collect, &output, bytes, ops) == status::invalid_path);
    CHECK(bytes == 0 && output.bytes.empty());
    CHECK(fs.context.live_handles == 0);
}

void mutation_cases(fixture &fs) {
    auto ops = make_ops(fs.context);
    CHECK(create_directory(&fs.root, "/created", ops) == status::ok);
    CHECK(create_directory(&fs.root, "/created", ops) == status::already_exists);
    CHECK(create_directory(&fs.root, "/missing/child", ops) == status::not_found);
    CHECK(rename_no_replace(&fs.root, "/a.txt", "/renamed.txt", ops) == status::ok);
    CHECK(rename_no_replace(&fs.root, "/b.txt", "/renamed.txt", ops) == status::already_exists);
    CHECK(rename_no_replace(&fs.root, "/missing.txt", "/new.txt", ops) == status::not_found);
    CHECK(rename_no_replace(&fs.root, "/renamed.txt", "/", ops) == status::invalid_path);
    CHECK(remove_file(&fs.root, "/renamed.txt", ops) == status::ok);
    CHECK(remove_file(&fs.root, "/renamed.txt", ops) == status::not_found);
    CHECK(remove_empty_directory(&fs.root, "/sub-old", ops) == status::not_empty);
    CHECK(remove_empty_directory(&fs.root, "/created", ops) == status::ok);
    CHECK(remove_empty_directory(&fs.root, "/created", ops) == status::not_found);
    CHECK(remove_empty_directory(&fs.root, "/", ops) == status::invalid_path);
    CHECK(fs.context.live_handles == 0);
}

void write_safety_cases(fixture &fs) {
    auto ops = make_ops(fs.context);
    const std::string rw = fs.path + "/rw";
    CHECK(mkdir(rw.c_str(), 0700) == 0);
    write_file(rw + "/f1.txt", "one");
    write_file(rw + "/f2.txt", "two");
    CHECK(mkdir((rw + "/dir1").c_str(), 0700) == 0);
    CHECK(mkdir((rw + "/dir2").c_str(), 0700) == 0);
    write_file(rw + "/dir2/child.txt", "child");
    CHECK(mkdir((rw + "/empty").c_str(), 0700) == 0);

    // Create: illegal paths and existing targets never create anything.
    CHECK(create_directory(&fs.root, "/", ops) == status::invalid_path);
    CHECK(create_directory(&fs.root, "/../escape", ops) == status::invalid_path);
    CHECK(create_directory(&fs.root, "/rw/f1.txt", ops) == status::already_exists);
    CHECK(create_directory(&fs.root, "/rw/newdir", ops) == status::ok);
    CHECK(create_directory(&fs.root, "/rw/newdir", ops) == status::already_exists);
    CHECK(fs.context.live_handles == 0);

    // Same source and destination is rejected before any filesystem call.
    std::string content;
    CHECK(rename_no_replace(&fs.root, "/rw/f1.txt", "/rw/f1.txt", ops) == status::invalid_path);
    CHECK(read_whole(rw + "/f1.txt", content) && content == "one");

    // Rename across directories must release both parent handles.
    CHECK(rename_no_replace(&fs.root, "/rw/f1.txt", "/rw/dir1/moved.txt", ops) == status::ok);
    CHECK(!path_exists(rw + "/f1.txt"));
    CHECK(read_whole(rw + "/dir1/moved.txt", content) && content == "one");
    CHECK(fs.context.live_handles == 0);

    // No clobber: an existing destination keeps its bytes and the source stays.
    CHECK(rename_no_replace(&fs.root, "/rw/f2.txt", "/rw/dir1/moved.txt", ops) == status::already_exists);
    CHECK(read_whole(rw + "/dir1/moved.txt", content) && content == "one");
    CHECK(read_whole(rw + "/f2.txt", content) && content == "two");
    CHECK(rename_no_replace(&fs.root, "/rw/dir1", "/rw/dir2", ops) == status::already_exists);
    CHECK(read_whole(rw + "/dir2/child.txt", content) && content == "child");
    CHECK(fs.context.live_handles == 0);

    // Missing source directory fails without leaking the opened parent.
    CHECK(rename_no_replace(&fs.root, "/rw/none/x.txt", "/rw/x.txt", ops) == status::not_found);
    CHECK(fs.context.live_handles == 0);

    // Moving a directory inside itself must fail and keep it usable.
    CHECK(rename_no_replace(&fs.root, "/rw/dir1", "/rw/dir1/inner", ops) != status::ok);
    CHECK(read_whole(rw + "/dir1/moved.txt", content) && content == "one");
    CHECK(fs.context.live_handles == 0);

    // Type mismatch never removes the wrong object.
    CHECK(remove_file(&fs.root, "/rw/dir2", ops) == status::not_regular);
    CHECK(remove_empty_directory(&fs.root, "/rw/f2.txt", ops) == status::not_directory);
    CHECK(read_whole(rw + "/dir2/child.txt", content) && content == "child");
    CHECK(read_whole(rw + "/f2.txt", content) && content == "two");
    // A non-empty directory is never removed recursively.
    CHECK(remove_empty_directory(&fs.root, "/rw/dir2", ops) == status::not_empty);
    CHECK(read_whole(rw + "/dir2/child.txt", content) && content == "child");
    CHECK(remove_empty_directory(&fs.root, "/rw/empty", ops) == status::ok);
    CHECK(!path_exists(rw + "/empty"));
    CHECK(fs.context.live_handles == 0);

    // Symlink swapped in immediately before unlink: only the directory entry
    // goes, the outside target keeps its bytes.
    write_file(rw + "/swappable.txt", "swap-source");
    fs.context.swap_link_before_remove = true;
    CHECK(remove_file(&fs.root, "/rw/swappable.txt", ops) == status::ok);
    CHECK(!path_exists(rw + "/swappable.txt"));
    CHECK(path_exists(rw + "/swappable-old.txt"));
    CHECK(read_whole(fs.outside + "/secret.txt", content) && content == "outside-secret");
    CHECK(fs.context.live_handles == 0);

    // Symlink swapped in immediately before rename: the link moves, the target
    // never becomes the destination content.
    write_file(rw + "/swappable.txt", "second-source");
    fs.context.swap_link_before_rename = true;
    CHECK(rename_no_replace(&fs.root, "/rw/swappable.txt", "/rw/moved-link.txt", ops) == status::ok);
    CHECK(is_symlink(rw + "/moved-link.txt"));
    CHECK(read_whole(fs.outside + "/secret.txt", content) && content == "outside-secret");
    CHECK(fs.context.live_handles == 0);

    // Hook failures are propagated and every opened parent handle is released.
    filesystem_ops failing_create_ops = ops;
    failing_create_ops.create_directory_at = failing_create;
    CHECK(create_directory(&fs.root, "/rw/hookdir", failing_create_ops) == status::io_error);
    CHECK(!path_exists(rw + "/hookdir"));
    CHECK(fs.context.live_handles == 0);

    filesystem_ops failing_rename_ops = ops;
    failing_rename_ops.rename_no_replace_at = failing_rename;
    CHECK(rename_no_replace(&fs.root, "/rw/f2.txt", "/rw/hookmove.txt", failing_rename_ops) == status::io_error);
    CHECK(path_exists(rw + "/f2.txt") && !path_exists(rw + "/hookmove.txt"));
    CHECK(fs.context.live_handles == 0);

    filesystem_ops failing_remove_ops = ops;
    failing_remove_ops.remove_at = failing_remove;
    CHECK(remove_file(&fs.root, "/rw/f2.txt", failing_remove_ops) == status::io_error);
    CHECK(path_exists(rw + "/f2.txt"));
    CHECK(fs.context.live_handles == 0);

    // Missing callbacks must never report success.
    filesystem_ops missing_hooks = ops;
    missing_hooks.create_directory_at = nullptr;
    missing_hooks.rename_no_replace_at = nullptr;
    missing_hooks.remove_at = nullptr;
    CHECK(create_directory(&fs.root, "/rw/no-hook", missing_hooks) != status::ok);
    CHECK(rename_no_replace(&fs.root, "/rw/f2.txt", "/rw/no-hook.txt", missing_hooks) != status::ok);
    CHECK(remove_file(&fs.root, "/rw/f2.txt", missing_hooks) != status::ok);
    CHECK(path_exists(rw + "/f2.txt"));
    CHECK(fs.context.live_handles == 0);

    // Error mapping on the read path: a missing target is not the same defect
    // as a target of the wrong type.
    std::vector<entry> page;
    bool more = true;
    CHECK(list_page(&fs.root, "/missing-dir", {}, 2, page, more, ops) == status::not_found);
    CHECK(list_page(&fs.root, "/rw/f2.txt", {}, 2, page, more, ops) == status::not_directory);
    CHECK(page.empty() && !more);
    CHECK(fs.context.live_handles == 0);
}

} // namespace

/* Two-stage listing: only the entries that reach the page are opened/statted,
 * and a candidate outside the page cannot abort it. */
void test_listing_opens_only_the_emitted_page() {
    fixture fs{};
    CHECK(fs.ready());
    if (!fs.ready())
        return;
    const auto ops = make_ops(fs.context);
    std::vector<entry> page;
    bool more = false;

    /* A failure on "c.txt" (outside a 2-entry page) must not affect the page. */
    fs.context.fail_open_component = "c.txt";
    fs.context.regular_opens = 0;
    fs.context.stat_open_calls = 0;
    CHECK(list_page(&fs.root, "/", {}, 2, page, more, ops) == status::ok);
    CHECK(page.size() == 2 && page[0].name == "a.txt" && page[1].name == "b.txt");
    CHECK(fs.context.regular_opens == 2); /* emitted page only */
    CHECK(fs.context.stat_open_calls == 2);
    CHECK(page[0].size == 6 && page[1].size == 6);
    CHECK(fs.context.live_handles == 0);

    /* When that candidate is part of the page, the changed item fails closed. */
    CHECK(list_page(&fs.root, "/", {}, 4, page, more, ops) == status::not_found);
    CHECK(page.empty());
    CHECK(!more);
    CHECK(fs.context.live_handles == 0);
    fs.context.fail_open_component.clear();

    /* A directory-only page opens no file at all. */
    fs.context.regular_opens = 0;
    CHECK(list_page(&fs.root, "/", "c.txt", 2, page, more, ops) == status::ok);
    CHECK(!page.empty());
    CHECK(fs.context.regular_opens == 0);
}

void test_listing_replaced_regular_file_fails_closed_by_identity() {
    fixture fs{};
    CHECK(fs.ready());
    if (!fs.ready())
        return;
    const auto ops = make_ops(fs.context);
    std::vector<entry> page;
    bool more = true;
    /* b.txt is listed first (stage 1) and then replaced, same name and same
     * 6-byte size, by a new inode before stage 2 opens it. Identity, not size,
     * must fail the page closed. */
    fs.context.replace_regular_before_open = "b.txt";
    CHECK(list_page(&fs.root, "/", {}, 8, page, more, ops) == status::io_error);
    CHECK(page.empty());
    CHECK(!more);
    CHECK(fs.context.replace_regular_before_open.empty());
    CHECK(fs.context.live_handles == 0);

    /* The replacement is a healthy regular file of the same size; a fresh
     * listing must succeed and never leave a descriptor behind. */
    CHECK(list_page(&fs.root, "/", {}, 8, page, more, ops) == status::ok);
    bool saw_b = false;
    for (const auto &item : page) {
        if (item.name == "b.txt") {
            saw_b = true;
            CHECK(item.kind == entry_kind::regular);
            CHECK(item.size == 6);
        }
    }
    CHECK(saw_b);
    CHECK(fs.context.live_handles == 0);
}

void test_listing_sizes_regular_files_from_the_opened_handle() {
    fixture fs{};
    CHECK(fs.ready());
    if (!fs.ready())
        return;
    const auto ops = make_ops(fs.context);
    std::vector<entry> page;
    bool more = false;
    CHECK(list_page(&fs.root, "/", {}, 8, page, more, ops) == status::ok);
    bool saw_b = false;
    bool saw_sub = false;
    for (const auto &item : page) {
        if (item.name == "b.txt") {
            saw_b = true;
            CHECK(item.kind == entry_kind::regular);
            CHECK(item.size == 6); /* "bravo\n" */
        }
        if (item.name == "sub") {
            saw_sub = true;
            CHECK(item.kind == entry_kind::directory);
            CHECK(item.size == 0);
        }
    }
    CHECK(saw_b && saw_sub);
    /* Every handle opened by the sizing pass was closed. */
    CHECK(fs.context.live_handles == 0);

    /* A listed file that disappears before the sizing open fails the page
     * closed, publishes nothing and leaks no handle. */
    fs.context.vanish_file_before_open = true;
    page.clear();
    more = true;
    CHECK(list_page(&fs.root, "/", {}, 4, page, more, ops) == status::not_found);
    CHECK(page.empty());
    CHECK(!more);
    CHECK(fs.context.live_handles == 0);

    /* An fstat failure on the opened handle also fails closed and closes it. */
    fs.context.fail_stat_open = true;
    CHECK(list_page(&fs.root, "/", {}, 4, page, more, ops) == status::io_error);
    CHECK(page.empty());
    CHECK(!more);
    CHECK(fs.context.live_handles == 0);
    fs.context.fail_stat_open = false;
    CHECK(list_page(&fs.root, "/", {}, 4, page, more, ops) == status::ok);
    CHECK(!page.empty());
    CHECK(fs.context.live_handles == 0);
}

void test_listing_sizes_are_reported_on_cursor_pages() {
    fixture fs{};
    CHECK(fs.ready());
    if (!fs.ready())
        return;
    const auto ops = make_ops(fs.context);
    const std::string dir = fs.path + "/sizes";
    CHECK(mkdir(dir.c_str(), 0700) == 0);
    /* Creation order differs from the sorted order, so the cursor walk must
     * still emit sorted pages and each page must carry the fstat size of its
     * own entries (NEG-FAT-01/06, NEG-FS-01). */
    CHECK(write_file(dir + "/c.txt", "ccc"));  /* 3 */
    CHECK(write_file(dir + "/a.txt", "a"));    /* 1 */
    CHECK(write_file(dir + "/d.txt", "dddd")); /* 4 */
    CHECK(write_file(dir + "/b.txt", "bb"));   /* 2 */

    std::vector<entry> page;
    bool more = true;
    CHECK(list_page(&fs.root, "/sizes", {}, 2, page, more, ops) == status::ok);
    CHECK(page.size() == 2 && page[0].name == "a.txt" && page[0].size == 1 && page[1].name == "b.txt" &&
          page[1].size == 2 && more);
    CHECK(list_page(&fs.root, "/sizes", "b.txt", 2, page, more, ops) == status::ok);
    CHECK(page.size() == 2 && page[0].name == "c.txt" && page[0].size == 3 && page[1].name == "d.txt" &&
          page[1].size == 4 && !more);
    CHECK(list_page(&fs.root, "/sizes", "d.txt", 2, page, more, ops) == status::ok);
    CHECK(page.empty() && !more);
    /* A cursor that is not a listed name still returns only greater names. */
    CHECK(list_page(&fs.root, "/sizes", "b2", 2, page, more, ops) == status::ok);
    CHECK(page.size() == 2 && page[0].name == "c.txt" && page[1].name == "d.txt" && !more);
    CHECK(fs.context.live_handles == 0);
}

/* NEG-FAT-19/25: the download loop must stream the full domain 0..0xFFFFFFFF
 * from the opened handle, never seek, and fail closed on a short body. */
struct synthetic_file {
    std::uint64_t size = 0;
    std::uint64_t cursor = 0;
    std::uint64_t reads = 0;
    bool short_eof = false;
    bool oversized_read = false;
    std::uint64_t eof_after = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t sinked = 0;
    std::uint64_t sink_fail_at = std::numeric_limits<std::uint64_t>::max();
};

status synthetic_open_directory(void *, void *, const char *, std::size_t, void **out) {
    static int token = 0;
    *out = &token;
    return status::ok;
}

status synthetic_open_regular(void *opaque, void *parent, const char *, std::size_t, void **out) {
    if (parent == nullptr)
        return status::invalid_path;
    *out = opaque;
    static_cast<synthetic_file *>(opaque)->cursor = 0;
    return status::ok;
}

bool synthetic_stat(void *opaque, void *, file_info *out) {
    auto *file = static_cast<synthetic_file *>(opaque);
    out->kind = entry_kind::regular;
    out->size = file->size;
    return true;
}

std::ptrdiff_t synthetic_read(void *opaque, void *, std::uint8_t *, std::size_t capacity) {
    auto *file = static_cast<synthetic_file *>(opaque);
    ++file->reads;
    if (file->oversized_read)
        return static_cast<std::ptrdiff_t>(capacity + 1);
    if (file->short_eof || file->cursor >= file->eof_after)
        return 0;
    const std::uint64_t remaining = file->size - file->cursor;
    if (remaining == 0)
        return 0;
    std::uint64_t chunk = static_cast<std::uint64_t>(capacity) < remaining ? capacity : remaining;
    if (file->cursor + chunk > file->eof_after)
        chunk = file->eof_after - file->cursor;
    file->cursor += chunk;
    return static_cast<std::ptrdiff_t>(chunk);
}

void synthetic_close(void *, void *) {}

bool synthetic_sink(void *context, const std::uint8_t *, std::size_t length) {
    auto *file = static_cast<synthetic_file *>(context);
    if (file->sinked >= file->sink_fail_at)
        return false;
    file->sinked += length;
    return true;
}

filesystem_ops synthetic_ops(synthetic_file *file) {
    filesystem_ops ops{};
    ops.context = file;
    ops.open_directory_at = synthetic_open_directory;
    ops.open_regular_at = synthetic_open_regular;
    ops.stat_open_file = synthetic_stat;
    ops.read_file = synthetic_read;
    ops.close_handle = synthetic_close;
    return ops;
}

void test_download_streams_the_full_size_domain() {
    static int root = 0;
    std::vector<std::uint8_t> buffer(64 * 1024, 0);
    const std::uint64_t sizes[] = {0,
                                   1,
                                   511,
                                   512,
                                   513,
                                   static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()),
                                   0x80000000ULL,
                                   0xFFFFFFFFULL};
    for (const std::uint64_t expected : sizes) {
        synthetic_file file{};
        file.size = expected;
        const auto ops = synthetic_ops(&file);
        std::uint64_t sent = 999;
        CHECK(download(&root, "/big.bin", buffer.data(), buffer.size(), synthetic_sink, &file, sent, ops) ==
              status::ok);
        CHECK(sent == expected);
        CHECK(file.sinked == expected);
        /* Bounded loop: ceil(size / 64 KiB) data reads plus one EOF read; no
         * allocation or work proportional to a 4 GiB file is needed. */
        const std::uint64_t chunks =
            expected == 0 ? 0 : expected / buffer.size() + (expected % buffer.size() != 0 ? 1 : 0);
        CHECK(file.reads == chunks + 1);
        if (expected == 0)
            CHECK(file.sinked == 0); /* empty file: sink never called */
    }

    /* A short body must never be reported as success. */
    {
        synthetic_file file{};
        file.size = 1000;
        file.short_eof = true;
        std::uint64_t sent = 0;
        const auto ops = synthetic_ops(&file);
        CHECK(download(&root, "/big.bin", buffer.data(), buffer.size(), synthetic_sink, &file, sent, ops) ==
              status::io_error);
        CHECK(sent == 0);
        CHECK(file.sinked == 0);
    }

    /* A body that ends after some bytes must fail closed with the partial total
     * reported, never as success: the caller can only see the truncation. */
    {
        synthetic_file file{};
        file.size = 1000;
        file.eof_after = 600;
        std::uint64_t sent = 0;
        const auto ops = synthetic_ops(&file);
        CHECK(download(&root, "/big.bin", buffer.data(), buffer.size(), synthetic_sink, &file, sent, ops) ==
              status::io_error);
        CHECK(sent == 600);
        CHECK(file.sinked == 600);
    }

    /* A read larger than the provided buffer is an error, not a wrapped count. */
    {
        synthetic_file file{};
        file.size = 10;
        file.oversized_read = true;
        std::uint64_t sent = 0;
        const auto ops = synthetic_ops(&file);
        CHECK(download(&root, "/big.bin", buffer.data(), buffer.size(), synthetic_sink, &file, sent, ops) ==
              status::io_error);
        CHECK(sent == 0);
    }

    /* Sink failure stops the stream with the typed error and its own total. */
    {
        synthetic_file file{};
        file.size = 3 * buffer.size();
        file.sink_fail_at = buffer.size();
        std::uint64_t sent = 0;
        const auto ops = synthetic_ops(&file);
        CHECK(download(&root, "/big.bin", buffer.data(), buffer.size(), synthetic_sink, &file, sent, ops) ==
              status::sink_error);
        CHECK(sent == buffer.size());
        CHECK(file.sinked == buffer.size());
    }
}

int main() {
    test_download_streams_the_full_size_domain();
    path_cases();
    fixture fs{};
    CHECK(fs.ready());
    if (fs.ready()) {
        test_listing_opens_only_the_emitted_page();
        test_listing_replaced_regular_file_fails_closed_by_identity();
        test_listing_sizes_regular_files_from_the_opened_handle();
        test_listing_sizes_are_reported_on_cursor_pages();
        listing_cases(fs);
        download_cases(fs);
        pagination_stability_cases(fs);
        utf8_cursor_cases(fs);
        download_stream_error_cases(fs);
        mutation_cases(fs);
        write_safety_cases(fs);
    }
    std::printf("portal fs: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
