#pragma once

#include <cstdint>

namespace cyberdeck_portal::close_policy {

/* Decision of one portal close attempt (TEST-PORTAL-CLOSE-01..08).
 *
 * A close is only complete when the listener stopped, the SD gate reopened and
 * every owner that was actually quiesced came back. Anything else keeps the
 * portal pending: the screen stays up with a retry path and the app service is
 * not released, so the SD is never handed to owners that are still stopped. */
enum class outcome : std::uint8_t {
    complete,
    retry_listener, /* `http::stop()` failed: the grant may still be held */
    retry_gate,     /* the inclusive gate refused to reopen */
    retry_restore,  /* the gate is open but an owner did not resume */
    retry_surface,  /* everything is back but the LVGL surface refused to close */
};

constexpr outcome evaluate(bool listener_stopped, bool gate_reopened, bool owners_restored, bool surface_closed) {
    if (!listener_stopped)
        return outcome::retry_listener;
    if (!gate_reopened)
        return outcome::retry_gate;
    if (!owners_restored)
        return outcome::retry_restore;
    if (!surface_closed)
        return outcome::retry_surface;
    return outcome::complete;
}

constexpr bool complete(outcome value) {
    return value == outcome::complete;
}

/* Terminal line for the user; says what to do instead of only what failed. */
constexpr const char *retry_message(outcome value) {
    switch (value) {
    case outcome::retry_listener:
        return "portal: falha ao parar o site; toque em Fechar para tentar de novo";
    case outcome::retry_gate:
        return "portal: SD ainda em uso exclusivo; toque em Fechar para tentar de novo";
    case outcome::retry_restore:
        return "portal: restauracao incompleta; toque em Fechar para tentar de novo";
    case outcome::retry_surface:
        return "portal: nao foi possivel fechar a tela; toque em Fechar para tentar de novo";
    case outcome::complete:
    default:
        return "";
    }
}

} // namespace cyberdeck_portal::close_policy
