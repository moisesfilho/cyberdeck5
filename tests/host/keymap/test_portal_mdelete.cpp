#include "apps/portal/cyberdeck_portal_mdelete.h"

#include "apps/portal/cyberdeck_portal_names.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using cyberdeck_portal::fs::entry_kind;
using cyberdeck_portal::mdelete::callbacks;
using cyberdeck_portal::mdelete::item;
using cyberdeck_portal::mdelete::item_result;
using cyberdeck_portal::mdelete::outcome;
using cyberdeck_portal::mdelete::page_entry;
using cyberdeck_portal::mdelete::selection;
using cyberdeck_portal::mdelete::status;
using cyberdeck_portal::mdelete::storage;

/* A selection holds caller-owned storage pointers plus per-instance state
 * (`directory_`, `instance_busy_`, bound session); copying or moving it would
 * duplicate or transfer ownership of the caller buffers. */
static_assert(!std::is_copy_constructible_v<selection>);
static_assert(!std::is_copy_assignable_v<selection>);
static_assert(!std::is_move_constructible_v<selection>);
static_assert(std::is_move_constructible_v<outcome>);

int failures = 0;
#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

struct object {
    std::string oem_name;
    entry_kind kind = entry_kind::regular;
    std::uint64_t size = 0;
    bool alive = true;
};

struct fake_backend {
    bool authenticated = true;
    std::uint64_t generation = 1;
    std::uint64_t session = 1;
    bool session_live = true;
    std::map<std::string, object> by_folded;
    std::vector<std::string> removed;
    std::string fail_folded;
    status fail_status = status::io_error;
    std::size_t revalidate_calls = 0;
    std::mutex mutex;
    std::condition_variable cv;
    bool revoke_after_first_remove = false;
    bool revoke_after_first_revalidate = false;
    bool revoked_once = false;
    bool block_remove = false;
    bool remove_entered = false;
    bool release_remove = false;

    static fake_backend *self(void *context) {
        return static_cast<fake_backend *>(context);
    }

    void add_utf8(std::string_view utf8_name, entry_kind kind, std::uint64_t size) {
        std::string oem;
        std::string folded;
        if (cyberdeck_portal::names::component_to_cp437(utf8_name, oem) != cyberdeck_portal::names::error::none)
            std::abort();
        if (cyberdeck_portal::names::fold_component(oem, folded) != cyberdeck_portal::names::error::none)
            std::abort();
        by_folded[folded] = object{std::move(oem), kind, size, true};
    }

    static bool authenticate(void *context) {
        auto *backend = self(context);
        std::lock_guard<std::mutex> lock(backend->mutex);
        return backend->authenticated;
    }

    static std::uint64_t session_identity(void *context) {
        auto *backend = self(context);
        std::lock_guard<std::mutex> lock(backend->mutex);
        return backend->session;
    }

    static bool session_alive(void *context, std::uint64_t session) {
        auto *backend = self(context);
        std::lock_guard<std::mutex> lock(backend->mutex);
        return backend->session_live && backend->session == session;
    }

    static std::uint64_t current_generation(void *context) {
        auto *backend = self(context);
        std::lock_guard<std::mutex> lock(backend->mutex);
        return backend->generation;
    }

    static bool revalidate(void *context, const item &target) {
        auto *backend = self(context);
        std::lock_guard<std::mutex> lock(backend->mutex);
        ++backend->revalidate_calls;
        const bool alive = backend->session_live;
        const auto found = backend->by_folded.find(target.folded_name);
        const bool still_selected = found != backend->by_folded.end() && found->second.alive &&
                                    found->second.kind == target.kind && found->second.size == target.size &&
                                    target.generation == backend->generation;
        /* Simulate a revocation between revalidation and the destructive call. */
        if (backend->revoke_after_first_revalidate && !backend->revoked_once) {
            backend->revoked_once = true;
            backend->session_live = false;
        }
        return alive && still_selected;
    }

    static status remove_one(void *context, const item &target) {
        auto *backend = self(context);
        {
            std::unique_lock<std::mutex> lock(backend->mutex);
            if (backend->block_remove) {
                backend->remove_entered = true;
                backend->cv.notify_all();
                backend->cv.wait_for(lock, 5s, [backend] { return backend->release_remove; });
            }
            backend->removed.push_back(target.oem_name);
            if (target.folded_name == backend->fail_folded)
                return backend->fail_status;
            const auto found = backend->by_folded.find(target.folded_name);
            if (found != backend->by_folded.end())
                found->second.alive = false;
            if (backend->revoke_after_first_remove)
                backend->session_live = false;
        }
        return status::ok;
    }

