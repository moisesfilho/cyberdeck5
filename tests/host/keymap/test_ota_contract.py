#!/usr/bin/env python3
"""Integration boundaries which need ESP-IDF/LVGL and cannot link on host."""

from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[3]
firmware = (ROOT / "components/cyberdeck/src/apps/ota/cyberdeck_ota.cpp").read_text()
serial = (ROOT / "components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp").read_text()
boot = (ROOT / "main/app_main.cpp").read_text()
ui = (ROOT / "components/cyberdeck/src/platform/display/cyberdeck_ui.cpp").read_text()
apps = (ROOT / "components/cyberdeck/src/apps/system/cyberdeck_system_apps.cpp").read_text()
partition_lines = [line.split(",")[:5] for line in (ROOT / "partitions.csv").read_text().splitlines()
                   if line.strip() and not line.lstrip().startswith("#")]
parts = {columns[0].strip(): (columns[1].strip(), columns[2].strip(), columns[4].strip())
         for columns in partition_lines}
assert parts["otadata"] == ("data", "ota", "0x2000")
for name, subtype in (("factory", "factory"), ("ota_0", "ota_0"), ("ota_1", "ota_1")):
    assert parts[name] == ("app", subtype, "4M")
assert "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y" in (ROOT / "sdkconfig.defaults").read_text()
assert "CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y" in (ROOT / "sdkconfig.defaults").read_text()

for boundary in ("mbedtls_md_info_from_type(MBEDTLS_MD_SHA256)", "s_nonce_deadline = 0",
                 "X-OTA-Version", "X-OTA-Size", "valid_package_mac(package)",
                 "s_phase = phase::approved_upload", "s_phase = phase::awaiting_confirmation",
                 "mbedtls_md_update(&hash", "same_bytes(received_sha, package.sha.data()",
                 "esp_ota_end(handle)", "esp_ota_set_boot_partition(partition)",
                 "esp_ota_mark_app_valid_cancel_rollback()", "esp_ota_mark_app_invalid_rollback_and_reboot()"):
    assert boundary in firmware, boundary
prepare = firmware[firmware.index("esp_err_t prepare("):firmware.index("esp_err_t upload(")]
upload = firmware[firmware.index("esp_err_t upload("):firmware.index("esp_err_t load_key(")]
assert "esp_ota_begin(" not in prepare, "physical confirmation must precede transfer/flash writes"
assert prepare.index("s_phase = phase::awaiting_confirmation") < prepare.index("reply(req, \"202 Accepted\"")
assert upload.index("s_phase != phase::approved_upload") < upload.index("esp_ota_begin(partition")
assert "esp_ota_begin(partition, OTA_WITH_SEQUENTIAL_WRITES, &handle)" in upload
assert "esp_ota_begin(partition, package.size" not in upload
assert "std::strcmp(description.version, package.version) == 0" in upload
assert '"/ota/prepare"' in firmware
assert "Autorizar firmware %s?" in ui and "Enviando firmware %s" in ui
assert "bytes_sent\\\":0" in prepare
assert "esp_ota_set_boot_partition" not in ui
assert "cyberdeck_ota::decide(key == LV_KEY_ENTER)" in ui
assert '"ota.key"' in serial and "cyberdeck_ota::serial_key" in serial
assert "ota.key" not in firmware
assert "&s_ota" in apps and '"cyberdeck.wifi"' in apps
checkpoint = boot.index("cyberdeck_system_apps_commit_ready()")
assert boot.index("cyberdeck_ota::confirm_boot()") > checkpoint
assert boot.index("cyberdeck_ota::reject_pending_boot()") > checkpoint
assert 'app_runtime.state("cyberdeck.ota") == cyberdeck_apps::app_state::running' in boot
assert re.search(r'config\.server_port\s*=\s*8080', firmware)
assert '"/ota/challenge"' in firmware and '"/ota/status"' in firmware
diag_header = (ROOT / "components/esp_lvgl_port/include/esp_lvgl_port_dsi_diag.h").read_text()
diag_port = (ROOT / "components/esp_lvgl_port/src/lvgl9/esp_lvgl_port_disp.c").read_text()
assert "lvgl_port_dsi_diag_begin(void)" in diag_header
assert "lvgl_port_dsi_diag_read(void)" in diag_header
assert "lvgl_port_dsi_diag_end(void)" in diag_header
assert "portENTER_CRITICAL(&s_dsi_diag_lock)" in diag_port
assert "dsi_diag_record_flush(" in diag_port
assert "xSemaphoreTake(disp_ctx->dsi_flush_sem, portMAX_DELAY)" in diag_port
assert diag_port.index("xSemaphoreTake(disp_ctx->dsi_flush_sem, portMAX_DELAY)") < diag_port.index("dsi_diag_record_flush((uint32_t)elapsed_us")
assert "new (std::nothrow) upload_diagnostics(" in firmware, "diagnostics must not grow HTTP task stack"
assert "std::array<diag_second, k_diag_seconds> seconds" in firmware
assert "constexpr size_t k_diag_seconds = 96" in firmware
overlay = (ROOT / "components/esp_lcd/dsi/esp_lcd_panel_dpi.c").read_text()
overlay_cmake = (ROOT / "components/esp_lcd/CMakeLists.txt").read_text()
assert "ESP-IDF esp_lcd DPI source changed" in overlay_cmake
assert "ESP-IDF esp_lcd Kconfig changed" in overlay_cmake
assert "ESP-IDF esp_lcd component wiring changed" in overlay_cmake
assert "if(NOT CMAKE_BUILD_EARLY_EXPANSION AND" in overlay_cmake
assert "(NOT CONFIG_LCD_DSI_ISR_CACHE_SAFE OR NOT CONFIG_LCD_DSI_ISR_HANDLER_IN_IRAM)" in overlay_cmake
assert "config LCD_DSI_ISR_CACHE_SAFE" in (ROOT / "components/esp_lcd/Kconfig").read_text()
assert "dsi/esp_lcd_panel_dpi.c" in overlay_cmake
assert overlay.index("atomic_fetch_add_explicit(&s_bridge_underruns") < overlay.index(
    "mipi_dsi_brg_ll_clear_interrupt_status(hal->bridge, intr_status)")
