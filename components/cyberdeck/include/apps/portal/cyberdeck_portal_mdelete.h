#pragma once

#include "apps/portal/cyberdeck_portal_fs.h"
#include "apps/portal/cyberdeck_portal_names.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>

namespace cyberdeck_portal::mdelete {

enum class status : std::uint8_t {
    ok,
    invalid_state,
    unauthenticated,
    not_confirmed,
    invalid_selection,
    invalid_name,
    resource_error,
    busy,
    stale,
    io_error,
    media_error,
};

enum class item_result : std::uint8_t { pending, deleted, failed, not_attempted, stale };

/* One file of the bound directory. `size` must come from the same listing
 * snapshot as `name` (the adapter's stat/fstat), never from a cached stat used
 * as identity later. */
struct page_entry {
    std::string_view name;
    fs::entry_kind kind = fs::entry_kind::regular;
    std::uint64_t size = 0;
};

/* Identity token captured by the selection: canonical CP437 name + directory
 * generation + type + size. It deliberately excludes inode/device/mtime, which
 * FatFs cannot provide reliably. Names use fixed buffers derived from the FatFs
 * LFN limit so admission never allocates. */
struct item {
    char oem_name[names::k_max_component_bytes] = {};
    char folded_name[names::k_max_folded_bytes] = {};
    fs::entry_kind kind = fs::entry_kind::regular;
    std::uint64_t size = 0;
    std::uint64_t generation = 0;
};

/* Caller-owned bounded storage: `slots` holds up to `capacity` items and
 * `order` the same number of sorted indexes. The manager never allocates in
 * admission or execution; the caller decides the bound (which is therefore not
 * an application quota hidden in this module). */
struct storage {
    item *slots = nullptr;
    std::size_t *order = nullptr;
    std::size_t capacity = 0;
};

/* The callbacks are injected: this layer never performs filesystem I/O itself.
 * `session_id`/`session_valid` are mandatory: a zero identity is never
 * authorized and a selection is bound to the session that opened it.
 * `revalidate` must prove the entry still is the selected object under the
 * current generation; `remove` removes exactly one regular file (never a
 * directory, never recursive). */
struct callbacks {
    void *context = nullptr;
    bool (*authenticated)(void *context) = nullptr;
    std::uint64_t (*session_id)(void *context) = nullptr;
    bool (*session_valid)(void *context, std::uint64_t session) = nullptr;
    std::uint64_t (*generation)(void *context) = nullptr;
    bool (*revalidate)(void *context, const item &target) = nullptr;
    status (*remove)(void *context, const item &target) = nullptr;
};

struct outcome {
    status final_status = status::invalid_state;
    std::size_t deleted = 0;
    std::size_t failed = 0;
    std::size_t stale = 0;
    std::size_t not_attempted = 0;
    std::size_t per_item_count = 0;
};

/* Bounded multi-delete selection for one directory. The caller supplies a
 * session identity on every call, so a foreign session cannot stage, confirm
 * or execute another session's selection. Exactly one confirmation authorizes
 * exactly one execution; `execute` revalidates every item before removing it
 * and stops at the first error so the remaining items stay `not_attempted`.
 * Any portal mutation (including a parent-directory rename) must be reported
 * through `notify_namespace_mutation()`; a generation change observed from the
 * callbacks invalidates the whole selection as well.
 *
 * Concurrency scope: the `busy` refusal below is an INSTANCE-level re-entrancy
 * guard only. NEG-FAT-16 (one global writer shared by every selection, session
 * and every other portal mutation) is NOT provided by this class and must be
 * enforced by the server-side lock at integration. */
class selection final {
  public:
    selection() = default;
    selection(const selection &) = delete;
    selection &operator=(const selection &) = delete;

    status begin(const callbacks &ops, storage slots, std::string_view directory);
    status add_page(std::uint64_t session, std::initializer_list<page_entry> page);
    status add_page(std::uint64_t session, const page_entry *page, std::size_t count);
    status confirm(std::uint64_t session);
    /* `results` is caller-owned and receives one entry per selected item; it
     * must hold at least `capacity()` elements or the call is refused. */
    outcome execute(std::uint64_t session, item_result *results, std::size_t results_capacity);
    void notify_namespace_mutation();

    std::string_view directory() const {
        return std::string_view(directory_);
    }
    std::size_t size() const {
        return count_;
    }
    std::size_t capacity() const {
        return capacity_;
    }
    bool confirmed() const {
        return confirmed_;
    }
    std::uint64_t session() const {
        return session_;
    }

  private:
    void reset();
    bool caller_is_bound(std::uint64_t caller);
    bool bound_session_alive();
    std::size_t find_folded(const char *folded) const;
    status validate_entry(const page_entry &entry, std::uint64_t generation, item &target, std::size_t &length,
                          std::size_t &folded_length) const;
    void insert_order(std::size_t slot);
    void finish(outcome &result, item_result *results, std::size_t from, item_result mark);

    callbacks ops_{};
    storage storage_{};
    char directory_[names::k_fat_path_limits.fat_filename_max + 1] = {};
    std::uint64_t generation_ = 0;
    std::uint64_t session_ = 0;
    std::size_t count_ = 0;
    std::size_t capacity_ = 0;
    bool bound_ = false;
    bool confirmed_ = false;
    bool invalidated_ = false;
    std::atomic_flag instance_busy_ = ATOMIC_FLAG_INIT;
};

} // namespace cyberdeck_portal::mdelete
