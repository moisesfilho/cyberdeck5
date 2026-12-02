#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

/* Minimal deterministic LVGL subset used to compile the real ESP_PLATFORM
 * cyberdeck_serial_click_injector.cpp on the host.  No sleep, no thread: the
 * test drives the queue, timers and widget deletion explicitly. */

struct lv_obj_t;
struct lv_event_t;
using lv_event_cb_t = void (*)(lv_event_t *);
using lv_result_t = int;

inline constexpr lv_result_t LV_RESULT_OK = 0;
inline constexpr lv_result_t LV_RESULT_INVALID = 1;
inline constexpr int LV_EVENT_DELETE = 1;
inline constexpr int LV_EVENT_CLICKED = 2;

struct lv_point_t {
    std::int32_t x{};
    std::int32_t y{};
};

struct lv_event_t {
    lv_obj_t *target{};
    void *user_data{};
};

struct lv_obj_class_t {
    int id{};
};

inline const lv_obj_class_t lv_label_class{1};
inline const lv_obj_class_t lv_textarea_class{2};

struct lv_obj_t {
    struct callback {
        lv_event_cb_t cb{};
        int filter{};
        void *user_data{};
    };

    lv_obj_t *parent{};
    std::vector<lv_obj_t *> children;
    std::string text;
    const lv_obj_class_t *type{};
    bool hidden{};
    bool clickable{};
    bool deleted{};
    std::vector<callback> callbacks;
};

inline lv_obj_t g_root;

inline lv_obj_t *lv_layer_top() {
    return &g_root;
}
inline lv_obj_t *lv_screen_active() {
    return &g_root;
}
inline bool lv_obj_is_hidden(lv_obj_t *obj) {
    return obj != nullptr && obj->hidden;
}
inline std::int32_t lv_obj_get_child_count(lv_obj_t *obj) {
    return obj == nullptr ? 0 : static_cast<std::int32_t>(obj->children.size());
}
inline lv_obj_t *lv_obj_get_child(lv_obj_t *obj, std::int32_t index) {
    if (obj == nullptr || index < 0 || static_cast<std::size_t>(index) >= obj->children.size())
        return nullptr;
    return obj->children[static_cast<std::size_t>(index)];
}
inline bool lv_obj_hit_test(lv_obj_t *obj, lv_point_t *) {
    return obj != nullptr && !obj->deleted && obj->clickable;
}
inline bool lv_obj_is_clickable(lv_obj_t *obj) {
    return obj != nullptr && !obj->deleted && obj->clickable;
}
inline lv_obj_t *lv_obj_get_parent(lv_obj_t *obj) {
    return obj == nullptr ? nullptr : obj->parent;
}
inline bool lv_obj_check_type(lv_obj_t *obj, const lv_obj_class_t *type) {
    return obj != nullptr && type != nullptr && obj->type == type;
}
inline const char *lv_label_get_text(lv_obj_t *obj) {
    return obj == nullptr ? nullptr : obj->text.c_str();
}
inline const char *lv_textarea_get_text(lv_obj_t *obj) {
    return obj == nullptr ? nullptr : obj->text.c_str();
}
inline void lv_obj_add_event_cb(lv_obj_t *obj, lv_event_cb_t cb, int filter, void *user_data) {
    if (obj == nullptr || cb == nullptr)
        return;
    obj->callbacks.push_back({cb, filter, user_data});
}
inline void lv_obj_remove_event_cb_with_user_data(lv_obj_t *obj, lv_event_cb_t cb, void *user_data) {
    if (obj == nullptr)
        return;
    for (auto it = obj->callbacks.begin(); it != obj->callbacks.end();) {
        if (it->cb == cb && it->user_data == user_data)
            it = obj->callbacks.erase(it);
        else
            ++it;
    }
}
inline void *lv_event_get_user_data(lv_event_t *event) {
    return event == nullptr ? nullptr : event->user_data;
}
inline void lv_obj_send_event(lv_obj_t *obj, int event_code, void *param) {
    if (obj == nullptr || obj->deleted)
        return;
    /* Copy first: a handler may delete the widget and its callback list. */
    const auto callbacks = obj->callbacks;
    for (const auto &entry : callbacks) {
        if (entry.filter == 0 || entry.filter == event_code) {
            lv_event_t event{obj, param};
            entry.cb(&event);
        }
    }
}
/* Test-only physical deletion path; production never calls it. */
inline void lv_obj_delete(lv_obj_t *obj) {
    if (obj == nullptr || obj->deleted)
        return;
    const auto callbacks = obj->callbacks;
    for (const auto &entry : callbacks) {
        if (entry.filter == 0 || entry.filter == LV_EVENT_DELETE) {
            lv_event_t event{obj, entry.user_data};
            entry.cb(&event);
        }
    }
    obj->deleted = true;
    obj->callbacks.clear();
}

/* Deterministic async queue: only queued callbacks can be cancelled.  A
 * callback popped by lv_async_begin_one() is "running" and cancel returns
 * INVALID, exactly like the production LVGL timer already removed. */
struct lv_async_entry {
    void (*cb)(void *){};
    void *user_data{};
};
inline std::vector<lv_async_entry> g_async_queue;
inline void (*g_running_cb)(void *) = nullptr;
inline void *g_running_user = nullptr;

inline lv_result_t lv_async_call(void (*cb)(void *), void *user_data) {
    if (cb == nullptr)
        return LV_RESULT_INVALID;
    g_async_queue.push_back({cb, user_data});
    return LV_RESULT_OK;
}
inline lv_result_t lv_async_call_cancel(void (*cb)(void *), void *user_data) {
    if (cb == nullptr)
        return LV_RESULT_INVALID;
    for (auto it = g_async_queue.begin(); it != g_async_queue.end(); ++it) {
        if (it->cb == cb && it->user_data == user_data) {
            g_async_queue.erase(it);
            return LV_RESULT_OK;
        }
    }
    return LV_RESULT_INVALID; /* running or already consumed */
}
inline bool lv_async_begin_one(void (**cb)(void *), void **user_data) {
    if (g_async_queue.empty())
        return false;
    const lv_async_entry entry = g_async_queue.front();
    g_async_queue.erase(g_async_queue.begin());
    g_running_cb = entry.cb;
    g_running_user = entry.user_data;
    if (cb != nullptr)
        *cb = entry.cb;
    if (user_data != nullptr)
        *user_data = entry.user_data;
    return true;
}
inline void lv_async_finish() {
    g_running_cb = nullptr;
    g_running_user = nullptr;
}
inline bool lv_async_run_one() {
    void (*cb)(void *) = nullptr;
    void *user_data = nullptr;
    if (!lv_async_begin_one(&cb, &user_data))
        return false;
    cb(user_data);
    lv_async_finish();
    return true;
}
inline std::size_t lv_async_pending() {
    return g_async_queue.size();
}
inline bool lv_async_running() {
    return g_running_cb != nullptr;
}