assert "atomic_fetch_add_explicit(&s_dma_frames" in overlay
assert "esp_lcd_dpi_diagnostics_read()" in firmware
assert "bridge_underruns=%lu dma_frames=%lu" in firmware
assert '"diagnostics unavailable: no memory"' in firmware
assert "s_diag_ui_active.store(false" in firmware and "lvgl_port_dsi_diag_end();" in firmware
assert upload.index("diagnostics->report(") < upload.index("esp_ota_get_partition_description(")
assert "cyberdeck_ota::note_ui_refresh(" in ui and "s_ota_timer = lv_timer_create(process_ota_confirmation, 250" in ui
# The default theme runs in light mode: every `lv_btn` inherits a rounded radius
# and a grey drop shadow offset downwards, which paints a light band along the
# bottom edge of the dark OTA panel.  Both the panel and its decision buttons
# must flatten that inherited chrome, and the panel must not set a lone border
# color without a width (dead style that hinted at the old bottom line).
flatten = ui[ui.index("void flatten_btn_chrome(lv_obj_t *obj) {"):]
flatten = flatten[:flatten.index("}")]
for channel in ("lv_obj_set_style_radius(obj, 0, 0)",
                "lv_obj_set_style_border_width(obj, 0, 0)",
                "lv_obj_set_style_outline_width(obj, 0, 0)",
                "lv_obj_set_style_shadow_width(obj, 0, 0)",
                "lv_obj_set_style_shadow_opa(obj, LV_OPA_TRANSP, 0)"):
    assert channel in flatten, channel
modal = ui[ui.index("s_ota_modal = lv_btn_create(s_menu);"):ui.index("lv_label_set_text(s_ota_title, message);")]
assert "flatten_btn_chrome(s_ota_modal);" in modal
assert "flatten_btn_chrome(button);" in modal
# The light theme paints `lv_btn` with `bg_color_primary` (blue); the panel
# buttons must use the greyscale palette fill shared with the music controls.
assert "const lv_color_t BUTTON = lv_color_hex(0x303030);" in ui
assert "lv_obj_set_style_bg_color(button, BUTTON, 0);" in modal
assert "border_color(s_ota_modal" not in ui
assert modal.index("s_ota_modal = lv_btn_create(s_menu);") < modal.index("flatten_btn_chrome(s_ota_modal);")
# --- Portal owner (NEG-OWNER-OTA-01..03): fail-closed quiesce -----------------
ota_header = (ROOT / "components/cyberdeck/include/apps/ota/cyberdeck_ota.h").read_text()
assert "quiesce_for_portal(unsigned timeout_ms)" in ota_header
assert "resume_after_portal()" in ota_header
assert "std::atomic<bool> s_portal_fenced{false};" in firmware
assert "std::atomic<bool> s_portal_quiesce_verified{false};" in firmware
assert "std::atomic<bool> s_sticky_fault{false};" in firmware
assert "std::atomic<unsigned> s_active_handlers{0};" in firmware
assert "std::atomic<bool> s_reboot_path_active{false};" in firmware
assert "struct handler_guard" in firmware
for handler_name in ("esp_err_t challenge(", "esp_err_t status_handler(", "esp_err_t prepare(",
                     "esp_err_t upload("):
    body = firmware[firmware.index(handler_name):]
    body = body[:body.index("\n}")]
    assert "handler_guard guard;" in body, f"{handler_name} must track in-flight handlers"
    assert "if (portal_fenced())" in body, f"{handler_name} must fence new admissions"
    assert body.index("if (portal_fenced())") < body.index("if (!local_peer(req))"), handler_name