    callbacks ops() {
        callbacks value{};
        value.context = this;
        value.authenticated = authenticate;
        value.session_id = session_identity;
        value.session_valid = session_alive;
        value.generation = current_generation;
        value.revalidate = revalidate;
        value.remove = remove_one;
        return value;
    }
};

/* Caller-owned bounded storage: the test injects the capacity it wants. */
struct fixture {
    std::vector<item> slots;
    std::vector<std::size_t> order;
    std::vector<item_result> results;
    explicit fixture(std::size_t capacity) : slots(capacity), order(capacity), results(capacity) {}
    storage store() {
        return storage{slots.data(), order.data(), slots.size()};
    }
    item_result *result_data() {
        return results.data();
    }
    std::size_t result_capacity() const {
        return results.size();
    }
};

page_entry regular(std::string_view name, std::uint64_t size) {
    return page_entry{name, entry_kind::regular, size};
}

void test_cross_page_selection_dedupes_case_and_cp437() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    backend.add_utf8("b.bin", entry_kind::regular, 7);
    backend.add_utf8("caf\xc3\xa9.txt", entry_kind::regular, 9);
    fixture store(8);

    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5), regular("b.bin", 7)}) == status::ok);
    /* Overlapping page: same objects by casefold are folded, not duplicated. */
    CHECK(session.add_page(backend.session, {regular("A.TXT", 5), regular("caf\xc3\xa9.txt", 9)}) == status::ok);
    CHECK(session.size() == 3);
    CHECK(session.confirm(backend.session) == status::ok);

    const outcome result = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(result.final_status == status::ok);
    CHECK(result.deleted == 3);
    CHECK(result.failed == 0);
    CHECK(result.not_attempted == 0);
    CHECK(backend.removed.size() == 3);
    CHECK(backend.removed[0] == "a.txt");
    CHECK(backend.removed[2] == "caf\x82.txt");
}

void test_invalid_pages_are_rejected_atomically() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    fixture store(4);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {page_entry{"dir", entry_kind::directory, 0}}) ==
          status::invalid_selection);
    CHECK(session.size() == 0);
    CHECK(session.add_page(backend.session, {regular("", 1)}) == status::invalid_name);
    CHECK(session.add_page(backend.session, {regular("..", 1)}) == status::invalid_name);
    /* Not representable in CP437: refused before any filesystem action. */
    CHECK(session.add_page(backend.session, {regular("bad\xf0\x9f\x8c\x8d.txt", 1)}) == status::invalid_name);
    CHECK(session.size() == 0);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5), regular("A.TXT", 6)}) == status::invalid_selection);
    CHECK(session.size() == 0);
}

void test_authentication_and_single_confirmation() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    fixture store(4);
    selection session;

    /* A zero session identity is never authorized. */
    backend.session = 0;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::unauthenticated);
    backend.session = 1;

    backend.authenticated = false;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::unauthenticated);
    backend.authenticated = true;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.confirm(backend.session) == status::invalid_selection);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5)}) == status::ok);
    backend.authenticated = false;
    CHECK(session.confirm(backend.session) == status::unauthenticated);
    backend.authenticated = true;
    CHECK(session.confirm(backend.session) == status::ok);
    CHECK(session.confirmed());
    CHECK(session.confirm(backend.session) == status::invalid_state);
    CHECK(session.add_page(backend.session, {regular("b.txt", 1)}) == status::invalid_state);

    const outcome first = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(first.final_status == status::ok);
    CHECK(first.deleted == 1);
    /* The confirmation was consumed: a second execution is refused with no I/O. */
    const outcome second = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(second.final_status == status::invalid_state);
    CHECK(backend.removed.size() == 1);
}

void test_any_portal_mutation_invalidates_the_selection() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    backend.add_utf8("b.txt", entry_kind::regular, 6);
    fixture store(4);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5), regular("b.txt", 6)}) == status::ok);
    CHECK(session.confirm(backend.session) == status::ok);

    /* A parent-directory rename or any other portal mutation must be reported. */
    session.notify_namespace_mutation();
    CHECK(session.confirm(backend.session) == status::stale);
    const outcome result = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(result.final_status == status::stale);
    CHECK(result.deleted == 0);
    CHECK(result.not_attempted == 2);
    CHECK(result.per_item_count == 2 && store.results[0] == item_result::not_attempted &&
          store.results[1] == item_result::not_attempted);
    CHECK(backend.removed.empty());
}

