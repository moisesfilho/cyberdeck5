#include "apps/portal/cyberdeck_portal_mdelete.h"

#include <cstring>

namespace cyberdeck_portal::mdelete {
namespace {

using names::error;

bool valid_directory(std::string_view directory) {
    return fs::valid_path(directory) && (directory.empty() || directory.front() == '/');
}

bool same_name(const char *left, const char *right) {
    return std::strcmp(left, right) == 0;
}

} // namespace

status selection::begin(const callbacks &ops, storage slots, std::string_view directory) {
    reset();
    if (ops.authenticated == nullptr || ops.session_id == nullptr || ops.session_valid == nullptr ||
        ops.generation == nullptr || ops.revalidate == nullptr || ops.remove == nullptr)
        return status::invalid_state;
    if (slots.slots == nullptr || slots.order == nullptr || slots.capacity == 0)
        return status::invalid_state;
    if (!valid_directory(directory))
        return status::invalid_selection;
    if (!ops.authenticated(ops.context))
        return status::unauthenticated;
    const std::uint64_t session = ops.session_id(ops.context);
    /* A zero/opaque-less identity is never authorized. */
    if (session == 0 || !ops.session_valid(ops.context, session))
        return status::unauthenticated;
    if (directory.size() >= sizeof(directory_))
        return status::invalid_selection;

    ops_ = ops;
    storage_ = slots;
    capacity_ = slots.capacity;
    generation_ = ops_.generation(ops_.context);
    session_ = session;
    bound_ = true;
    std::memcpy(directory_, directory.data(), directory.size());
    directory_[directory.size()] = '\0';
    return status::ok;
}

status selection::add_page(std::uint64_t session, std::initializer_list<page_entry> page) {
    return add_page(session, page.begin(), page.size());
}

status selection::add_page(std::uint64_t session, const page_entry *page, std::size_t count) {
    if (!bound_)
        return status::invalid_state;
    if (invalidated_)
        return status::stale;
    if (!caller_is_bound(session))
        return invalidated_ ? status::stale : status::unauthenticated;
    if (confirmed_)
        return status::invalid_state;
    if (!ops_.authenticated(ops_.context))
        return status::unauthenticated;
    const std::uint64_t generation = ops_.generation(ops_.context);
    if (generation != generation_) {
        invalidated_ = true;
        return status::stale;
    }
    if (page == nullptr && count != 0)
        return status::invalid_selection;

    /* Validate and stage the whole page before committing anything. Names are
     * converted into a stack scratch item, duplicates are checked against the
     * sorted index (O(log n)) and against the tentative page entries, and the
     * caller-owned capacity is only consumed by accepted entries. An invalid
     * entry or a full selection therefore leaves the previous selection
     * untouched (NEG-MDEL-01). */
    item scratch;
    std::size_t staged = 0;
    for (std::size_t index = 0; index < count; ++index) {
        std::size_t oem_length = 0;
        std::size_t folded_length = 0;
        const status validated = validate_entry(page[index], generation, scratch, oem_length, folded_length);
        if (validated != status::ok)
            return validated;
        const std::size_t existing_index = find_folded(scratch.folded_name);
        if (existing_index != capacity_) {
            const item &existing = storage_.slots[existing_index];
            if (existing.kind != scratch.kind || existing.size != scratch.size)
                return status::invalid_selection;
            continue;
        }
        bool duplicate = false;
        for (std::size_t tentative = 0; tentative < staged; ++tentative) {
            const item &candidate = storage_.slots[count_ + tentative];
            if (!same_name(candidate.folded_name, scratch.folded_name))
                continue;
            if (candidate.kind != scratch.kind || candidate.size != scratch.size)
                return status::invalid_selection;
            duplicate = true;
            break;
        }
        if (duplicate)
            continue;
        if (count_ + staged >= capacity_)
            return status::resource_error;
        storage_.slots[count_ + staged] = scratch;
        ++staged;
    }
    /* Insert into the already-sorted prefix *before* advancing count_, so the
     * binary search and the shift only touch committed indexes. */
    for (std::size_t offset = 0; offset < staged; ++offset) {
        insert_order(count_);
        ++count_;
    }
    return status::ok;
}

status selection::confirm(std::uint64_t session) {
    if (!bound_)
        return status::invalid_state;
    if (invalidated_)
        return status::stale;
    if (!caller_is_bound(session))
        return invalidated_ ? status::stale : status::unauthenticated;
    if (confirmed_)
        return status::invalid_state;
    if (count_ == 0)
        return status::invalid_selection;
    if (!ops_.authenticated(ops_.context))
        return status::unauthenticated;
    if (ops_.generation(ops_.context) != generation_) {
        invalidated_ = true;
        return status::stale;
    }
    confirmed_ = true;
    return status::ok;
}

outcome selection::execute(std::uint64_t session, item_result *results, std::size_t results_capacity) {
    outcome result;
    if (!bound_) {
        result.final_status = status::invalid_state;
        return result;
    }
    if (invalidated_) {
        result.final_status = status::stale;
        if (results != nullptr && results_capacity >= count_) {
            result.per_item_count = count_;
            /* Write every slot: the caller buffer may hold stale values. */
            for (std::size_t index = 0; index < count_; ++index)
                results[index] = item_result::not_attempted;
            result.not_attempted = count_;
        }
        reset();
        return result;
    }
    if (!caller_is_bound(session)) {
        if (invalidated_) {
            result.final_status = status::stale;
            if (results != nullptr && results_capacity >= count_) {
                result.per_item_count = count_;
                for (std::size_t index = 0; index < count_; ++index)
                    results[index] = item_result::not_attempted;
                result.not_attempted = count_;
            }
            reset();
            return result;
        }
        /* A foreign session never touches the selection, its confirmation or
         * the filesystem (NEG-SESSION-01). */
        result.final_status = status::unauthenticated;
        return result;
    }
    if (results == nullptr || results_capacity < count_) {
        result.final_status = status::invalid_state;
        return result;
    }
    /* Instance-level re-entrancy guard only. NEG-FAT-16 (one global writer for
     * every selection, session and portal mutation) is the server-side lock and
     * is NOT implemented by this class. */
    if (instance_busy_.test_and_set()) {
        result.final_status = status::busy;
        return result;
    }
    struct busy_guard {
        std::atomic_flag &flag;
        ~busy_guard() {
            flag.clear();
        }
    } guard{instance_busy_};
    (void)guard;

    if (!confirmed_) {
        result.final_status = status::not_confirmed;
        return result;
    }
    /* One confirmation authorizes exactly one execution. */
    confirmed_ = false;
    result.per_item_count = count_;
    for (std::size_t index = 0; index < count_; ++index)
        results[index] = item_result::pending;

    if (!ops_.authenticated(ops_.context)) {
        finish(result, results, 0, item_result::not_attempted);
        result.final_status = status::unauthenticated;
        reset();
        return result;
    }
    for (std::size_t index = 0; index < count_; ++index) {
        /* A revoked/rotated session must stop the batch between items. */
        if (!ops_.session_valid(ops_.context, session_)) {
            invalidated_ = true;
            finish(result, results, index, item_result::not_attempted);
            result.final_status = status::stale;
            reset();
            return result;
        }
        if (ops_.generation(ops_.context) != generation_) {
            /* Any mutation through the portal invalidates the whole selection. */
            finish(result, results, index, item_result::not_attempted);
            result.final_status = status::stale;
            reset();
            return result;
        }
        if (!ops_.revalidate(ops_.context, storage_.slots[index])) {
            /* The selected object was replaced or moved: never delete the
             * homonym and stop before touching anything else. */
            results[index] = item_result::stale;
            ++result.stale;
            finish(result, results, index + 1, item_result::not_attempted);
            result.final_status = status::stale;
            reset();
            return result;
        }
        /* Recheck immediately before the destructive call as well. */
        if (!ops_.session_valid(ops_.context, session_)) {
            invalidated_ = true;
            finish(result, results, index, item_result::not_attempted);
            result.final_status = status::stale;
            reset();
            return result;
        }
        const status removed = ops_.remove(ops_.context, storage_.slots[index]);
        if (removed != status::ok) {
            results[index] = item_result::failed;
            ++result.failed;
            finish(result, results, index + 1, item_result::not_attempted);
            result.final_status = removed;
            reset();
            return result;
        }
        results[index] = item_result::deleted;
        ++result.deleted;
    }
    result.final_status = status::ok;
    reset();
    return result;
}

void selection::notify_namespace_mutation() {
    if (bound_) {
        invalidated_ = true;
        confirmed_ = false;
    }
}

status selection::validate_entry(const page_entry &entry, std::uint64_t generation, item &target, std::size_t &length,
                                 std::size_t &folded_length) const {
    if (entry.kind != fs::entry_kind::regular)
        return status::invalid_selection;
    if (names::component_to_cp437(entry.name, target.oem_name, sizeof(target.oem_name), length) != error::none)
        return status::invalid_name;
    if (names::fold_component(target.oem_name, target.folded_name, sizeof(target.folded_name), folded_length) !=
        error::none)
        return status::invalid_name;
    target.kind = entry.kind;
    target.size = entry.size;
    target.generation = generation;
    return status::ok;
}

std::size_t selection::find_folded(const char *folded) const {
    std::size_t low = 0;
    std::size_t high = count_;
    while (low < high) {
        const std::size_t middle = low + (high - low) / 2;
        if (std::strcmp(storage_.slots[storage_.order[middle]].folded_name, folded) < 0)
            low = middle + 1;
        else
            high = middle;
    }
    if (low < count_ && std::strcmp(storage_.slots[storage_.order[low]].folded_name, folded) == 0)
        return storage_.order[low];
    return capacity_;
}

void selection::insert_order(std::size_t slot) {
    std::size_t low = 0;
    std::size_t high = count_;
    while (low < high) {
        const std::size_t middle = low + (high - low) / 2;
        if (std::strcmp(storage_.slots[storage_.order[middle]].folded_name, storage_.slots[slot].folded_name) < 0)
            low = middle + 1;
        else
            high = middle;
    }
    for (std::size_t index = count_; index > low; --index)
        storage_.order[index] = storage_.order[index - 1];
    storage_.order[low] = slot;
}

void selection::reset() {
    ops_ = callbacks{};
    storage_ = storage{};
    directory_[0] = '\0';
    generation_ = 0;
    session_ = 0;
    count_ = 0;
    capacity_ = 0;
    bound_ = false;
    confirmed_ = false;
    invalidated_ = false;
}

bool selection::caller_is_bound(std::uint64_t caller) {
    if (!bound_ || caller != session_)
        return false;
    return bound_session_alive();
}

bool selection::bound_session_alive() {
    if (ops_.session_valid(ops_.context, session_))
        return true;
    /* Rotation/revocation/expiry invalidates the whole selection. */
    invalidated_ = true;
    confirmed_ = false;
    return false;
}

void selection::finish(outcome &result, item_result *results, std::size_t from, item_result mark) {
    for (std::size_t index = from; index < result.per_item_count; ++index) {
        if (results[index] != item_result::pending)
            continue;
        results[index] = mark;
        ++result.not_attempted;
    }
}

} // namespace cyberdeck_portal::mdelete
