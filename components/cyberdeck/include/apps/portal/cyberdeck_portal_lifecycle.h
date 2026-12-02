#pragma once

#include <cstddef>
#include <cstdint>

namespace cyberdeck_portal::lifecycle {

/* Narrow UI ports used by the ESP-only portal lifecycle worker.
 *
 * Every callback runs on the lifecycle task, never on the LVGL task, and must
 * acquire the display lock itself when it touches LVGL.  None of them may wait
 * for the SD or for a network peer: the owner restoration is bounded and the
 * portal screen keeps `Fechar` responsive through the input fence. */
struct ui_ports {
    void *context = nullptr;
    bool (*show_preparing)(void *context) = nullptr;
    bool (*show_active)(void *context, const char *address, const char *code) = nullptr;
    /* Returns false when the display lock could not be taken. */
    bool (*show_failed)(void *context) = nullptr;
    bool (*finish_close)(void *context) = nullptr;
    /* `a.b.c.d` or `[v6]` of the LAN address, never a secret. */
    bool (*local_address)(void *context, char *out, std::size_t capacity) = nullptr;
    /* Preflight for the command path (runs on the LVGL task): refuses the open
     * immediately when the UI cannot host the portal, so the terminal never
     * prints "preparing" for a screen that will not appear. */
    bool (*open_allowed)(void *context) = nullptr;
    /* One terminal line, used only to explain a refusal that happened after the
     * preflight (for example the OTA modal grabbed the screen). */
    void (*report)(void *context, const char *line) = nullptr;
    /* LVGL-side restoration: restart the shell workers whose callbacks live in
     * the UI and lift the portal input fence.  Runs only after the normal SD
     * gate reopened. */
    bool (*restore_normal)(void *context) = nullptr;
};

#ifdef ESP_PLATFORM
/* Creates the queue and the worker; called once from `cyberdeck_ui_init`. */
bool start(const ui_ports &ports);
/* Deinit: joins the worker. A visible or running portal is never torn down. */
void stop();
/* Non-blocking, LVGL-task safe: only enqueues a command. */
bool request_open();
bool request_close();
bool active();
#if CONFIG_CYBERDECK_PORTAL_FAULT_INJECTION
/* Diagnostics only (Kconfig, default off): forces `count` close attempts to
 * fail at `gate` — "listener", "gate", "restore" or "surface". `count == 0`
 * disarms. Writes the armed state as JSON into `json`; false means the gate
 * token is unknown. The hook disappears entirely when the option is off. */
bool debug_arm_close_fault(const char *gate, std::uint32_t count, char *json, std::size_t capacity);
#endif
#else
inline bool start(const ui_ports &) {
    return false;
}
inline void stop() {}
inline bool request_open() {
    return false;
}
inline bool request_close() {
    return false;
}
inline bool active() {
    return false;
}
#endif

} // namespace cyberdeck_portal::lifecycle