void test_generation_change_without_notification_is_still_stale() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    fixture store(4);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5)}) == status::ok);
    CHECK(session.confirm(backend.session) == status::ok);
    {
        std::lock_guard<std::mutex> lock(backend.mutex);
        ++backend.generation;
    }
    const outcome result = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(result.final_status == status::stale);
    CHECK(result.deleted == 0);
    CHECK(result.not_attempted == 1);
    CHECK(backend.removed.empty());
}

void test_replaced_item_is_stale_and_never_deleted() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    backend.add_utf8("b.txt", entry_kind::regular, 6);
    backend.add_utf8("c.txt", entry_kind::regular, 7);
    fixture store(4);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5), regular("b.txt", 6), regular("c.txt", 7)}) ==
          status::ok);
    CHECK(session.confirm(backend.session) == status::ok);
    {
        std::lock_guard<std::mutex> lock(backend.mutex);
        std::string folded;
        (void)cyberdeck_portal::names::fold_component("b.txt", folded);
        backend.by_folded[folded] = object{"b.txt", entry_kind::regular, 99, true};
        ++backend.generation;
    }
    /* A generation change alone already invalidates the whole batch. */
    const outcome result = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(result.final_status == status::stale);
    CHECK(result.deleted == 0);
    CHECK(result.not_attempted == 3);
    CHECK(backend.removed.empty());
}

void test_replaced_item_detected_by_revalidation_only() {
    /* Same generation, but the selected name now resolves to another object:
     * the per-item revalidation (not the generation) must stop the batch. */
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    backend.add_utf8("b.txt", entry_kind::regular, 6);
    backend.add_utf8("c.txt", entry_kind::regular, 7);
    fixture store(4);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5), regular("b.txt", 6), regular("c.txt", 7)}) ==
          status::ok);
    CHECK(session.confirm(backend.session) == status::ok);
    {
        std::lock_guard<std::mutex> lock(backend.mutex);
        std::string folded;
        (void)cyberdeck_portal::names::fold_component("b.txt", folded);
        backend.by_folded[folded] = object{"b.txt", entry_kind::regular, 99, true};
    }
    const outcome result = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(result.final_status == status::stale);
    CHECK(result.deleted == 1);
    CHECK(result.stale == 1);
    CHECK(result.not_attempted == 1);
    CHECK(backend.removed.size() == 1 && backend.removed[0] == "a.txt");
    CHECK(store.results[0] == item_result::deleted);
    CHECK(store.results[1] == item_result::stale);
    CHECK(store.results[2] == item_result::not_attempted);
}

void test_stops_at_first_failure() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    backend.add_utf8("b.txt", entry_kind::regular, 6);
    backend.add_utf8("c.txt", entry_kind::regular, 7);
    backend.add_utf8("d.txt", entry_kind::regular, 8);
    backend.fail_folded = "B.TXT";
    backend.fail_status = status::io_error;
    fixture store(4);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5), regular("b.txt", 6), regular("c.txt", 7),
                                             regular("d.txt", 8)}) == status::ok);
    CHECK(session.confirm(backend.session) == status::ok);
    const outcome result = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(result.final_status == status::io_error);
    CHECK(result.deleted == 1);
    CHECK(result.failed == 1);
    CHECK(result.not_attempted == 2);
    CHECK(store.results[0] == item_result::deleted);
    CHECK(store.results[1] == item_result::failed);
    CHECK(store.results[2] == item_result::not_attempted);
    CHECK(store.results[3] == item_result::not_attempted);
    CHECK(backend.removed.size() == 2);
    {
        std::lock_guard<std::mutex> lock(backend.mutex);
        CHECK(backend.by_folded.size() == 4);
    }
}

void test_media_error_aborts_without_retry() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    backend.add_utf8("b.txt", entry_kind::regular, 6);
    backend.add_utf8("c.txt", entry_kind::regular, 7);
    backend.fail_folded = "B.TXT";
    backend.fail_status = status::media_error;
    fixture store(4);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5), regular("b.txt", 6), regular("c.txt", 7)}) ==
          status::ok);
    CHECK(session.confirm(backend.session) == status::ok);
    const outcome result = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(result.final_status == status::media_error);
    CHECK(result.deleted == 1);
    CHECK(result.failed == 1);
    CHECK(result.not_attempted == 1);
    CHECK(backend.removed.size() == 2);
    {
        std::lock_guard<std::mutex> lock(backend.mutex);
        CHECK(backend.by_folded.size() == 3);
    }
}

/* Instance-level re-entrancy only: two *selection objects* are serialized by
 * the server-side writer at integration (NEG-FAT-16), not by this class. */