quiesce = firmware[firmware.index("esp_err_t quiesce_for_portal("):]
quiesce = quiesce[:quiesce.index("\n}")]
assert "s_portal_fenced.store(true" in quiesce
assert quiesce.index("s_portal_fenced.store(true") < quiesce.index("httpd_stop(s_http)")
assert "s_stopping.store" not in quiesce, "quiesce must never cancel an in-flight upload"
assert "s_phase == phase::receiving" in quiesce and "s_phase == phase::activating" in quiesce
assert "s_active_handlers.load" in quiesce
assert "ESP_ERR_TIMEOUT" in quiesce
assert "s_reboot_path_active.load" in quiesce and "ESP_ERR_INVALID_STATE" in quiesce
assert "if (error != ESP_OK)" in quiesce and "s_sticky_fault.store(true" in quiesce
assert "s_http = nullptr" in quiesce
# Sticky flags never reset; lock order and restart flag ordering are fixed.
for sticky in ("s_sticky_fault.store(false", "s_reboot_path_active.store(false"):
    assert sticky not in firmware, f"{sticky} must never clear a sticky flag"
resume = firmware[firmware.index("esp_err_t resume_after_portal() {"):]
resume = resume[:resume.index("\n}")]
assert firmware.count("s_portal_fenced.store(false") == 1
assert "s_portal_fenced.store(false" in resume
for guard in ("s_portal_quiesce_verified.load", "s_http != nullptr", "s_sticky_fault.load",
              "s_reboot_path_active.load", "s_active_handlers.load",
              "global_normal_access_ready()", "s_phase != phase::idle",
              "s_phase != phase::failed"):
    assert guard in resume, f"OTA resume must verify {guard}"
assert resume.index("s_nonce_deadline = 0") < resume.index("s_portal_fenced.store(false")
assert "s_portal_quiesce_verified.store(false" in quiesce
assert "s_portal_quiesce_verified.store(true" in quiesce
assert quiesce.index("lock(s_mutex)") < quiesce.index("lock(s_http_mutex)"), "quiesce must take s_mutex before s_http_mutex"
start_body = firmware[firmware.index("esp_err_t start() {"):]
start_body = start_body[:start_body.index("\n}")]
assert "if (s_portal_fenced.load" in start_body, "start() must refuse after the OTA portal fence"
assert "std::lock_guard<std::mutex> http_lock(s_http_mutex);" in start_body
assert start_body.find("s_portal_fenced.load", start_body.index("http_lock(s_http_mutex)")) > 0, \
    "start must recheck portal fence under the HTTP mutex"
assert "s_sticky_fault.load" in start_body
assert "(void)httpd_stop(s_http);" not in start_body, "partial registration must not ignore httpd_stop failure"
assert "s_sticky_fault.store(true" in start_body
stop_body = firmware[firmware.index("esp_err_t stop(unsigned) {"):]
stop_body = stop_body[:stop_body.index("\n}")]
assert "s_stopping.store(true)" in stop_body, "normal OFF stop keeps aborting uploads"
assert "std::lock_guard<std::mutex> http_lock(s_http_mutex);" in stop_body
activate_task = firmware[firmware.index("void activation_task("):]
activate_task = activate_task[:activate_task.index("\n}")]
assert "s_reboot_path_active.store(true" in activate_task and "esp_restart();" in activate_task
assert activate_task.index("s_reboot_path_active.store(true") < activate_task.index("esp_restart()")
rollback = firmware[firmware.index("esp_err_t reject_pending_boot("):]
rollback = rollback[:rollback.index("\n}")]
assert "s_reboot_path_active.store(true" in rollback and "esp_ota_mark_app_invalid_rollback_and_reboot()" in rollback
assert rollback.index("s_reboot_path_active.store(true") < rollback.index("esp_ota_mark_app_invalid_rollback_and_reboot()")
for route in ('"/ota/challenge"', '"/ota/status"', '"/ota/prepare"', '"/ota"'):
    assert route in firmware
print("OTA portal owner (quiesce/fence/handler tracking): PASS")
print("OTA partition/auth/boot/serial/UI/pre-confirm-upload contracts: PASS")
