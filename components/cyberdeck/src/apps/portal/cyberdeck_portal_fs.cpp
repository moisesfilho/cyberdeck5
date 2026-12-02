#include "apps/portal/cyberdeck_portal_fs.h"

#include <algorithm>
#include <limits>

namespace cyberdeck_portal::fs {
namespace {

bool valid_utf8(std::string_view text) {
    for (std::size_t i = 0; i < text.size();) {
        const auto lead = static_cast<std::uint8_t>(text[i]);
        if (lead < 0x80) {
            if (lead < 0x20 || lead == 0x7f || lead == '\\')
                return false;
            ++i;
            continue;
        }
        std::size_t count = 0;
        std::uint32_t codepoint = 0;
        if (lead >= 0xc2 && lead <= 0xdf) {
            count = 2;
            codepoint = lead & 0x1f;
        } else if (lead >= 0xe0 && lead <= 0xef) {
            count = 3;
            codepoint = lead & 0x0f;
        } else if (lead >= 0xf0 && lead <= 0xf4) {
            count = 4;
            codepoint = lead & 0x07;
        } else {
            return false;
        }
        if (text.size() - i < count)
            return false;
        for (std::size_t j = 1; j < count; ++j) {
            const auto byte = static_cast<std::uint8_t>(text[i + j]);
            if ((byte & 0xc0) != 0x80)
                return false;
            codepoint = (codepoint << 6) | (byte & 0x3f);
        }
        if ((count == 3 && codepoint < 0x800) || (count == 4 && codepoint < 0x10000) ||
            (codepoint >= 0xd800 && codepoint <= 0xdfff) || codepoint > 0x10ffff)
            return false;
        i += count;
    }
    return true;
}

bool byte_less(std::string_view left, std::string_view right) {
    const std::size_t common = std::min(left.size(), right.size());
    for (std::size_t i = 0; i < common; ++i) {
        const auto a = static_cast<std::uint8_t>(left[i]);
        const auto b = static_cast<std::uint8_t>(right[i]);
        if (a != b)
            return a < b;
    }
    return left.size() < right.size();
}

bool valid_child_name(std::string_view name) {
    return !name.empty() && name != "." && name != ".." && name.find('/') == name.npos && valid_utf8(name);
}

bool directory_operations_valid(const filesystem_ops &ops) {
    return ops.open_directory_at != nullptr && ops.close_handle != nullptr;
}

bool listing_operations_valid(const filesystem_ops &ops) {
    return directory_operations_valid(ops) && ops.read_directory != nullptr && ops.open_regular_at != nullptr &&
           ops.stat_open_file != nullptr;
}

bool download_operations_valid(const filesystem_ops &ops) {
    return directory_operations_valid(ops) && ops.open_regular_at != nullptr && ops.stat_open_file != nullptr &&
           ops.read_file != nullptr;
}

status open_parent(void *root, std::string_view path, const filesystem_ops &ops, void *&parent, bool &owns_parent,
                   std::string_view &leaf) {
    parent = root;
    owns_parent = false;
    leaf = {};
    if (root == nullptr || !valid_path(path) || path == "/" || !directory_operations_valid(ops))
        return status::invalid_path;
    const std::size_t slash = path.rfind('/');
    leaf = path.substr(slash + 1);
    if (slash == 0)
        return status::ok;
    const std::string_view parent_path = path.substr(0, slash);
    std::size_t start = 1;
    while (start < parent_path.size()) {
        const std::size_t next_slash = parent_path.find('/', start);
        const std::size_t end = next_slash == parent_path.npos ? parent_path.size() : next_slash;
        const auto component = parent_path.substr(start, end - start);
        void *next = nullptr;
        const status result = ops.open_directory_at(ops.context, parent, component.data(), component.size(), &next);
        if (result != status::ok || next == nullptr) {
            if (owns_parent)
                ops.close_handle(ops.context, parent);
            parent = nullptr;
            owns_parent = false;
            return result == status::ok ? status::io_error : result;
        }
        if (owns_parent)
            ops.close_handle(ops.context, parent);
        parent = next;
        owns_parent = true;
        if (next_slash == parent_path.npos)
            break;
        start = next_slash + 1;
    }
    return status::ok;
}

void close_parent(const filesystem_ops &ops, void *parent, bool owns_parent) {
    if (owns_parent)
        ops.close_handle(ops.context, parent);
}

template <typename Callback>
status with_parent(void *root, std::string_view path, const filesystem_ops &ops, Callback callback) {
    if (root == nullptr || !valid_path(path) || !directory_operations_valid(ops))
        return status::invalid_path;
    void *parent = root;
    bool owns_parent = false;
    std::size_t start = 1;
    while (start < path.size()) {
        const std::size_t slash = path.find('/', start);
        const bool final_component = slash == path.npos;
        const std::size_t end = final_component ? path.size() : slash;
        const std::string_view component = path.substr(start, end - start);
        if (final_component) {
            status result = callback(parent, component);
            if (owns_parent)
                ops.close_handle(ops.context, parent);
            return result;
        }
        void *next = nullptr;
        const status open_status =
            ops.open_directory_at(ops.context, parent, component.data(), component.size(), &next);
        if (open_status != status::ok || next == nullptr) {
            if (owns_parent)
                ops.close_handle(ops.context, parent);
            return open_status == status::ok ? status::io_error : open_status;
        }
        if (owns_parent)
            ops.close_handle(ops.context, parent);
        parent = next;
        owns_parent = true;
        start = slash + 1;
    }
    return callback(parent, {});
}

status open_directory(void *root, std::string_view path, const filesystem_ops &ops, void *&directory) {
    directory = nullptr;
    if (path == "/") {
        if (root == nullptr || ops.open_directory_at == nullptr)
            return status::invalid_path;
        const status open_status = ops.open_directory_at(ops.context, root, ".", 1, &directory);
        return open_status == status::ok && directory == nullptr ? status::io_error : open_status;
    }
    return with_parent(root, path, ops, [&](void *parent, std::string_view leaf) {
        const status open_status = ops.open_directory_at(ops.context, parent, leaf.data(), leaf.size(), &directory);
        return open_status == status::ok && directory == nullptr ? status::io_error : open_status;
    });
}

status open_file(void *root, std::string_view path, const filesystem_ops &ops, void *&file, file_info &info) {
    file = nullptr;
    return with_parent(root, path, ops, [&](void *parent, std::string_view leaf) {
        if (leaf.empty())
            return status::not_regular;
        const status open_status = ops.open_regular_at(ops.context, parent, leaf.data(), leaf.size(), &file);
        if (open_status != status::ok || file == nullptr)
            return open_status == status::ok ? status::io_error : open_status;
        if (!ops.stat_open_file(ops.context, file, &info)) {
            ops.close_handle(ops.context, file);
            file = nullptr;
            return status::io_error;
        }
        if (info.kind != entry_kind::regular) {
            ops.close_handle(ops.context, file);
            file = nullptr;
            return status::not_regular;
        }
        return status::ok;
    });
}

void insert_page_entry(std::vector<entry> &page, entry candidate, std::size_t capacity, bool &has_more) {
    const auto position =
        std::lower_bound(page.begin(), page.end(), candidate.name,
                         [](const entry &item, std::string_view name) { return byte_less(item.name, name); });
    if (position != page.end() && position->name == candidate.name)
        return;
    if (page.size() == capacity && position == page.end()) {
        has_more = true;
        return;
    }
    page.insert(position, std::move(candidate));
    if (page.size() > capacity) {
        page.pop_back();
        has_more = true;
    }
}

} // namespace

bool valid_path(std::string_view path) {
    if (path.empty() || path.front() != '/' || !valid_utf8(path))
        return false;
    if (path == "/")
        return true;
    std::size_t start = 1;
    while (start < path.size()) {
        const std::size_t slash = path.find('/', start);
        const std::size_t end = slash == path.npos ? path.size() : slash;
        const auto component = path.substr(start, end - start);
        if (component.empty() || component == "." || component == "..")
            return false;
        if (slash == path.npos)
            return true;
        start = slash + 1;
    }
    return false;
}

status list_page(void *root, std::string_view directory, std::string_view after_name, std::size_t page_capacity,
                 std::vector<entry> &out, bool &has_more, const filesystem_ops &ops) {
    out.clear();
    has_more = false;
    if (root == nullptr || !valid_path(directory) || page_capacity == 0 || !listing_operations_valid(ops) ||
        (!after_name.empty() && !valid_child_name(after_name)))
        return status::invalid_path;

    void *opened = nullptr;
    status result = open_directory(root, directory, ops, opened);
    if (result != status::ok)
        return result;

    /* Stage 1: enumerate and select the page (name + kind only). No file is
     * opened here, so candidates that never reach the page cost nothing. */
    while (true) {
        entry item{};
        const auto next = ops.read_directory(ops.context, opened, &item);
        if (next == read_directory_result::end)
            break;
        if (next == read_directory_result::error) {
            result = status::io_error;
            break;
        }
        if (!valid_child_name(item.name) || (item.kind != entry_kind::regular && item.kind != entry_kind::directory) ||
            (!after_name.empty() && !byte_less(after_name, item.name)))
            continue;
        insert_page_entry(out, std::move(item), page_capacity, has_more);
    }

    /* Stage 2: size only the emitted regular entries, one handle at a time. The
     * size comes from fstat of the opened handle (never a cached stat/mtime);
     * a changed type or object fails the page closed. */
    if (result == status::ok) {
        for (entry &item : out) {
            if (item.kind != entry_kind::regular)
                continue;
            void *file = nullptr;
            result = ops.open_regular_at(ops.context, opened, item.name.data(), item.name.size(), &file);
            if (result != status::ok)
                break;
            file_info info{};
            if (!ops.stat_open_file(ops.context, file, &info) || info.kind != entry_kind::regular) {
                result = status::io_error;
            } else if (item.identity_object != 0 && info.identity_object != 0 &&
                       info.identity_object != item.identity_object) {
                /* The name now resolves to a different object. */
                result = status::io_error;
            } else {
                item.size = info.size;
            }
            ops.close_handle(ops.context, file);
            if (result != status::ok)
                break;
        }
    }

    if (opened != root)
        ops.close_handle(ops.context, opened);
    if (result != status::ok) {
        out.clear();
        has_more = false;
    }
    return result;
}

status download(void *root, std::string_view path, std::uint8_t *buffer, std::size_t buffer_capacity,
                download_sink sink, void *sink_context, std::uint64_t &bytes_sent, const filesystem_ops &ops) {
    bytes_sent = 0;
    if (buffer == nullptr || buffer_capacity == 0 || sink == nullptr || !valid_path(path) || path == "/" ||
        root == nullptr || !download_operations_valid(ops))
        return status::invalid_path;
    void *file = nullptr;
    file_info info{};
    status result = open_file(root, path, ops, file, info);
    if (result != status::ok)
        return result;
    while (true) {
        const std::ptrdiff_t count = ops.read_file(ops.context, file, buffer, buffer_capacity);
        if (count < 0 || static_cast<std::size_t>(count) > buffer_capacity) {
            result = status::io_error;
            break;
        }
        if (count == 0) {
            if (bytes_sent != info.size)
                result = status::io_error;
            break;
        }
        const auto bytes = static_cast<std::size_t>(count);
        if (bytes_sent > std::numeric_limits<std::uint64_t>::max() - bytes) {
            result = status::io_error;
            break;
        }
        if (!sink(sink_context, buffer, bytes)) {
            result = status::sink_error;
            break;
        }
        bytes_sent += bytes;
    }
    ops.close_handle(ops.context, file);
    return result;
}

status create_directory(void *root, std::string_view path, const filesystem_ops &ops) {
    if (ops.create_directory_at == nullptr)
        return status::io_error;
    void *parent = nullptr;
    bool owns_parent = false;
    std::string_view leaf;
    const status parent_status = open_parent(root, path, ops, parent, owns_parent, leaf);
    if (parent_status != status::ok)
        return parent_status;
    const status result = ops.create_directory_at(ops.context, parent, leaf.data(), leaf.size());
    close_parent(ops, parent, owns_parent);
    return result;
}

status rename_no_replace(void *root, std::string_view source, std::string_view destination, const filesystem_ops &ops) {
    if (ops.rename_no_replace_at == nullptr || !valid_path(source) || !valid_path(destination) || source == destination)
        return status::invalid_path;
    void *source_parent = nullptr;
    void *destination_parent = nullptr;
    bool owns_source = false;
    bool owns_destination = false;
    std::string_view source_leaf;
    std::string_view destination_leaf;
    status result = open_parent(root, source, ops, source_parent, owns_source, source_leaf);
    if (result == status::ok)
        result = open_parent(root, destination, ops, destination_parent, owns_destination, destination_leaf);
    if (result == status::ok)
        result = ops.rename_no_replace_at(ops.context, source_parent, source_leaf.data(), source_leaf.size(),
                                          destination_parent, destination_leaf.data(), destination_leaf.size());
    close_parent(ops, destination_parent, owns_destination);
    close_parent(ops, source_parent, owns_source);
    return result;
}

namespace {
status remove_path(void *root, std::string_view path, const filesystem_ops &ops, bool directory) {
    if (ops.remove_at == nullptr)
        return status::io_error;
    void *parent = nullptr;
    bool owns_parent = false;
    std::string_view leaf;
    const status parent_status = open_parent(root, path, ops, parent, owns_parent, leaf);
    if (parent_status != status::ok)
        return parent_status;
    const status result = ops.remove_at(ops.context, parent, leaf.data(), leaf.size(), directory);
    close_parent(ops, parent, owns_parent);
    return result;
}
} // namespace

status remove_file(void *root, std::string_view path, const filesystem_ops &ops) {
    return remove_path(root, path, ops, false);
}

status remove_empty_directory(void *root, std::string_view path, const filesystem_ops &ops) {
    return remove_path(root, path, ops, true);
}

} // namespace cyberdeck_portal::fs