void test_execute_is_instance_reentrant_guarded() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    backend.add_utf8("b.txt", entry_kind::regular, 6);
    backend.block_remove = true;
    fixture store(4);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5), regular("b.txt", 6)}) == status::ok);
    CHECK(session.confirm(backend.session) == status::ok);

    outcome first;
    std::thread runner([&] { first = session.execute(backend.session, store.result_data(), store.result_capacity()); });
    {
        std::unique_lock<std::mutex> lock(backend.mutex);
        CHECK(backend.cv.wait_for(lock, 5s, [&] { return backend.remove_entered; }));
    }
    fixture second_store(4);
    const outcome second = session.execute(backend.session, second_store.result_data(), second_store.result_capacity());
    CHECK(second.final_status == status::busy);
    CHECK(second.deleted == 0);
    {
        std::lock_guard<std::mutex> lock(backend.mutex);
        backend.release_remove = true;
        backend.block_remove = false;
    }
    backend.cv.notify_all();
    runner.join();
    CHECK(first.final_status == status::ok);
    CHECK(first.deleted == 2);
    CHECK(backend.removed.size() == 2);
}

void test_input_boundaries_reject_invalid_paths_and_names() {
    fake_backend backend;
    fixture store(4);
    selection session;

    const callbacks missing{};
    CHECK(session.begin(missing, store.store(), "/docs") == status::invalid_state);

    callbacks incomplete = backend.ops();
    incomplete.remove = nullptr;
    CHECK(session.begin(incomplete, store.store(), "/docs") == status::invalid_state);
    /* Session identity and liveness are mandatory (no opt-out). */
    callbacks no_session = backend.ops();
    no_session.session_id = nullptr;
    CHECK(session.begin(no_session, store.store(), "/docs") == status::invalid_state);
    callbacks no_liveness = backend.ops();
    no_liveness.session_valid = nullptr;
    CHECK(session.begin(no_liveness, store.store(), "/docs") == status::invalid_state);
    /* Caller must provide bounded storage. */
    CHECK(session.begin(backend.ops(), storage{}, "/docs") == status::invalid_state);
    CHECK(session.begin(backend.ops(), storage{store.slots.data(), nullptr, 4}, "/docs") == status::invalid_state);
    CHECK(session.begin(backend.ops(), storage{nullptr, store.order.data(), 4}, "/docs") == status::invalid_state);
    CHECK(session.size() == 0);

    /* Selection is confined to one absolute directory; traversal, relative and
     * empty roots are refused before anything is staged. */
    CHECK(session.begin(backend.ops(), store.store(), "docs") == status::invalid_selection);
    CHECK(session.begin(backend.ops(), store.store(), "/docs/../etc") == status::invalid_selection);
    CHECK(session.begin(backend.ops(), store.store(), "") == status::invalid_selection);
    CHECK(session.begin(backend.ops(), store.store(), "/") == status::ok);
    CHECK(session.directory() == "/");

    /* A page entry is a single component: separators, control bytes, trailing
     * dot/space and over-long LFN names must never become a path fragment. */
    CHECK(session.add_page(backend.session, {regular("a/b.txt", 1)}) == status::invalid_name);
    CHECK(session.add_page(backend.session, {regular("a\\b.txt", 1)}) == status::invalid_name);
    CHECK(session.add_page(backend.session, {regular(std::string_view("a\0b.txt", 7), 1)}) == status::invalid_name);
    CHECK(session.add_page(backend.session, {regular("a\x01.txt", 1)}) == status::invalid_name);
    CHECK(session.add_page(backend.session, {regular("a.txt.", 1)}) == status::invalid_name);
    const std::string too_long(256, 'a');
    CHECK(session.add_page(backend.session, {regular(too_long, 1)}) == status::invalid_name);
    CHECK(session.size() == 0);
}

void test_uint64_size_is_compared_without_truncation() {
    fake_backend backend;
    const std::uint64_t huge = std::numeric_limits<std::uint64_t>::max();
    backend.add_utf8("huge.bin", entry_kind::regular, huge);
    backend.add_utf8("zero.bin", entry_kind::regular, 0);
    fixture store(4);

    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {regular("huge.bin", huge)}) == status::ok);
    /* Same folded name and the same full 64-bit size dedupes. */
    CHECK(session.add_page(backend.session, {regular("HUGE.BIN", huge)}) == status::ok);
    CHECK(session.size() == 1);
    /* A difference of one byte in the 64-bit value is a different object. */
    CHECK(session.add_page(backend.session, {regular("huge.bin", huge - 1)}) == status::invalid_selection);
    CHECK(session.size() == 1);
    CHECK(session.add_page(backend.session, {regular("zero.bin", 0)}) == status::ok);
    CHECK(session.size() == 2);
    CHECK(session.confirm(backend.session) == status::ok);

    /* If the item truncated size, revalidate would compare against the wrong
     * object and the outcome would be stale instead of deleted. */
    const outcome result = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(result.final_status == status::ok);
    CHECK(result.deleted == 2);
    CHECK(result.stale == 0);
    CHECK(backend.removed.size() == 2);
}

