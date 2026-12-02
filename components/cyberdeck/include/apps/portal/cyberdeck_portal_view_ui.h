#pragma once

/* Internal LVGL-context API. The lifecycle owner must post worker updates to
 * the display task; none of these calls acquires the display lock. The close
 * callback must only enqueue work, never stop HTTP or wait for SD under LVGL. */
namespace cyberdeck_portal::view_ui {

using request_close_fn = bool (*)();

bool bind_close(request_close_fn request);
bool show_preparing();
bool show_active(const char *address, const char *code);
void show_failed();
// Call only after the portal grant has been revoked, normal owners restored,
// and the normal SD gate reopened. Does not perform any restoration itself.
bool finish_close();
bool visible();

} // namespace cyberdeck_portal::view_ui