void test_begin_reset_and_refused_execute_keep_state() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    fixture store(4);
    selection session;
    /* A mutation notification before the selection exists must not poison the
     * next begin(). */
    session.notify_namespace_mutation();
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5)}) == status::ok);
    CHECK(session.size() == 1);

    /* A new begin() starts a fresh, empty selection in the new directory: the
     * previous page is never carried into another directory. */
    CHECK(session.begin(backend.ops(), store.store(), "/other") == status::ok);
    CHECK(session.directory() == "/other");
    CHECK(session.size() == 0);
    CHECK(session.confirm(backend.session) == status::invalid_selection);

    CHECK(session.add_page(backend.session, {regular("a.txt", 5)}) == status::ok);
    const outcome refused = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(refused.final_status == status::not_confirmed);
    CHECK(refused.deleted == 0 && refused.not_attempted == 0);
    CHECK(refused.per_item_count == 0);
    CHECK(backend.removed.empty());
    CHECK(session.confirmed() == false);
    /* The refused execute must not consume the staged selection. */
    CHECK(session.size() == 1);
    CHECK(session.confirm(backend.session) == status::ok);
    const outcome done = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(done.final_status == status::ok);
    CHECK(done.deleted == 1);
    CHECK(backend.removed.size() == 1 && backend.removed[0] == "a.txt");
}

/* MDEL-09: the capacity is the caller's, and page admission is atomic. */
void test_capacity_is_caller_owned_and_pages_are_admitted_atomically() {
    fake_backend backend;
    std::vector<std::string> names;
    for (std::size_t index = 0; index < 6; ++index) {
        std::string name = "f" + std::to_string(index) + ".bin";
        backend.add_utf8(name, entry_kind::regular, index + 1);
        names.push_back(std::move(name));
    }
    const std::size_t capacity = 3;
    fixture store(capacity);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.capacity() == capacity);

    CHECK(session.add_page(backend.session, {regular(names[0], 1), regular(names[1], 2)}) == status::ok);
    CHECK(session.size() == 2);
    /* Exactly one slot is left: accepting this page would exceed the caller's
     * capacity, so nothing from it is admitted and nothing is executed. */
    const std::size_t revalidated_before = backend.revalidate_calls;
    CHECK(session.add_page(backend.session, {regular(names[2], 3), regular(names[3], 4)}) == status::resource_error);
    CHECK(session.size() == 2);
    CHECK(backend.revalidate_calls == revalidated_before);
    CHECK(backend.removed.empty());
    CHECK(session.add_page(backend.session, {regular(names[2], 3)}) == status::ok);
    CHECK(session.size() == capacity);
    /* Full: any further entry is refused without touching the selection. */
    CHECK(session.add_page(backend.session, {regular(names[4], 5)}) == status::resource_error);
    CHECK(session.size() == capacity);

    CHECK(session.confirm(backend.session) == status::ok);
    const outcome result = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(result.final_status == status::ok);
    CHECK(result.deleted == capacity);
    CHECK(backend.removed.size() == capacity);
    CHECK(backend.removed[0] == names[0] && backend.removed[2] == names[2]);

    /* An undersized results buffer is refused before anything is removed. */
    fake_backend second;
    second.add_utf8("x.txt", entry_kind::regular, 1);
    second.add_utf8("y.txt", entry_kind::regular, 2);
    fixture small(2);
    selection results_guard;
    CHECK(results_guard.begin(second.ops(), small.store(), "/docs") == status::ok);
    CHECK(results_guard.add_page(second.session, {regular("x.txt", 1), regular("y.txt", 2)}) == status::ok);
    CHECK(results_guard.confirm(second.session) == status::ok);
    std::vector<item_result> one(1);
    const outcome refused = results_guard.execute(second.session, one.data(), one.size());
    CHECK(refused.final_status == status::invalid_state);
    CHECK(second.removed.empty());
    /* The selection stays staged and can execute with an adequate buffer. */
    const outcome done = results_guard.execute(second.session, small.result_data(), small.result_capacity());
    CHECK(done.final_status == status::ok);
    CHECK(done.deleted == 2);
}

/* MDEL-10: session identity is mandatory and bound to begin/confirm/execute. */
void test_selection_is_bound_to_the_starting_session() {
    fake_backend backend;
    backend.session = 1;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    backend.add_utf8("b.txt", entry_kind::regular, 6);
    fixture store(4);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.session() == 1);

    /* S2 cannot stage items, confirm or execute the selection opened by S1. */
    CHECK(session.add_page(2, {regular("a.txt", 5)}) == status::unauthenticated);
    CHECK(session.size() == 0);
    CHECK(session.add_page(1, {regular("a.txt", 5), regular("b.txt", 6)}) == status::ok);
    CHECK(session.confirm(2) == status::unauthenticated);
    CHECK(!session.confirmed());
    CHECK(session.confirm(1) == status::ok);
    fixture foreign_store(4);
    const outcome foreign = session.execute(2, foreign_store.result_data(), foreign_store.result_capacity());
    CHECK(foreign.final_status == status::unauthenticated);
    CHECK(foreign.deleted == 0);
    CHECK(backend.removed.empty());
    /* S2 did not consume S1's confirmation. */
    CHECK(session.confirmed());
    const outcome owned = session.execute(1, store.result_data(), store.result_capacity());
    CHECK(owned.final_status == status::ok);
    CHECK(owned.deleted == 2);
    CHECK(backend.removed.size() == 2);
}

void test_session_revocation_and_rotation_invalidate_the_selection() {
    fake_backend backend;
    backend.session = 7;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    backend.add_utf8("b.txt", entry_kind::regular, 6);
    fixture store(4);
    selection revoked;
    CHECK(revoked.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(revoked.add_page(revoked.session(), {regular("a.txt", 5), regular("b.txt", 6)}) == status::ok);
    backend.session_live = false;
    /* Revocation is observed as a dead bound session: stale, zero removals. */
    CHECK(revoked.confirm(revoked.session()) == status::stale);
    CHECK(revoked.add_page(revoked.session(), {regular("a.txt", 5)}) == status::stale);
    const outcome after_revocation = revoked.execute(revoked.session(), store.result_data(), store.result_capacity());
    CHECK(after_revocation.final_status == status::stale);
    CHECK(after_revocation.deleted == 0);
    CHECK(backend.removed.empty());

    /* Rotation (S1 -> S2) kills the previous selection the same way. */
    backend.session = 8;
    backend.session_live = true;
    fixture rotation_store(4);
    selection rotated;
    CHECK(rotated.begin(backend.ops(), rotation_store.store(), "/docs") == status::ok);
    CHECK(rotated.add_page(rotated.session(), {regular("a.txt", 5)}) == status::ok);
    CHECK(rotated.confirm(rotated.session()) == status::ok);
    {
        std::lock_guard<std::mutex> lock(backend.mutex);
        backend.session = 9;
    }
    const outcome after_rotation =
        rotated.execute(rotated.session(), rotation_store.result_data(), rotation_store.result_capacity());
    CHECK(after_rotation.final_status == status::stale);
    CHECK(after_rotation.deleted == 0);
    CHECK(backend.removed.empty());
    /* The executed selection is gone, so a later add has no bound selection. */
    CHECK(rotated.add_page(rotated.session(), {regular("a.txt", 5)}) == status::invalid_state);
}

/* Without a live session identity nothing may be staged: a selection can never
 * be opened anonymously (no opt-out). */
void test_session_identity_cannot_be_absent() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    fixture store(4);
    selection session;
    backend.session_live = false;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::unauthenticated);
    backend.session_live = true;
    backend.session = 0;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::unauthenticated);
    CHECK(session.add_page(0, {regular("a.txt", 5)}) == status::invalid_state);
}

/* Regression A: the sorted-index insertion must only touch committed slots.
 * Fill the caller's capacity in reverse name order, then dedupe/extend at the
 * boundary; an off-by-one in insert_order corrupts the index/OOBs under ASan. */
void test_full_capacity_index_insertion_stays_in_bounds() {
    fake_backend backend;
    std::vector<std::string> names;
    for (std::size_t index = 0; index < 4; ++index) {
        std::string name = "n" + std::to_string(index) + ".bin";
        backend.add_utf8(name, entry_kind::regular, index + 1);
        names.push_back(std::move(name));
    }
    fixture store(4);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    /* Descending insertion forces a front insert on every entry. */
    CHECK(session.add_page(backend.session, {regular(names[3], 4)}) == status::ok);
    CHECK(session.add_page(backend.session, {regular(names[2], 3)}) == status::ok);
    CHECK(session.add_page(backend.session, {regular(names[1], 2)}) == status::ok);
    CHECK(session.add_page(backend.session, {regular(names[0], 1)}) == status::ok);
    CHECK(session.size() == 4);
    /* Dedupe against the full index still works and does not consume capacity. */
    CHECK(session.add_page(backend.session, {regular(names[0], 1)}) == status::ok);
    CHECK(session.size() == 4);
    /* A different size for an existing name is still an invalid selection. */
    CHECK(session.add_page(backend.session, {regular(names[3], 5)}) == status::invalid_selection);
    CHECK(session.size() == 4);
    /* New entry at full capacity is refused without touching the selection. */
    CHECK(session.add_page(backend.session, {regular("extra.bin", 9)}) == status::resource_error);
    CHECK(session.size() == 4);
    CHECK(session.confirm(backend.session) == status::ok);
    const outcome result = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(result.final_status == status::ok);
    CHECK(result.deleted == 4);
    CHECK(backend.removed.size() == 4);
}

/* Regression B-B: a stale/refused execute must define every per-item slot, even
 * when the caller buffer still holds values from a previous batch. */
void test_stale_execute_overwrites_stale_results() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    backend.add_utf8("b.txt", entry_kind::regular, 6);
    fixture store(4);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5), regular("b.txt", 6)}) == status::ok);
    CHECK(session.confirm(backend.session) == status::ok);
    for (auto &slot : store.results)
        slot = item_result::deleted;
    session.notify_namespace_mutation();
    const outcome result = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(result.final_status == status::stale);
    CHECK(result.per_item_count == 2);
    CHECK(result.deleted == 0);
    CHECK(result.not_attempted == 2);
    CHECK(store.results[0] == item_result::not_attempted);
    CHECK(store.results[1] == item_result::not_attempted);
    /* Sentinel beyond the batch is untouched and the batch never removed. */
    CHECK(store.results[2] == item_result::deleted);
    CHECK(backend.removed.empty());

    /* A short results buffer is refused before any removal. */
    fake_backend short_backend;
    short_backend.add_utf8("x.txt", entry_kind::regular, 1);
    short_backend.add_utf8("y.txt", entry_kind::regular, 2);
    fixture short_store(2);
    selection short_session;
    CHECK(short_session.begin(short_backend.ops(), short_store.store(), "/docs") == status::ok);
    CHECK(short_session.add_page(short_backend.session, {regular("x.txt", 1), regular("y.txt", 2)}) == status::ok);
    CHECK(short_session.confirm(short_backend.session) == status::ok);
    item_result one[1] = {item_result::deleted};
    const outcome refused = short_session.execute(short_backend.session, one, 1);
    CHECK(refused.final_status == status::invalid_state);
    CHECK(short_backend.removed.empty());
    CHECK(one[0] == item_result::deleted);
}

/* Regression B-C: a session revoked mid-batch stops before the next removal. */
void test_session_revoked_mid_execute_stops_removing() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    backend.add_utf8("b.txt", entry_kind::regular, 6);
    backend.add_utf8("c.txt", entry_kind::regular, 7);
    backend.revoke_after_first_remove = true;
    fixture store(4);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5), regular("b.txt", 6), regular("c.txt", 7)}) ==
          status::ok);
    CHECK(session.confirm(backend.session) == status::ok);
    const outcome result = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(result.final_status == status::stale);
    CHECK(result.deleted == 1);
    CHECK(result.failed == 0);
    CHECK(result.not_attempted == 2);
    CHECK(backend.removed.size() == 1 && backend.removed[0] == "a.txt");
    CHECK(store.results[0] == item_result::deleted);
    CHECK(store.results[1] == item_result::not_attempted);
    CHECK(store.results[2] == item_result::not_attempted);
}

/* Regression B-A: the sorted index must stay inside the caller's `order`
 * buffer for every capacity and insertion order, and the full index must keep
 * deduping without consuming capacity. */
void test_capacity_sweep_keeps_index_in_bounds_and_dedupes() {
    for (std::size_t capacity = 1; capacity <= 6; ++capacity) {
        fake_backend backend;
        std::vector<std::string> names;
        for (std::size_t index = 0; index <= capacity; ++index) {
            std::string name = "s" + std::to_string(index) + ".bin";
            backend.add_utf8(name, entry_kind::regular, index + 1);
            names.push_back(std::move(name));
        }
        item slots[7];
        std::size_t order[7];
        selection session;
        CHECK(session.begin(backend.ops(), storage{slots, order, capacity}, "/docs") == status::ok);
        std::vector<page_entry> page;
        for (std::size_t index = 0; index < capacity; ++index)
            page.push_back(regular(names[index], index + 1));
        CHECK(session.add_page(backend.session, page.data(), page.size()) == status::ok);
        CHECK(session.size() == capacity);
        /* Every accepted entry is still found by the full index. */
        for (std::size_t index = 0; index < capacity; ++index) {
            CHECK(session.add_page(backend.session, {regular(names[index], index + 1)}) == status::ok);
            CHECK(session.size() == capacity);
        }
        /* One new entry at capacity is refused and changes nothing. */
        CHECK(session.add_page(backend.session, {regular(names[capacity], capacity + 1)}) == status::resource_error);
        CHECK(session.size() == capacity);
        CHECK(session.confirm(backend.session) == status::ok);
        item_result results[7] = {};
        const outcome result = session.execute(backend.session, results, capacity);
        CHECK(result.final_status == status::ok);
        CHECK(result.deleted == capacity);
        CHECK(result.per_item_count == capacity);
        CHECK(backend.removed.size() == capacity);
    }

    /* Descending insertion at capacity 4 also exercises the shift path. */
    fake_backend backend;
    const char *names[] = {"p0.bin", "p1.bin", "p2.bin", "p3.bin"};
    for (std::size_t index = 0; index < 4; ++index)
        backend.add_utf8(names[index], entry_kind::regular, index + 1);
    item slots[4];
    std::size_t order[4];
    selection session;
    CHECK(session.begin(backend.ops(), storage{slots, order, 4}, "/docs") == status::ok);
    for (std::size_t index = 4; index > 0; --index)
        CHECK(session.add_page(backend.session, {regular(names[index - 1], index)}) == status::ok);
    CHECK(session.size() == 4);
    for (std::size_t index = 0; index < 4; ++index) {
        CHECK(session.add_page(backend.session, {regular(names[index], index + 1)}) == status::ok);
        CHECK(session.size() == 4);
    }
}

/* Session revocation observed *between* revalidation and the destructive call:
 * the pre-remove recheck must stop the batch with zero removals. */
void test_session_revoked_before_remove_stops_batch() {
    fake_backend backend;
    backend.add_utf8("a.txt", entry_kind::regular, 5);
    backend.add_utf8("b.txt", entry_kind::regular, 6);
    backend.revoke_after_first_revalidate = true;
    fixture store(4);
    selection session;
    CHECK(session.begin(backend.ops(), store.store(), "/docs") == status::ok);
    CHECK(session.add_page(backend.session, {regular("a.txt", 5), regular("b.txt", 6)}) == status::ok);
    CHECK(session.confirm(backend.session) == status::ok);
    const outcome result = session.execute(backend.session, store.result_data(), store.result_capacity());
    CHECK(result.final_status == status::stale);
    CHECK(result.deleted == 0);
    CHECK(result.not_attempted == 2);
    CHECK(store.results[0] == item_result::not_attempted);
    CHECK(store.results[1] == item_result::not_attempted);
    CHECK(backend.removed.empty());
}

} // namespace

int main() {
    test_cross_page_selection_dedupes_case_and_cp437();
    test_invalid_pages_are_rejected_atomically();
    test_authentication_and_single_confirmation();
    test_any_portal_mutation_invalidates_the_selection();
    test_generation_change_without_notification_is_still_stale();
    test_replaced_item_is_stale_and_never_deleted();
    test_replaced_item_detected_by_revalidation_only();
    test_stops_at_first_failure();
    test_media_error_aborts_without_retry();
    test_execute_is_instance_reentrant_guarded();
    test_input_boundaries_reject_invalid_paths_and_names();
    test_uint64_size_is_compared_without_truncation();
    test_begin_reset_and_refused_execute_keep_state();
    test_capacity_is_caller_owned_and_pages_are_admitted_atomically();
    test_selection_is_bound_to_the_starting_session();
    test_session_revocation_and_rotation_invalidate_the_selection();
    test_session_identity_cannot_be_absent();
    test_full_capacity_index_insertion_stays_in_bounds();
    test_stale_execute_overwrites_stale_results();
    test_session_revoked_mid_execute_stops_removing();
    test_session_revoked_before_remove_stops_batch();
    test_capacity_sweep_keeps_index_in_bounds_and_dedupes();
    if (failures)
        return 1;
    std::puts("PASS: cyberdeck_portal_mdelete");
    return 0;
}
