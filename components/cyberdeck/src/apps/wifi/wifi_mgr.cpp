#include "apps/wifi/wifi_mgr.h"
#include "apps/wifi/cyberdeck_wifi_start_runner.h"
#include "apps/wifi/cyberdeck_wifi_state_listener_registry.h"
#include "apps/wifi/cyberdeck_wifi_stop_lifecycle.h"
#include "apps/wifi/cyberdeck_wifi_stop_runner.h"

static_assert(cyberdeck_wifi_state_listeners::registry::capacity == WIFI_MGR_MAX_STATE_LISTENERS,
              "listener registry capacity must match WIFI_MGR_MAX_STATE_LISTENERS");
#include "apps/ssh/ssh_client.h"
#include "apps/wifi/cyberdeck_wifi_event_dispatch.h"
#include "apps/wifi/cyberdeck_wifi_persistence_coordinator.h"
#include "apps/wifi/cyberdeck_wifi_persistence_queue.h"
#include "apps/wifi/wifi_storage.h"
#include "bsp/esp-bsp.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_hosted.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "platform/networking/cyberdeck_net_coordinator.h"
#include "platform/storage/cyberdeck_sd_io_coordinator.h"
#include <atomic>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "tab5_wifi";

static std::atomic<std::uint64_t> s_network_epoch{0};

#define SCAN_PERIOD_MS 30000
#define CONNECT_RETRY_BASE_MS 2000
#define CONNECT_RETRY_MAX_MS 30000
#define CONNECT_TIMEOUT_MS 15000
#define NET_SESSION_EVENT_QUEUE_LENGTH 4

struct wifi_callback_update {
    wifi_status_t status;
    bool enabled;
};
enum class net_session_event : uint8_t {
    SESSION_CONNECTING,
    SESSION_ONLINE,
    SESSION_SOCKET_ERROR,
};
typedef struct {
    wifi_state_cb_t cb;
    void *ctx;
} wifi_state_listener_t;

static void ip_event_handler(void *, esp_event_base_t, int32_t, void *);
static void wifi_event_handler(void *, esp_event_base_t, int32_t, void *);
static void log_scan_results(void);
static void clear_secret(char *buffer, size_t size);
enum class wipe_outcome : std::uint8_t { done, not_created, retained };
static void wipe_sensitive_state(bool teardown);
static wipe_outcome wipe_sensitive_state_bounded(std::uint32_t remaining_ms);
static esp_err_t wifi_mgr_hosted_transport_prepare_bounded(std::uint32_t budget_ms);

class wifi_storage_sink final : public cyberdeck_wifi_test::storage_sink {
  public:
    bool persist(const cyberdeck_wifi_test::ip_snapshot &snapshot) override {
        return wifi_storage_mount() == ESP_OK && wifi_storage_add_or_update(snapshot.ssid, snapshot.password) == ESP_OK;
    }
};

class wifi_retry_scheduler final : public cyberdeck_wifi_test::retry_scheduler {
  public:
    void arm() override {
        armed.store(true, std::memory_order_release);
    }
    void cancel() override {
        armed.store(false, std::memory_order_release);
    }
    std::atomic<bool> armed{false};
};

/* The public C API predates handles and consequently exposes one logical
 * manager.  Keep that unavoidable singleton explicit: every mutable object is
 * owned by this context, reset by rollback/teardown, and never shared with a
 * second lifetime.  This also makes ownership auditable and prevents the old
 * collection of unrelated process globals from leaking state across starts. */
struct wifi_manager_context {
    /* Seam unico de decisao do ciclo de vida (dono do estado de fase/pending/
     * deadline/generation).  O manager so executa join/queue/radio. */
    cyberdeck_wifi_lifecycle::lifecycle stop_lifecycle;
    TimerHandle_t scan_timer = NULL;
    TimerHandle_t retry_timer = NULL;
    TimerHandle_t connect_timeout_timer = NULL;
    wifi_cfg_t cfg{};
    bool has_cfg = false;
    std::atomic<bool> connected{false};
    std::atomic<bool> has_ip{false};
    bool wifi_enabled = true;
    int retry_delay_ms = CONNECT_RETRY_BASE_MS;
    wifi_scan_cb_t scan_cb = NULL;
    void *scan_cb_ctx = NULL;
    volatile bool scan_in_progress = false;
    SemaphoreHandle_t scan_mutex = NULL;
    bool scan_callback_pending = false;
    wifi_scan_cb_t pending_scan_cb = NULL;
    void *pending_scan_cb_ctx = NULL;
    bool scan_callback_active = false;
    wifi_scan_cb_t active_scan_cb = NULL;
    void *active_scan_cb_ctx = NULL;
    uint64_t active_scan_generation = 0;
    uint64_t scan_generation = 0;
    uint64_t pending_scan_generation = 0;
    char connected_ssid[33] = "";
    bool manual_connect = false;
    bool suppress_retry = false;
    std::atomic<bool> cancel_connect_pending{false};
    std::atomic<bool> wifi_disconnect_pending{false};
    std::atomic<uint64_t> connection_token{0};
    cyberdeck_net_coordinator net_coordinator;
    TaskHandle_t net_worker = NULL;
    SemaphoreHandle_t net_mutex = NULL;
    QueueHandle_t net_session_event_queue = NULL;
    std::atomic<uint32_t> net_session_event_drops{0};
    TaskHandle_t wifi_event_worker = NULL;
    SemaphoreHandle_t wifi_event_mutex = NULL;
    SemaphoreHandle_t wifi_event_worker_wake = NULL;
    SemaphoreHandle_t wifi_event_worker_quiesced = NULL;
    SemaphoreHandle_t net_worker_wake = NULL;
    SemaphoreHandle_t net_worker_quiesced = NULL;
    std::atomic<bool> retry_timer_pending{false};
    std::atomic<bool> scan_timer_pending{false};
    std::atomic<bool> connect_timeout_pending{false};
    SemaphoreHandle_t state_listener_mutex = NULL;
    std::atomic<bool> wifi_event_stop_requested{false};
    std::atomic<bool> net_stop_requested{false};
    bool wifi_event_worker_quarantined = false;
    cyberdeck_wifi_test::event_dispatch wifi_dispatch;
    cyberdeck_wifi_test::persistence_queue wifi_persistence;
    cyberdeck_wifi_test::portal_predrain portal_predrain;
    std::atomic<bool> ui_notify_pending{false};
    QueueHandle_t state_callback_queue = NULL;
    std::atomic<uint32_t> persist_retry_delay_ms{250};
    std::atomic<bool> scan_done_pending{false};
    std::atomic<bool> lifecycle_busy{false};
    bool started = false;
    bool radio_enabled = false;
    bool wifi_initialized = false;
    bool event_loop_created = false;
    bool netif_initialized = false;
    bool wifi_handler_registered = false;
    bool got_ip_handler_registered = false;
    bool lost_ip_handler_registered = false;
    esp_netif_t *sta_netif = NULL;
    wifi_state_listener_t state_listeners[WIFI_MGR_MAX_STATE_LISTENERS] = {};
    wifi_storage_sink storage_sink;
    wifi_retry_scheduler retry_scheduler;
    cyberdeck_wifi_test::persistence_coordinator persistence;

    wifi_manager_context() : persistence(wifi_dispatch, wifi_persistence, storage_sink, retry_scheduler) {}
};

static wifi_manager_context &wifi_context() {
    /* There is intentionally no public instance API to attach a second
     * context.  The function-local singleton gives the C compatibility API a
     * single, explicit owner while avoiding static initialization ordering
     * between IDF objects and the manager. */
    static wifi_manager_context context;
    return context;
}

class lifecycle_guard final {
  public:
    lifecycle_guard() : owner(!wifi_context().lifecycle_busy.exchange(true, std::memory_order_acq_rel)) {}
    ~lifecycle_guard() {
        if (owner)
            wifi_context().lifecycle_busy.store(false, std::memory_order_release);
    }
    bool owner;
};

#define s_scan_timer (wifi_context().scan_timer)
#define s_retry_timer (wifi_context().retry_timer)
#define s_connect_timeout_timer (wifi_context().connect_timeout_timer)
#define s_cfg (wifi_context().cfg)
#define s_has_cfg (wifi_context().has_cfg)
#define s_connected (wifi_context().connected)
#define s_wifi_enabled (wifi_context().wifi_enabled)
#define s_retry_delay_ms (wifi_context().retry_delay_ms)
#define s_scan_cb (wifi_context().scan_cb)
#define s_scan_cb_ctx (wifi_context().scan_cb_ctx)
#define s_scan_in_progress (wifi_context().scan_in_progress)
#define s_scan_mutex (wifi_context().scan_mutex)
#define s_scan_callback_pending (wifi_context().scan_callback_pending)
#define s_pending_scan_cb (wifi_context().pending_scan_cb)
#define s_pending_scan_cb_ctx (wifi_context().pending_scan_cb_ctx)
#define s_scan_callback_active (wifi_context().scan_callback_active)
#define s_active_scan_cb (wifi_context().active_scan_cb)
#define s_active_scan_cb_ctx (wifi_context().active_scan_cb_ctx)
#define s_active_scan_generation (wifi_context().active_scan_generation)
#define s_scan_generation (wifi_context().scan_generation)
#define s_pending_scan_generation (wifi_context().pending_scan_generation)
#define s_connected_ssid (wifi_context().connected_ssid)
#define s_has_ip (wifi_context().has_ip)
#define s_manual_connect (wifi_context().manual_connect)
#define s_suppress_retry (wifi_context().suppress_retry)
#define s_cancel_connect_pending (wifi_context().cancel_connect_pending)
#define s_wifi_disconnect_pending (wifi_context().wifi_disconnect_pending)
#define s_connection_token (wifi_context().connection_token)
#define s_net_coordinator (wifi_context().net_coordinator)
#define s_net_worker (wifi_context().net_worker)
#define s_net_mutex (wifi_context().net_mutex)
#define s_net_session_event_queue (wifi_context().net_session_event_queue)
#define s_net_session_event_drops (wifi_context().net_session_event_drops)
#define s_wifi_event_worker (wifi_context().wifi_event_worker)
#define s_wifi_event_mutex (wifi_context().wifi_event_mutex)
#define s_wifi_event_worker_wake (wifi_context().wifi_event_worker_wake)
#define s_wifi_event_worker_quiesced (wifi_context().wifi_event_worker_quiesced)
#define s_net_worker_wake (wifi_context().net_worker_wake)
#define s_net_worker_quiesced (wifi_context().net_worker_quiesced)
#define s_retry_timer_pending (wifi_context().retry_timer_pending)
#define s_scan_timer_pending (wifi_context().scan_timer_pending)
#define s_connect_timeout_pending (wifi_context().connect_timeout_pending)
#define s_wifi_event_stop_requested (wifi_context().wifi_event_stop_requested)
#define s_wifi_event_worker_quarantined (wifi_context().wifi_event_worker_quarantined)
#define s_net_stop_requested (wifi_context().net_stop_requested)
#define s_wifi_dispatch (wifi_context().wifi_dispatch)
#define s_wifi_persistence (wifi_context().wifi_persistence)
#define s_ui_notify_pending (wifi_context().ui_notify_pending)
#define s_state_callback_queue (wifi_context().state_callback_queue)
#define s_persist_retry_delay_ms (wifi_context().persist_retry_delay_ms)
#define s_persist_retry_armed (wifi_context().retry_scheduler.armed)
#define s_scan_done_pending (wifi_context().scan_done_pending)
#define s_started (wifi_context().started)
#define s_radio_enabled (wifi_context().radio_enabled)
static bool s_hosted_transport_ready = false;
#define s_wifi_initialized (wifi_context().wifi_initialized)
#define s_event_loop_created (wifi_context().event_loop_created)
#define s_netif_initialized (wifi_context().netif_initialized)
#define s_wifi_handler_registered (wifi_context().wifi_handler_registered)
#define s_got_ip_handler_registered (wifi_context().got_ip_handler_registered)
#define s_lost_ip_handler_registered (wifi_context().lost_ip_handler_registered)
#define s_sta_netif (wifi_context().sta_netif)
#define s_state_listener_mutex (wifi_context().state_listener_mutex)
/* Visoes read-only do seam: nenhuma segunda maquina no manager. */
#define s_lifecycle (wifi_context().stop_lifecycle.current_phase())
#define s_stop_pending (wifi_context().stop_lifecycle.current_pending())

/* W-retry: teto operacional quando o chamador pede stop sem limite; o quiesce
 * dos listeners exige um deadline finito (UINT32_MAX nao tem deadline). */
constexpr uint32_t kWifiStopMaxBudgetMs = 10000;
/* Settle fisico do rail C6 depois de energizar e antes de `esp_hosted_init`.
 * Fonte unica do valor: o start runner cobra esta espera do saldo do budget
 * (P-S2-2) antes de chamar `wifi_mgr_hosted_transport_prepare`; o boot usa a
 * mesma constante sem budget (limitacao declarada B5-analoga). */
constexpr uint32_t kWifiHostedRailSettleMs = 500;

namespace {
constexpr bool listener_lock(void *, std::uint32_t timeout_ms) {
    if (s_state_listener_mutex == NULL)
        return false;
    const TickType_t ticks = timeout_ms == UINT32_MAX ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTake(s_state_listener_mutex, ticks) == pdTRUE;
}
void listener_unlock(void *) {
    xSemaphoreGive(s_state_listener_mutex);
}
void *listener_current_task(void *) {
    return static_cast<void *>(xTaskGetCurrentTaskHandle());
}
/* Relogio monotonic do deadline do quiesce (unica fonte de tempo de parede). */
std::uint64_t listener_now_us(void *) {
    return static_cast<std::uint64_t>(esp_timer_get_time());
}
cyberdeck_wifi_state_listeners::registry &listeners() {
    static cyberdeck_wifi_state_listeners::registry instance(cyberdeck_wifi_state_listeners::hooks{
        nullptr, listener_lock, listener_unlock, listener_current_task, listener_now_us});
    return instance;
}
} // namespace
#define s_wifi_storage_sink (wifi_context().storage_sink)
#define s_wifi_retry_scheduler (wifi_context().retry_scheduler)
#define s_wifi_persistence_coordinator (wifi_context().persistence)
#define s_portal_predrain (wifi_context().portal_predrain)

/* Startup is transactional.  Toda a orquestracao (criacao, hosted, filas,
 * teardown observado e publicacao de fase) vive no
 * `cyberdeck_wifi_start_runner`; `rollback_start` deixou de existir aqui. */
static bool join_worker(TaskHandle_t &task, SemaphoreHandle_t quiesced, SemaphoreHandle_t wake, TickType_t timeout) {
    if (task == NULL)
        return true;
    if (wake != NULL)
        (void)xSemaphoreGive(wake);
    if (quiesced == NULL || xSemaphoreTake(quiesced, timeout) != pdTRUE)
        return false;
    task = NULL;
    return true;
}

static void clear_secret(char *buffer, size_t size) {
    if (buffer == NULL || size == 0)
        return;
    volatile unsigned char *p = reinterpret_cast<volatile unsigned char *>(buffer);
    while (size-- != 0)
        *p++ = 0;
}

/* Central owner of credentials held by the manager and its bounded queues.
 * The event worker owns producer_pending/persist_pending; the flag asks it to
 * wipe those stack objects before accepting more work.  All heap/global
 * snapshots are wiped synchronously while the event mutex is held. */
/* Payload sensivel (sem mutex): identico nos caminhos legado e bounded. */
static void wipe_sensitive_payload(void) {
    clear_secret(s_cfg.password, sizeof(s_cfg.password));
    s_cfg.ssid[0] = '\0';
    s_has_cfg = false;
    s_connection_token.fetch_add(1, std::memory_order_acq_rel);
}

static void wipe_sensitive_commit(bool teardown) {
    if (teardown)
        s_wifi_persistence_coordinator.teardown();
    else
        s_wifi_persistence_coordinator.disconnect(s_connection_token.load(std::memory_order_acquire));
}

static void wipe_sensitive_state(bool teardown) {
    wipe_sensitive_payload();
    if (s_wifi_event_mutex != NULL && xSemaphoreTake(s_wifi_event_mutex, portMAX_DELAY) == pdTRUE) {
        wipe_sensitive_commit(teardown);
        xSemaphoreGive(s_wifi_event_mutex);
    } else {
        wipe_sensitive_commit(teardown);
    }
}

/* Variante do caminho de STOP/RETRY (A4): o mutex e tomado com o SALDO da
 * operacao (`pdMS_TO_TICKS`, floor) e nunca com portMAX_DELAY.  `retained`
 * quando o mutex existe e o take falha/expira; `not_created` quando ele nunca
 * foi criado (o runner so prossegue com os workers provadamente juntados). */
static wipe_outcome wipe_sensitive_state_bounded(std::uint32_t remaining_ms) {
    wipe_sensitive_payload();
    if (s_wifi_event_mutex == NULL) {
        wipe_sensitive_commit(true);
        return wipe_outcome::not_created;
    }
    const TickType_t ticks = pdMS_TO_TICKS(remaining_ms);
    if (ticks == 0)
        return wipe_outcome::retained; /* fail-closed: sem espera, sem teardown */
    if (xSemaphoreTake(s_wifi_event_mutex, ticks) != pdTRUE)
        return wipe_outcome::retained;
    wipe_sensitive_commit(true);
    xSemaphoreGive(s_wifi_event_mutex);
    return wipe_outcome::done;
}

static void notify_state(void) {
    wifi_status_t status = {};
    status.connected = s_connected;
    status.has_ip = s_has_ip;
    status.connection_token = s_connection_token.load(std::memory_order_acquire);
    snprintf(status.ssid, sizeof(status.ssid), "%s", s_connected_ssid);
    if (s_has_ip) {
        esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (netif != NULL) {
            esp_netif_ip_info_t ip;
            if (esp_netif_get_ip_info(netif, &ip) == ESP_OK) {
                snprintf(status.ip, sizeof(status.ip), IPSTR, IP2STR(&ip.ip));
            }
        }
    }
    if (status.ip[0] == '\0')
        snprintf(status.ip, sizeof(status.ip), "-");
    /* Event handlers and the persistence worker must never call arbitrary
     * clients.  The UI task drains this single coalescing snapshot queue and
     * invokes listeners in its own safe context. */
    if (s_state_callback_queue != NULL) {
        wifi_callback_update update = {status, s_wifi_enabled};
        (void)xQueueOverwrite(s_state_callback_queue, &update);
    }
}

void wifi_mgr_process_state_callbacks(void) {
    lifecycle_guard lifecycle;
    if (!lifecycle.owner)
        return;
    /* Guarda do REGISTRY real antes do receive: dispatch recursivo na mesma
     * task nao pode consumir o snapshot coalescido (sem perda de evento). */
    const bool nested_dispatch = listeners().dispatching_on_current_task() || listeners().dispatching();
    if (nested_dispatch)
        return;
    if (s_state_callback_queue == NULL)
        return;
    wifi_callback_update update = {};
    if (xQueueReceive(s_state_callback_queue, &update, 0) != pdTRUE)
        return;
    /* Lista/marker/guardas/lock por listener e ACK vivem no registry extraido;
     * a fila coalescida/lifecycle continuam aqui (sem mudar ordem/semantica). */
    (void)listeners().dispatch(&update.status, update.enabled);
}

static void request_ui_notify(void) {
    s_ui_notify_pending.store(true, std::memory_order_release);
}

static void wifi_event_worker(void *arg) {
    if (arg != &wifi_context())
        return;
    for (;;) {
        if (s_wifi_event_stop_requested.load(std::memory_order_acquire))
            break;
        if (s_scan_done_pending.exchange(false, std::memory_order_acq_rel))
            log_scan_results();
        if (s_wifi_event_stop_requested.load(std::memory_order_acquire))
            break;
        if (s_started && s_wifi_enabled && s_connected && s_has_ip) {
            if (xSemaphoreTake(s_wifi_event_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                if (s_wifi_event_stop_requested.load(std::memory_order_acquire)) {
                    xSemaphoreGive(s_wifi_event_mutex);
                    break;
                }
                bool persisted = false;
                if (s_portal_predrain.pumps_allowed()) {
                    (void)s_wifi_persistence_coordinator.pump_producer();
                    persisted = s_wifi_persistence_coordinator.pump_persistence();
                }
                xSemaphoreGive(s_wifi_event_mutex);
                if (persisted && !esp_sntp_enabled()) {
                    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
                    esp_sntp_setservername(0, "pool.ntp.org");
                    esp_sntp_setservername(1, "time.google.com");
                    esp_sntp_init();
                }
                request_ui_notify();
            }
        } else if (s_wifi_persistence_coordinator.retry_pending()) {
            /* While the portal handoff is fenced the queue is retained (never
             * wiped) so pending credentials are not lost; the handoff reports
             * failure instead of claiming a clean drain.  The fence and the
             * pending flag are re-checked under the event lock: the outer read
             * is only a hint, so a freeze published meanwhile cannot be
             * bypassed. */
            if (xSemaphoreTake(s_wifi_event_mutex, portMAX_DELAY) == pdTRUE) {
                if (!s_portal_predrain.fenced() &&
                    s_wifi_persistence_coordinator.retry_pending())
                    s_wifi_persistence_coordinator.rollback();
                xSemaphoreGive(s_wifi_event_mutex);
            }
        }
        if (s_wifi_event_stop_requested.load(std::memory_order_acquire))
            break;
        if (s_portal_predrain.pumps_allowed() && s_wifi_persistence_coordinator.retry_pending()) {
            const uint32_t delay = s_persist_retry_delay_ms.load(std::memory_order_relaxed);
            (void)xSemaphoreTake(s_wifi_event_worker_wake, pdMS_TO_TICKS(delay));
            if (s_wifi_event_stop_requested.load(std::memory_order_acquire))
                break;
            /* Re-check freeze and the pending retry under the event lock: a
             * freeze/network fence published during the wait must win over the
             * outer hint, and only an actual rearm doubles the delay. */
            bool rearmed = false;
            if (xSemaphoreTake(s_wifi_event_mutex, portMAX_DELAY) == pdTRUE) {
                if (s_portal_predrain.pumps_allowed() &&
                    s_wifi_persistence_coordinator.retry_pending()) {
                    s_wifi_persistence_coordinator.on_retry_timer();
                    rearmed = true;
                }
                xSemaphoreGive(s_wifi_event_mutex);
            }
            if (rearmed && delay < 8000)
                s_persist_retry_delay_ms.store(delay * 2, std::memory_order_relaxed);
        } else {
            s_persist_retry_delay_ms.store(250, std::memory_order_relaxed);
        }
        if (s_wifi_event_stop_requested.load(std::memory_order_acquire))
            break;
        if (s_ui_notify_pending.exchange(false, std::memory_order_acq_rel))
            notify_state();
        (void)xSemaphoreTake(s_wifi_event_worker_wake, pdMS_TO_TICKS(20));
    }
    (void)xSemaphoreGive(s_wifi_event_worker_quiesced);
    vTaskDelete(NULL);
}

/* The coordinator is fed by SSH/event/timer contexts and drained by its own
 * worker.  Keep its small state machine serialized without holding the lock
 * while executing the returned (potentially heavy) operation. */
static bool net_lock(void) {
    return s_net_mutex != NULL && xSemaphoreTake(s_net_mutex, portMAX_DELAY) == pdTRUE;
}

static void net_unlock(void) {
    if (s_net_mutex != NULL)
        xSemaphoreGive(s_net_mutex);
}

static void record_net_session_event_drop(void) {
    uint32_t drops = s_net_session_event_drops.load(std::memory_order_relaxed);
    while (drops != UINT32_MAX && !s_net_session_event_drops.compare_exchange_weak(
                                      drops, drops + 1, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

static bool submit_cancel_connect_locked(void) {
    s_net_coordinator.request_cancel_connect();
    const bool accepted = s_net_coordinator.has_pending_work(cyberdeck_net_work::CANCEL_CONNECT);
    if (accepted)
        s_cancel_connect_pending.store(false, std::memory_order_release);
    return accepted;
}

static bool submit_wifi_disconnect_locked(void) {
    s_net_coordinator.request_wifi_disconnect();
    const bool accepted = s_net_coordinator.has_pending_work(cyberdeck_net_work::WIFI_DISCONNECT);
    if (accepted)
        s_wifi_disconnect_pending.store(false, std::memory_order_release);
    return accepted;
}

static void net_notice_sink(cyberdeck_net_notice notice, void *) {
    if (notice == cyberdeck_net_notice::SSH_OFFLINE) {
        /* Delivery is owned by drain_pending(), so duplicate socket reports
         * cannot produce duplicate production handling here. */
        ESP_LOGW(TAG, "sessao SSH ficou offline por erro de socket");
    }
}

/* Cap do lock de estado de scan para os caminhos NAO-stop.  O stop/retry usa
 * `scan_state_lock(ticks)` com o timeout derivado do saldo (A1) e nunca este
 * valor fixo. */
static constexpr std::uint32_t k_scan_state_lock_cap_ms = 100;

static bool scan_state_lock(TickType_t timeout) {
    return s_scan_mutex != NULL && xSemaphoreTake(s_scan_mutex, timeout) == pdTRUE;
}

static bool scan_state_lock(void) {
    return scan_state_lock(pdMS_TO_TICKS(k_scan_state_lock_cap_ms));
}

static void scan_state_unlock(void) {
    if (s_scan_mutex != NULL) {
        xSemaphoreGive(s_scan_mutex);
    }
}

static void load_nvs_wifi_enabled(void) {
    nvs_handle_t h;
    if (nvs_open("radios", NVS_READONLY, &h) == ESP_OK) {
        uint8_t val = 1;
        if (nvs_get_u8(h, "wifi_en", &val) == ESP_OK) {
            s_wifi_enabled = (val != 0);
        }
        nvs_close(h);
    }
}

static void save_nvs_wifi_enabled(bool en) {
    nvs_handle_t h;
    if (nvs_open("radios", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "wifi_en", en ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void log_scan_results(void) {
    uint64_t generation = 0;
    if (scan_state_lock()) {
        generation = s_scan_generation;
        scan_state_unlock();
    }
    uint16_t ap_num = 0;
    esp_err_t num_err = esp_wifi_scan_get_ap_num(&ap_num);
    if (num_err != ESP_OK) {
        wifi_scan_cb_t cb = NULL;
        void *ctx = NULL;
        if (scan_state_lock()) {
            cb = s_scan_cb;
            ctx = s_scan_cb_ctx;
            s_scan_cb = NULL;
            s_scan_cb_ctx = NULL;
            s_scan_callback_pending = false;
            s_pending_scan_cb = NULL;
            s_pending_scan_cb_ctx = NULL;
            s_scan_callback_active = cb != NULL;
            s_active_scan_cb = cb;
            s_active_scan_cb_ctx = ctx;
            s_active_scan_generation = generation;
            s_scan_in_progress = false;
            scan_state_unlock();
        }
        if (cb != NULL)
            cb(NULL, 0, ctx);
        if (scan_state_lock()) {
            if (s_scan_callback_active && s_active_scan_generation == generation && s_active_scan_cb == cb &&
                s_active_scan_cb_ctx == ctx) {
                s_scan_callback_active = false;
                s_active_scan_cb = NULL;
                s_active_scan_cb_ctx = NULL;
            }
            scan_state_unlock();
        }
        return;
    }
    if (ap_num == 0) {
        ESP_LOGI(TAG, "scan: nenhum AP encontrado");
        wifi_scan_cb_t cb = NULL;
        void *ctx = NULL;
        if (scan_state_lock()) {
            cb = s_scan_cb;
            ctx = s_scan_cb_ctx;
            s_scan_cb = NULL;
            s_scan_cb_ctx = NULL;
            s_scan_callback_pending = false;
            s_pending_scan_cb = NULL;
            s_pending_scan_cb_ctx = NULL;
            s_scan_callback_active = cb != NULL;
            s_active_scan_cb = cb;
            s_active_scan_cb_ctx = ctx;
            s_active_scan_generation = generation;
            s_scan_in_progress = false;
            scan_state_unlock();
        }
        if (cb != NULL)
            cb(NULL, 0, ctx);
        if (scan_state_lock()) {
            if (s_scan_callback_active && s_active_scan_generation == generation && s_active_scan_cb == cb &&
                s_active_scan_cb_ctx == ctx) {
                s_scan_callback_active = false;
                s_active_scan_cb = NULL;
                s_active_scan_cb_ctx = NULL;
            }
            scan_state_unlock();
        }
        return;
    }
    if (ap_num > WIFI_SCAN_MAX_APS) {
        ap_num = WIFI_SCAN_MAX_APS;
    }

    wifi_ap_record_t *aps = (wifi_ap_record_t *)calloc(ap_num, sizeof(wifi_ap_record_t));
    if (aps == NULL) {
        wifi_scan_cb_t cb = NULL;
        void *ctx = NULL;
        if (scan_state_lock()) {
            cb = s_scan_cb;
            ctx = s_scan_cb_ctx;
            s_scan_cb = NULL;
            s_scan_cb_ctx = NULL;
            s_scan_callback_pending = false;
            s_pending_scan_cb = NULL;
            s_pending_scan_cb_ctx = NULL;
            s_scan_callback_active = cb != NULL;
            s_active_scan_cb = cb;
            s_active_scan_cb_ctx = ctx;
            s_active_scan_generation = generation;
            s_scan_in_progress = false;
            scan_state_unlock();
        }
        if (cb != NULL)
            cb(NULL, 0, ctx);
        if (scan_state_lock()) {
            if (s_scan_callback_active && s_active_scan_generation == generation && s_active_scan_cb == cb &&
                s_active_scan_cb_ctx == ctx) {
                s_scan_callback_active = false;
                s_active_scan_cb = NULL;
                s_active_scan_cb_ctx = NULL;
            }
            scan_state_unlock();
        }
        return;
    }
    const bool records_ok = esp_wifi_scan_get_ap_records(&ap_num, aps) == ESP_OK;
    if (records_ok) {
        for (int i = 0; i < ap_num; i++) {
            ESP_LOGI(TAG, "scan[%d] ssid=\"%s\" rssi=%d ch=%d auth=%d", i, (char *)aps[i].ssid, aps[i].rssi,
                     aps[i].primary, (int)aps[i].authmode);
        }
    }
    wifi_scan_cb_t cb = NULL;
    void *ctx = NULL;
    if (scan_state_lock()) {
        cb = s_scan_cb;
        ctx = s_scan_cb_ctx;
        s_scan_cb = NULL;
        s_scan_cb_ctx = NULL;
        s_scan_callback_pending = false;
        s_pending_scan_cb = NULL;
        s_pending_scan_cb_ctx = NULL;
        s_scan_callback_active = cb != NULL;
        s_active_scan_cb = cb;
        s_active_scan_cb_ctx = ctx;
        s_active_scan_generation = generation;
        s_scan_in_progress = false;
        scan_state_unlock();
    }
    if (cb != NULL)
        cb(records_ok ? aps : NULL, records_ok ? ap_num : 0, ctx);
    free(aps);
    if (scan_state_lock()) {
        if (s_scan_callback_active && s_active_scan_generation == generation && s_active_scan_cb == cb &&
            s_active_scan_cb_ctx == ctx) {
            s_scan_callback_active = false;
            s_active_scan_cb = NULL;
            s_active_scan_cb_ctx = NULL;
        }
        scan_state_unlock();
    }
}

static void try_connect(void) {
    if (!s_has_cfg || s_cfg.ssid[0] == '\0') {
        return;
    }
    wifi_config_t wcfg;
    memset(&wcfg, 0, sizeof(wcfg));
    strlcpy((char *)wcfg.sta.ssid, s_cfg.ssid, sizeof(wcfg.sta.ssid));
    strlcpy((char *)wcfg.sta.password, s_cfg.password, sizeof(wcfg.sta.password));
    const int64_t config_started_us = esp_timer_get_time();
    const esp_err_t config_err = esp_wifi_set_config(WIFI_IF_STA, &wcfg);
    ESP_LOGI(TAG, "HOSTED_DIAG wifi stage=set_config result=%s duration_ms=%lld t_us=%lld", esp_err_to_name(config_err),
             static_cast<long long>((esp_timer_get_time() - config_started_us) / 1000),
             static_cast<long long>(esp_timer_get_time()));
    if (config_err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config falhou");
        clear_secret((char *)wcfg.sta.password, sizeof(wcfg.sta.password));
        return;
    }
    ESP_LOGI(TAG, "conectando a \"%s\"", s_cfg.ssid);
    esp_wifi_connect();
    clear_secret((char *)wcfg.sta.password, sizeof(wcfg.sta.password));
}

static void schedule_retry(void) {
    if (!s_has_cfg || s_retry_timer == NULL) {
        return;
    }
    xTimerChangePeriod(s_retry_timer, pdMS_TO_TICKS(s_retry_delay_ms), 0);
    xTimerStart(s_retry_timer, 0);
    s_retry_delay_ms *= 2;
    if (s_retry_delay_ms > CONNECT_RETRY_MAX_MS) {
        s_retry_delay_ms = CONNECT_RETRY_MAX_MS;
    }
}

static void retry_timer_cb(TimerHandle_t timer) {
    if (pvTimerGetTimerID(timer) != &wifi_context())
        return;
    if (s_net_stop_requested.load(std::memory_order_acquire))
        return;
    s_retry_timer_pending.store(true, std::memory_order_release);
    if (s_net_worker_wake != NULL)
        (void)xSemaphoreGive(s_net_worker_wake);
}

static TickType_t wifi_callback_lock_ticks(void) {
    return s_portal_predrain.fenced() ? pdMS_TO_TICKS(10) : portMAX_DELAY;
}

static void ip_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data) {
    if (arg != &wifi_context())
        return;
    if (event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        if (event == NULL)
            return;
        ESP_LOGI(TAG, "IP obtido: " IPSTR, IP2STR(&event->ip_info.ip));
        s_has_ip = true;
        s_network_epoch.fetch_add(1, std::memory_order_acq_rel);
        if (s_connect_timeout_timer != NULL)
            xTimerStop(s_connect_timeout_timer, 0);
        if (xSemaphoreTake(s_wifi_event_mutex, wifi_callback_lock_ticks()) == pdTRUE) {
            s_portal_predrain.note_network_change();
            cyberdeck_wifi_test::got_ip_event_data ip{event->ip_info.ip.addr};
            cyberdeck_wifi_test::connection_config config{s_connection_token.load(std::memory_order_acquire),
                                                          s_cfg.ssid, s_cfg.password};
            if (!s_portal_predrain.fenced()) {
                const auto admission = s_wifi_persistence_coordinator.admit_got_ip(ip, config);
                if (admission == cyberdeck_wifi_test::admission_result::full)
                    ESP_LOGW(TAG, "Wi-Fi persistence snapshot rejected: producer queue full");
            }
            xSemaphoreGive(s_wifi_event_mutex);
        }
        request_ui_notify();
    } else if (event_id == IP_EVENT_STA_LOST_IP) {
        s_has_ip = false;
        s_network_epoch.fetch_add(1, std::memory_order_acq_rel);
        ESP_LOGW(TAG, "IP perdido");
        const uint64_t old_token = s_connection_token.load(std::memory_order_acquire);
        s_connection_token.fetch_add(1, std::memory_order_acq_rel);
        if (xSemaphoreTake(s_wifi_event_mutex, wifi_callback_lock_ticks()) == pdTRUE) {
            if (s_portal_predrain.fenced()) {
                /* Preserve the pending queue for the failed handoff; only the
                 * stale generation is invalidated. */
                s_portal_predrain.note_network_change();
            } else {
                s_wifi_persistence_coordinator.disconnect(old_token);
            }
            xSemaphoreGive(s_wifi_event_mutex);
        }
        request_ui_notify();
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data) {
    if (arg != &wifi_context())
        return;
    switch (event_id) {
    case WIFI_EVENT_STA_START:
        ESP_LOGI(TAG, "STA iniciado");
        if (s_wifi_enabled) {
            /* STA_START runs on the system event task.  It only queues the
             * operation; scan/configuration/driver calls run on net_worker. */
            if (net_lock()) {
                if (s_has_cfg)
                    s_net_coordinator.request_retry();
                else
                    s_net_coordinator.request_scan();
                net_unlock();
            }
        }
        break;
    case WIFI_EVENT_SCAN_DONE:
        ESP_LOGI(TAG, "scan concluido");
        /* The system event task only records completion.  Reading records,
         * allocating a snapshot, and invoking client code belong to the
         * worker task. */
        s_scan_done_pending.store(true, std::memory_order_release);
        break;
    case WIFI_EVENT_STA_CONNECTED:
        ESP_LOGI(TAG, "conectado ao AP");
        s_connected = true;
        s_has_ip = false;
        s_network_epoch.fetch_add(1, std::memory_order_acq_rel);
        s_portal_predrain.note_network_change();
        s_retry_delay_ms = CONNECT_RETRY_BASE_MS;
        if (s_retry_timer != NULL)
            xTimerStop(s_retry_timer, 0);
        if (event_data != NULL) {
            const wifi_event_sta_connected_t *ev = (const wifi_event_sta_connected_t *)event_data;
            snprintf(s_connected_ssid, sizeof(s_connected_ssid), "%s", ev->ssid);
        }
        if (xSemaphoreTake(s_wifi_event_mutex, wifi_callback_lock_ticks()) == pdTRUE) {
            if (!s_portal_predrain.fenced())
                s_wifi_persistence_coordinator.on_connected(s_connection_token.load(std::memory_order_acquire),
                                                            s_connected_ssid);
            else
                s_portal_predrain.note_network_change();
            xSemaphoreGive(s_wifi_event_mutex);
        }
        request_ui_notify();
        break;
    case WIFI_EVENT_STA_DISCONNECTED:
        s_connected = false;
        s_has_ip = false;
        s_connected_ssid[0] = '\0';
        s_network_epoch.fetch_add(1, std::memory_order_acq_rel);
        s_portal_predrain.note_network_change();
        ESP_LOGW(TAG, "desconectado do AP");
        request_ui_notify();
        if (s_wifi_enabled && !s_manual_connect && !s_suppress_retry) {
            schedule_retry();
        }
        s_manual_connect = false;
        s_suppress_retry = false;
        break;
    default:
        break;
    }
}

static void scan_timer_cb(TimerHandle_t timer) {
    if (pvTimerGetTimerID(timer) != &wifi_context())
        return;
    if (s_net_stop_requested.load(std::memory_order_acquire))
        return;
    s_scan_timer_pending.store(true, std::memory_order_release);
    if (s_net_worker_wake != NULL)
        (void)xSemaphoreGive(s_net_worker_wake);
}

static esp_err_t wifi_mgr_disconnect_impl(void) {
    if (s_retry_timer != NULL)
        xTimerStop(s_retry_timer, 0);
    if (s_connect_timeout_timer != NULL)
        xTimerStop(s_connect_timeout_timer, 0);
    s_manual_connect = false;
    s_suppress_retry = true;
    wipe_sensitive_state(false);
    s_connected = false;
    s_has_ip = false;
    s_connected_ssid[0] = '\0';
    s_network_epoch.fetch_add(1, std::memory_order_acq_rel);
    const esp_err_t err = esp_wifi_disconnect();
    notify_state();
    ESP_LOGI(TAG, "desconectado manualmente da rede");
    return err;
}

/* This is intentionally separate from the full coordinator teardown.  A
 * timed-out/manual Wi-Fi attempt must not transition the shared coordinator
 * to TEARDOWN_DONE: the next scan or connection still belongs to the same
 * worker/coordinator lifetime. */
static esp_err_t wifi_mgr_cancel_connection_impl(void) {
    if (s_retry_timer != NULL)
        xTimerStop(s_retry_timer, 0);
    if (s_connect_timeout_timer != NULL)
        xTimerStop(s_connect_timeout_timer, 0);
    s_manual_connect = false;
    s_suppress_retry = true;
    s_connected = false;
    s_has_ip = false;
    s_connected_ssid[0] = '\0';
    s_network_epoch.fetch_add(1, std::memory_order_acq_rel);
    wipe_sensitive_state(false);
    const esp_err_t err = esp_wifi_disconnect();
    /* Publish failure with the active token before invalidating it.  Any
     * subsequent driver callback observes the new token and is stale. */
    notify_state();
    return err;
}

static void connect_timeout_timer_cb(TimerHandle_t timer) {
    if (pvTimerGetTimerID(timer) != &wifi_context())
        return;
    /* Timer callbacks only signal work.  In particular, the driver disconnect
     * operation must run from the network worker, not from the FreeRTOS timer
     * task.  The coordinator coalesces this with an explicit cancellation, so
     * a timeout racing with the prompt's cancel path still tears down exactly
     * once. */
    if (s_net_stop_requested.load(std::memory_order_acquire))
        return;
    s_connect_timeout_pending.store(true, std::memory_order_release);
    if (s_net_worker_wake != NULL)
        (void)xSemaphoreGive(s_net_worker_wake);
}

static void net_worker(void *arg) {
    if (arg != &wifi_context())
        return;
    for (;;) {
        if (s_net_stop_requested.load(std::memory_order_acquire))
            break;
        cyberdeck_net_drain_result item{};
        if (net_lock()) {
            net_session_event session_event{};
            while (s_net_session_event_queue != NULL &&
                   xQueueReceive(s_net_session_event_queue, &session_event, 0) == pdTRUE) {
                switch (session_event) {
                case net_session_event::SESSION_CONNECTING:
                    s_net_coordinator.on_session_connecting();
                    break;
                case net_session_event::SESSION_ONLINE:
                    s_net_coordinator.on_session_online();
                    break;
                case net_session_event::SESSION_SOCKET_ERROR:
                    s_net_coordinator.on_socket_error();
                    break;
                }
            }
            if (s_retry_timer_pending.exchange(false, std::memory_order_acq_rel))
                s_net_coordinator.on_retry_timer_tick(s_wifi_enabled, s_has_cfg, s_connected);
            if (s_scan_timer_pending.exchange(false, std::memory_order_acq_rel))
                s_net_coordinator.on_scan_timer_tick(s_wifi_enabled, s_has_cfg, s_connected);
            if (s_connect_timeout_pending.exchange(false, std::memory_order_acq_rel) && s_manual_connect && !s_has_ip) {
                s_cancel_connect_pending.store(true, std::memory_order_release);
            }
            if (s_cancel_connect_pending.load(std::memory_order_acquire))
                (void)submit_cancel_connect_locked();
            if (s_wifi_disconnect_pending.load(std::memory_order_acquire))
                (void)submit_wifi_disconnect_locked();
            item = s_net_coordinator.drain_pending();
            net_unlock();
        }
        if (s_net_stop_requested.load(std::memory_order_acquire))
            break;
        switch (item.work) {
        case cyberdeck_net_work::TEARDOWN_SSH:
            ssh_client_disconnect();
            break;
        case cyberdeck_net_work::TEARDOWN_WIFI:
            wifi_mgr_disconnect_impl();
            break;
        case cyberdeck_net_work::WIFI_DISCONNECT:
            wifi_mgr_disconnect_impl();
            break;
        case cyberdeck_net_work::RUN_SCAN:
            wifi_mgr_scan(NULL, NULL);
            break;
        case cyberdeck_net_work::RUN_RETRY:
            ESP_LOGI(TAG, "reconectando (backoff %d ms)", s_retry_delay_ms);
            try_connect();
            break;
        case cyberdeck_net_work::CANCEL_CONNECT:
            wifi_mgr_cancel_connection_impl();
            break;
        default:
            vTaskDelay(pdMS_TO_TICKS(10));
            break;
        }
        if (s_net_stop_requested.load(std::memory_order_acquire))
            break;
    }
    /* This is the last operation of the worker.  The stopper may now destroy
     * the queue, mutex and coordinator without racing this task. */
    (void)xSemaphoreGive(s_net_worker_quiesced);
    vTaskDelete(NULL);
}

bool wifi_mgr_is_enabled(void) {
    if (s_scan_mutex == NULL || !scan_state_lock()) {
        return false;
    }
    const bool enabled = s_wifi_enabled;
    scan_state_unlock();
    return enabled;
}

void wifi_mgr_net_session_connecting(void) {
    const net_session_event event = net_session_event::SESSION_CONNECTING;
    if (s_net_session_event_queue == NULL || xQueueSend(s_net_session_event_queue, &event, 0) != pdTRUE) {
        record_net_session_event_drop();
        ESP_LOGW(TAG, "evento de sessao SSH descartado (fila cheia/indisponivel)");
    }
    if (s_net_worker_wake != NULL)
        (void)xSemaphoreGive(s_net_worker_wake);
}

void wifi_mgr_net_session_online(void) {
    const net_session_event event = net_session_event::SESSION_ONLINE;
    if (s_net_session_event_queue == NULL || xQueueSend(s_net_session_event_queue, &event, 0) != pdTRUE) {
        record_net_session_event_drop();
        ESP_LOGW(TAG, "evento de sessao SSH descartado (fila cheia/indisponivel)");
    }
    if (s_net_worker_wake != NULL)
        (void)xSemaphoreGive(s_net_worker_wake);
}

void wifi_mgr_net_session_socket_error(void) {
    const net_session_event event = net_session_event::SESSION_SOCKET_ERROR;
    if (s_net_session_event_queue == NULL || xQueueSend(s_net_session_event_queue, &event, 0) != pdTRUE) {
        record_net_session_event_drop();
        ESP_LOGW(TAG, "evento de sessao SSH descartado (fila cheia/indisponivel)");
    }
    if (s_net_worker_wake != NULL)
        (void)xSemaphoreGive(s_net_worker_wake);
}

esp_err_t wifi_mgr_add_state_callback(wifi_state_cb_t cb, void *ctx) {
    if (cb == NULL)
        return ESP_ERR_INVALID_ARG;
    if (s_state_listener_mutex == NULL) {
        s_state_listener_mutex = xSemaphoreCreateMutex();
        if (s_state_listener_mutex == NULL)
            return ESP_ERR_NO_MEM;
    }
    switch (listeners().add(cb, ctx)) {
    case cyberdeck_wifi_state_listeners::add_result::added:
    case cyberdeck_wifi_state_listeners::add_result::duplicate:
        return ESP_OK;
    case cyberdeck_wifi_state_listeners::add_result::full:
        return ESP_ERR_NO_MEM;
    case cyberdeck_wifi_state_listeners::add_result::invalid:
    default:
        return ESP_ERR_INVALID_ARG;
    }
}

esp_err_t wifi_mgr_remove_state_callback(wifi_state_cb_t cb, void *ctx) {
    switch (listeners().remove_bounded(cb, ctx, UINT32_MAX)) {
    case cyberdeck_wifi_state_listeners::remove_result::removed:
        return ESP_OK;
    case cyberdeck_wifi_state_listeners::remove_result::absent:
        return ESP_ERR_NOT_FOUND;
    case cyberdeck_wifi_state_listeners::remove_result::timeout:
        return ESP_ERR_TIMEOUT;
    case cyberdeck_wifi_state_listeners::remove_result::reentrant:
        return ESP_ERR_INVALID_STATE;
    case cyberdeck_wifi_state_listeners::remove_result::invalid:
    default:
        return ESP_ERR_INVALID_ARG;
    }
}

esp_err_t wifi_mgr_remove_state_callback_bounded(wifi_state_cb_t cb, void *ctx, uint32_t timeout_ms) {
    switch (listeners().remove_bounded(cb, ctx, timeout_ms)) {
    case cyberdeck_wifi_state_listeners::remove_result::removed:
    case cyberdeck_wifi_state_listeners::remove_result::absent:
        return ESP_OK; /* ACK/idempotente */
    case cyberdeck_wifi_state_listeners::remove_result::timeout:
        return ESP_ERR_TIMEOUT;
    case cyberdeck_wifi_state_listeners::remove_result::reentrant:
        return ESP_ERR_INVALID_STATE;
    case cyberdeck_wifi_state_listeners::remove_result::invalid:
    default:
        return ESP_ERR_INVALID_ARG;
    }
}

esp_err_t wifi_mgr_set_state_callback(wifi_state_cb_t cb, void *ctx) {
    return wifi_mgr_add_state_callback(cb, ctx);
}

esp_err_t wifi_mgr_set_enabled(bool enabled) {
    if (s_scan_mutex == NULL) {
        s_scan_mutex = xSemaphoreCreateMutex();
    }
    if (!scan_state_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_wifi_enabled == enabled) {
        scan_state_unlock();
        notify_state();
        return ESP_OK;
    }
    s_wifi_enabled = enabled;
    scan_state_unlock();
    save_nvs_wifi_enabled(enabled);
    ESP_LOGI(TAG, "Wi-Fi %s pelo usuario", enabled ? "HABILITADO" : "DESABILITADO");

    if (!enabled) {
        if (s_retry_timer != NULL)
            xTimerStop(s_retry_timer, 0);
        if (s_scan_timer != NULL) {
            xTimerStop(s_scan_timer, 0);
        }
        s_connected = false;
        s_has_ip = false;
        s_connected_ssid[0] = '\0';
        (void)wifi_mgr_disconnect();
        /* The saved file is the source of truth for a later enable.  Do not
         * retain the active password while Wi-Fi is disabled. */
        wipe_sensitive_state(false);
    } else {
        if (s_scan_timer != NULL) {
            xTimerStart(s_scan_timer, 0);
        }
        s_has_cfg = false;
        s_cfg.ssid[0] = '\0';
        clear_secret(s_cfg.password, sizeof(s_cfg.password));
        if (wifi_storage_mount() == ESP_OK && wifi_storage_load(&s_cfg) == ESP_OK) {
            s_has_cfg = s_cfg.ssid[0] != '\0';
            if (s_has_cfg) {
                ESP_LOGI(TAG, "Auto-reconectando a rede salva: ssid=\"%s\"", s_cfg.ssid);
                try_connect();
            }
        } else {
            wipe_sensitive_state(false);
        }
    }
    notify_state();
    return ESP_OK;
}

esp_err_t wifi_mgr_connect(const char *ssid, const char *password) {
    if (s_portal_predrain.fenced())
        return ESP_ERR_INVALID_STATE;
    if (!s_wifi_enabled) {
        ESP_LOGW(TAG, "Tentativa de conexao ignorada: Wi-Fi desativado");
        return ESP_ERR_INVALID_STATE;
    }
    if (ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(s_cfg.ssid, sizeof(s_cfg.ssid), "%s", ssid);

    /* Se password for NULL ou vazio, verifica se ja esta salvo */
    char saved_pwd[65] = "";
    if ((password == NULL || password[0] == '\0') && wifi_storage_find(ssid, saved_pwd, sizeof(saved_pwd))) {
        clear_secret(s_cfg.password, sizeof(s_cfg.password));
        snprintf(s_cfg.password, sizeof(s_cfg.password), "%s", saved_pwd);
    } else {
        clear_secret(s_cfg.password, sizeof(s_cfg.password));
        snprintf(s_cfg.password, sizeof(s_cfg.password), "%s", password != NULL ? password : "");
    }
    clear_secret(saved_pwd, sizeof(saved_pwd));
    s_has_cfg = true;
    s_connection_token.fetch_add(1, std::memory_order_acq_rel);

    if (s_retry_timer != NULL)
        xTimerStop(s_retry_timer, 0);
    s_manual_connect = true;
    if (s_connect_timeout_timer != NULL) {
        xTimerChangePeriod(s_connect_timeout_timer, pdMS_TO_TICKS(CONNECT_TIMEOUT_MS), 0);
        xTimerStart(s_connect_timeout_timer, 0);
    }
    try_connect();
    return ESP_OK;
}

esp_err_t wifi_mgr_disconnect(void) {
    /* Credentials and queued persistence work belong to the connection being
     * disconnected, not to the asynchronous driver call.  Drop them before
     * handing the heavy disconnect operation to net_worker. */
    wipe_sensitive_state(false);
    s_wifi_disconnect_pending.store(true, std::memory_order_release);
    bool accepted = false;
    if (net_lock()) {
        /* This is a user-level disconnect, not destruction of the shared
         * coordinator.  The worker still owns the heavy IDF call, while the
         * coordinator remains usable for a later scan/reconnect. */
        accepted = submit_wifi_disconnect_locked();
        net_unlock();
    }
    return accepted ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t wifi_mgr_cancel_connection(void) {
    s_cancel_connect_pending.store(true, std::memory_order_release);
    bool accepted = false;
    if (net_lock()) {
        accepted = submit_cancel_connect_locked();
        net_unlock();
    }
    return accepted ? ESP_OK : ESP_ERR_TIMEOUT;
}

uint64_t wifi_mgr_connection_token(void) {
    return s_connection_token.load(std::memory_order_acquire);
}

esp_err_t wifi_mgr_forget(const char *ssid) {
    if (ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    if (wifi_storage_mount() == ESP_OK) {
        wifi_storage_remove(ssid);
        ESP_LOGI(TAG, "rede esquecida do SD: ssid=\"%s\"", ssid);
    }

    /* Se a rede esquecida for a conectada ou a configurada atual, desconecta */
    if (strcmp(s_connected_ssid, ssid) == 0 || strcmp(s_cfg.ssid, ssid) == 0) {
        wifi_mgr_disconnect();
    }
    return ESP_OK;
}

static esp_err_t wifi_mgr_scan_impl(wifi_scan_cb_t cb, void *ctx, const wifi_scan_config_t *scan_config) {
    if (s_scan_mutex == NULL) {
        s_scan_mutex = xSemaphoreCreateMutex();
    }
    if (!scan_state_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    if (!s_wifi_enabled) {
        scan_state_unlock();
        ESP_LOGW(TAG, "Tentativa de scan ignorada: Wi-Fi desativado");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_scan_in_progress || s_scan_cb != NULL || s_scan_callback_active) {
        scan_state_unlock();
        /* IDF 5.5.5 reports an operation that is not currently legal with
         * the available INVALID_STATE error. */
        return ESP_ERR_INVALID_STATE;
    }
    s_scan_in_progress = true;
    s_scan_cb = cb;
    s_scan_cb_ctx = ctx;
    s_scan_callback_pending = false;
    s_pending_scan_generation = s_scan_generation;
    s_pending_scan_cb = NULL;
    s_pending_scan_cb_ctx = NULL;
    esp_err_t err = esp_wifi_scan_start(scan_config, false);
    if (err != ESP_OK) {
        s_scan_cb = NULL;
        s_scan_cb_ctx = NULL;
        s_scan_in_progress = false;
    }
    scan_state_unlock();
    return err;
}

esp_err_t wifi_mgr_scan(wifi_scan_cb_t cb, void *ctx) {
    return wifi_mgr_scan_impl(cb, ctx, NULL);
}

esp_err_t wifi_mgr_scan_passive(wifi_scan_cb_t cb, void *ctx) {
    wifi_scan_config_t survey_config{};
    survey_config.scan_type = WIFI_SCAN_TYPE_PASSIVE;
    survey_config.scan_time.passive = WIFI_PASSIVE_SCAN_DEFAULT_TIME;
    survey_config.show_hidden = true;
    return wifi_mgr_scan_impl(cb, ctx, &survey_config);
}

bool wifi_mgr_cancel_scan(wifi_scan_cb_t cb, void *ctx) {
    if (s_scan_mutex == NULL || xSemaphoreTake(s_scan_mutex, portMAX_DELAY) != pdTRUE) {
        return false;
    }

    bool callback_owned = false;
    if (s_scan_callback_active && s_active_scan_cb == cb && s_active_scan_cb_ctx == ctx) {
        /* The worker already detached the callback.  It owns ctx until the
         * callback returns, so the caller must not delete it.  The generation
         * invalidation makes the eventual queued result stale. */
        callback_owned = true;
        ++s_scan_generation;
    } else if (s_scan_callback_pending && s_pending_scan_cb == cb && s_pending_scan_cb_ctx == ctx) {
        ++s_scan_generation;
        s_scan_callback_pending = false;
        s_pending_scan_cb = NULL;
        s_pending_scan_cb_ctx = NULL;
    } else if (s_scan_in_progress && s_scan_cb == cb && s_scan_cb_ctx == ctx) {
        ++s_scan_generation;
        s_scan_cb = NULL;
        s_scan_cb_ctx = NULL;
        s_scan_in_progress = false;
    }
    scan_state_unlock();

    if (!callback_owned) {
        /* The completion event may still arrive, but it now has no callback
         * or context to dispatch. */
        esp_wifi_scan_stop();
    }
    return callback_owned;
}

esp_err_t wifi_mgr_get_status(wifi_status_t *status) {
    if (status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(status, 0, sizeof(*status));
    status->connected = s_connected;
    status->has_ip = s_has_ip;
    status->connection_token = s_connection_token.load(std::memory_order_acquire);
    snprintf(status->ssid, sizeof(status->ssid), "%s", s_connected_ssid);
    if (s_has_ip) {
        esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (netif != NULL) {
            esp_netif_ip_info_t ip;
            if (esp_netif_get_ip_info(netif, &ip) == ESP_OK) {
                snprintf(status->ip, sizeof(status->ip), IPSTR, IP2STR(&ip.ip));
            }
        }
    }
    if (status->ip[0] == '\0') {
        snprintf(status->ip, sizeof(status->ip), "-");
    }
    return ESP_OK;
}

esp_err_t wifi_mgr_quiesce_sd_for_portal(unsigned timeout_ms) {
    if (timeout_ms == 0 || timeout_ms > 60'000)
        return ESP_ERR_INVALID_ARG;
    const TickType_t started = xTaskGetTickCount();
    const TickType_t budget = pdMS_TO_TICKS(timeout_ms);
    if (s_lifecycle != cyberdeck_wifi_lifecycle::phase::running || !s_started)
        return ESP_ERR_INVALID_STATE;
    if (s_wifi_event_mutex == NULL)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_wifi_event_mutex, pdMS_TO_TICKS(timeout_ms)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    /* Publish the fence under the same event lock used by the producers; the
     * first call records the epoch baseline.  The fence and the freeze are
     * sticky: no later call may reset the freeze while the SD gate is OPEN. */
    const bool repeated = !s_portal_predrain.begin(s_network_epoch.load(std::memory_order_acquire));
    xSemaphoreGive(s_wifi_event_mutex);

    if (repeated) {
        /* One-shot reentry: clean only with the same epoch and no pending; any
         * change, pending work or an already-timeout handoff is an error.  It
         * never clears the freeze and never waits. */
        const TickType_t elapsed = xTaskGetTickCount() - started;
        if (elapsed >= budget ||
            xSemaphoreTake(s_wifi_event_mutex, budget - elapsed) != pdTRUE)
            return ESP_ERR_TIMEOUT;
        const auto decision = s_portal_predrain.observe({
            s_connected.load(std::memory_order_acquire),
            s_has_ip.load(std::memory_order_acquire),
            s_network_epoch.load(std::memory_order_acquire),
            s_wifi_persistence_coordinator.producer_pending(),
            s_wifi_persistence_coordinator.persist_pending(),
            s_wifi_persistence_coordinator.retry_pending(),
            s_wifi_persistence.pending() != 0 || s_wifi_dispatch.pending() != 0,
            s_persist_retry_armed.load(std::memory_order_acquire),
        });
        xSemaphoreGive(s_wifi_event_mutex);
        if (decision == cyberdeck_wifi_test::portal_handoff::network_changed) {
            return ESP_ERR_INVALID_STATE;
        }
        return decision == cyberdeck_wifi_test::portal_handoff::clean ? ESP_OK : ESP_ERR_INVALID_STATE;
    }

    for (;;) {
        if (s_wifi_event_mutex == NULL)
            return ESP_ERR_INVALID_STATE;
        cyberdeck_wifi_test::portal_handoff decision = cyberdeck_wifi_test::portal_handoff::draining;
        const TickType_t elapsed = xTaskGetTickCount() - started;
        if (elapsed >= budget ||
            xSemaphoreTake(s_wifi_event_mutex, budget - elapsed) != pdTRUE)
            return ESP_ERR_TIMEOUT;
        /* Holding the event mutex proves no producer/persist write is active:
         * both pumps run only under it. */
        decision = s_portal_predrain.observe({
            s_connected.load(std::memory_order_acquire),
            s_has_ip.load(std::memory_order_acquire),
            s_network_epoch.load(std::memory_order_acquire),
            s_wifi_persistence_coordinator.producer_pending(),
            s_wifi_persistence_coordinator.persist_pending(),
            s_wifi_persistence_coordinator.retry_pending(),
            s_wifi_persistence.pending() != 0 || s_wifi_dispatch.pending() != 0,
            s_persist_retry_armed.load(std::memory_order_acquire),
        });
        /* Predrain: the existing worker drains producer/persist/retry to ACK
         * while the SD gate is still OPEN.  Once clean, freeze only the
         * persistence pumps; the network/scan/notify loop keeps running. */
        xSemaphoreGive(s_wifi_event_mutex);

        if (decision == cyberdeck_wifi_test::portal_handoff::network_changed) {
            return ESP_ERR_INVALID_STATE;
        }
        if (decision == cyberdeck_wifi_test::portal_handoff::clean)
            return ESP_OK;
        if (cyberdeck_wifi_test::portal_predrain_deadline_expired(
                started, xTaskGetTickCount(), budget))
            return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

bool wifi_mgr_portal_sd_fenced(void) {
    return s_portal_predrain.fenced();
}

esp_err_t wifi_mgr_resume_sd_after_portal(unsigned timeout_ms) {
    if (timeout_ms == 0 || timeout_ms > 60'000 || cyberdeck_sd_io::global_fenced() ||
        s_wifi_event_mutex == NULL || s_lifecycle != cyberdeck_wifi_lifecycle::phase::running || !s_started)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_wifi_event_mutex, pdMS_TO_TICKS(timeout_ms)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    const bool resumed = s_portal_predrain.resume_after_portal(!cyberdeck_sd_io::global_fenced());
    xSemaphoreGive(s_wifi_event_mutex);
    return resumed ? ESP_OK : ESP_ERR_INVALID_STATE;
}

bool wifi_mgr_portal_sd_writes_closed(void) {
    return !s_portal_predrain.pumps_allowed();
}

bool wifi_mgr_portal_external_sd_writes_blocked(void) {
    /* B1 has no per-caller exception: after the global gate closes, every
     * wifi_storage lease is denied by the SD coordinator. */
    return cyberdeck_sd_io::global_fenced();
}

bool wifi_mgr_portal_network_changed(void) {
    return s_portal_predrain.network_changed();
}

namespace {

/* Portas ESP do runner do stop.  A ORQUESTRACAO vive em
 * `cyberdeck_wifi_stop_runner`; aqui existem apenas efeitos tipados.
 *
 * Allowlist EXPLICITA de erros benignos (A3), so quando o recurso
 * correspondente comprovadamente nao estava ativo/registrado:
 *  - esp_wifi_stop: ESP_ERR_WIFI_NOT_STARTED / ESP_ERR_WIFI_NOT_INIT
 *  - esp_wifi_deinit: ESP_ERR_WIFI_NOT_INIT
 *  - esp_event_handler_unregister: ESP_ERR_NOT_FOUND (handler ausente)
 *  - esp_event_loop_delete_default: ESP_ERR_INVALID_STATE (loop nao criado)
 * Qualquer outro codigo e `error`: o runner retem tudo e falha fechado. */
std::uint32_t stop_remaining_ms() {
    return wifi_context().stop_lifecycle.remaining_ms(static_cast<std::uint64_t>(esp_timer_get_time()));
}

cyberdeck_wifi_runner::ports make_stop_ports() {
    using namespace cyberdeck_wifi_runner;
    ports p{};
    p.context = nullptr;
    /* Dono unico: mesma flag `lifecycle_busy` usada por start/rollback. */
    p.try_enter = [](void *) -> bool {
        return !wifi_context().lifecycle_busy.exchange(true, std::memory_order_acq_rel);
    };
    p.leave = [](void *) { wifi_context().lifecycle_busy.store(false, std::memory_order_release); };
    p.now_us = [](void *) -> std::uint64_t { return static_cast<std::uint64_t>(esp_timer_get_time()); };
    /* Invalidação idempotente (executada no caminho inicial E no retry): um
     * rollback de start que falhou no join deixa handlers/timers vivos, e o
     * teardown do retry não pode destruir o event loop com handlers ativos. */
    p.invalidate = [](void *) {
        s_started = false;
        s_wifi_event_stop_requested.store(true, std::memory_order_release);
        s_net_stop_requested.store(true, std::memory_order_release);
        s_retry_timer_pending.store(false, std::memory_order_release);
        s_scan_timer_pending.store(false, std::memory_order_release);
        s_connect_timeout_pending.store(false, std::memory_order_release);
        s_connection_token.fetch_add(1, std::memory_order_acq_rel);
        s_scan_done_pending.store(false, std::memory_order_release);
        s_ui_notify_pending.store(false, std::memory_order_release);
    };
    p.scan_lock = [](void *, std::uint32_t timeout_ms) -> lock_result {
        return scan_state_lock(pdMS_TO_TICKS(timeout_ms)) ? lock_result::acquired : lock_result::retained;
    };
    /* Libera o lock de estado de scan: o runner chama UMA vez por take bem
     * sucedido (B-W1), antes de qualquer delete de mutex/teardown. */
    p.scan_unlock = [](void *) { scan_state_unlock(); };
    p.invalidate_scan_state = [](void *) {
        ++s_scan_generation;
        s_scan_in_progress = false;
        s_scan_callback_pending = false;
        s_pending_scan_cb = NULL;
        s_pending_scan_cb_ctx = NULL;
        s_scan_cb = NULL;
        s_scan_cb_ctx = NULL;
    };
    p.stop_timers = [](void *) {
        if (s_scan_timer != NULL)
            (void)xTimerStop(s_scan_timer, 0);
        if (s_retry_timer != NULL)
            (void)xTimerStop(s_retry_timer, 0);
        if (s_connect_timeout_timer != NULL)
            (void)xTimerStop(s_connect_timeout_timer, 0);
    };
    p.scan_stop = [](void *) { (void)esp_wifi_scan_stop(); };
    p.unregister_handlers = [](void *) -> step {
        const bool any_registered =
            s_got_ip_handler_registered || s_lost_ip_handler_registered || s_wifi_handler_registered;
        step result = step::confirmed;
        if (s_got_ip_handler_registered) {
            const esp_err_t err = esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_event_handler);
            if (err == ESP_OK || err == ESP_ERR_NOT_FOUND)
                s_got_ip_handler_registered = false;
            else
                result = step::error;
        }
        if (s_lost_ip_handler_registered) {
            const esp_err_t err = esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_LOST_IP, ip_event_handler);
            if (err == ESP_OK || err == ESP_ERR_NOT_FOUND)
                s_lost_ip_handler_registered = false;
            else
                result = step::error;
        }
        if (s_wifi_handler_registered) {
            const esp_err_t err = esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler);
            if (err == ESP_OK || err == ESP_ERR_NOT_FOUND)
                s_wifi_handler_registered = false;
            else
                result = step::error;
        }
        if (result != step::error && !any_registered)
            return step::benign_absent; /* comprovadamente ausentes */
        return result;
    };
    p.join_event = [](void *, std::uint32_t timeout_ms) -> join_result {
        if (s_wifi_event_worker_wake != NULL)
            (void)xSemaphoreGive(s_wifi_event_worker_wake);
        return join_worker(s_wifi_event_worker, s_wifi_event_worker_quiesced, s_wifi_event_worker_wake,
                           pdMS_TO_TICKS(timeout_ms))
                   ? join_result::joined
                   : join_result::retained;
    };
    p.join_net = [](void *, std::uint32_t timeout_ms) -> join_result {
        if (s_net_worker_wake != NULL)
            (void)xSemaphoreGive(s_net_worker_wake);
        return join_worker(s_net_worker, s_net_worker_quiesced, s_net_worker_wake, pdMS_TO_TICKS(timeout_ms))
                   ? join_result::joined
                   : join_result::retained;
    };
    p.quiesce_listeners = [](void *, std::uint32_t timeout_ms) -> quiesce_result {
        switch (listeners().quiesce_dispatch(timeout_ms)) {
        case cyberdeck_wifi_state_listeners::quiesce_result::ack:
            return quiesce_result::acked;
        case cyberdeck_wifi_state_listeners::quiesce_result::timeout:
            return quiesce_result::timeout;
        case cyberdeck_wifi_state_listeners::quiesce_result::invalid_state:
            return quiesce_result::invalid;
        }
        return quiesce_result::invalid;
    };
    p.wipe_sensitive = [](void *) -> wipe_result {
        if (cyberdeck_sd_io::global_fenced() &&
            (s_wifi_dispatch.pending() != 0 || s_wifi_persistence.pending() != 0 ||
             s_wifi_persistence_coordinator.producer_pending() || s_wifi_persistence_coordinator.persist_pending() ||
             s_wifi_persistence_coordinator.retry_pending())) {
            cyberdeck_sd_io::record_global_persistence_failure();
        }
        switch (wipe_sensitive_state_bounded(stop_remaining_ms())) {
        case wipe_outcome::done:
            return wipe_result::done;
        case wipe_outcome::not_created:
            return wipe_result::not_created;
        case wipe_outcome::retained:
        default:
            return wipe_result::retained;
        }
    };
    p.stop_radio = [](void *) -> step {
        if (!s_radio_enabled)
            return step::benign_absent;
        const esp_err_t err = esp_wifi_stop();
        if (err == ESP_OK)
            return step::confirmed;
        if (err == ESP_ERR_WIFI_NOT_STARTED || err == ESP_ERR_WIFI_NOT_INIT)
            return step::confirmed; /* allowlist: driver comprovadamente parado */
        return step::error;
    };
    p.deinit_radio = [](void *) -> step {
        if (!s_wifi_initialized)
            return step::benign_absent;
        const esp_err_t err = esp_wifi_deinit();
        if (err == ESP_OK) {
            s_wifi_initialized = false;
            return step::confirmed;
        }
        if (err == ESP_ERR_WIFI_NOT_INIT) {
            s_wifi_initialized = false;
            return step::confirmed; /* allowlist */
        }
        return step::error;
    };
    p.destroy_netif = [](void *) -> step {
        if (s_sta_netif == NULL) {
            s_netif_initialized = false;
            return step::benign_absent; /* comprovadamente nao existia */
        }
        /* `esp_netif_destroy` retorna void nesta IDF: nao ha codigo para
         * observar/allowlist.  Com handle nao nulo a chamada e a propria
         * confirmacao (mesma limitacao declarada do B5). */
        esp_netif_destroy(s_sta_netif);
        s_sta_netif = NULL;
        s_netif_initialized = false;
        return step::confirmed;
    };
    p.delete_event_loop = [](void *) -> step {
        if (!s_event_loop_created)
            return step::benign_absent;
        const esp_err_t err = esp_event_loop_delete_default();
        if (err == ESP_OK) {
            s_event_loop_created = false;
            return step::confirmed;
        }
        if (err == ESP_ERR_INVALID_STATE) {
            s_event_loop_created = false;
            return step::confirmed; /* allowlist: loop nao criado */
        }
        return step::error;
    };
    p.disable_radio_power = [](void *) -> step {
        if (!s_radio_enabled) {
            s_radio_enabled = false;
            return step::benign_absent;
        }
        const esp_err_t err = bsp_feature_enable(BSP_FEATURE_WIFI, false);
        if (err != ESP_OK)
            return step::error;
        s_radio_enabled = false;
        return step::confirmed;
    };
    p.delete_timers = [](void *, std::uint32_t) -> timers_result {
        /* A2/B-W2: cada handle le o saldo do MOMENTO (nunca um `ticks` unico
         * reutilizado, que permitiria ate 3x o saldo).  Saldo zerado =>
         * retained, sem espera e sem liberar o handle. */
        if (s_scan_timer != NULL) {
            const std::uint32_t left = stop_remaining_ms();
            const TickType_t ticks = left == 0 ? 0 : pdMS_TO_TICKS(left);
            if (ticks == 0 || xTimerDelete(s_scan_timer, ticks) != pdPASS)
                return timers_result::retained;
            s_scan_timer = NULL;
        }
        if (s_retry_timer != NULL) {
            const std::uint32_t left = stop_remaining_ms();
            const TickType_t ticks = left == 0 ? 0 : pdMS_TO_TICKS(left);
            if (ticks == 0 || xTimerDelete(s_retry_timer, ticks) != pdPASS)
                return timers_result::retained;
            s_retry_timer = NULL;
        }
        if (s_connect_timeout_timer != NULL) {
            const std::uint32_t left = stop_remaining_ms();
            const TickType_t ticks = left == 0 ? 0 : pdMS_TO_TICKS(left);
            if (ticks == 0 || xTimerDelete(s_connect_timeout_timer, ticks) != pdPASS)
                return timers_result::retained;
            s_connect_timeout_timer = NULL;
        }
        return timers_result::deleted;
    };
    p.release_queue_and_mutexes = [](void *) {
        if (s_net_session_event_queue != NULL) {
            vQueueDelete(s_net_session_event_queue);
            s_net_session_event_queue = NULL;
        }
        /* W-retry: a fila coalescida e lida pela task de UI (nao joinavel
         * aqui); seu lifetime nao e provavel, entao ela e RETIDA e o start
         * descarta o snapshot antigo antes de reabrir a admissao. */
        if (s_wifi_event_mutex != NULL) {
            vSemaphoreDelete(s_wifi_event_mutex);
            s_wifi_event_mutex = NULL;
        }
        if (s_wifi_event_worker_wake != NULL) {
            vSemaphoreDelete(s_wifi_event_worker_wake);
            s_wifi_event_worker_wake = NULL;
        }
        if (s_wifi_event_worker_quiesced != NULL) {
            vSemaphoreDelete(s_wifi_event_worker_quiesced);
            s_wifi_event_worker_quiesced = NULL;
        }
        if (s_net_worker_wake != NULL) {
            vSemaphoreDelete(s_net_worker_wake);
            s_net_worker_wake = NULL;
        }
        if (s_net_worker_quiesced != NULL) {
            vSemaphoreDelete(s_net_worker_quiesced);
            s_net_worker_quiesced = NULL;
        }
        if (s_net_mutex != NULL) {
            vSemaphoreDelete(s_net_mutex);
            s_net_mutex = NULL;
        }
        if (s_scan_mutex != NULL) {
            vSemaphoreDelete(s_scan_mutex);
            s_scan_mutex = NULL;
        }
    };
    p.teardown_coordinators = [](void *) {
        /* W-retry: o mutex do registry e RETIDO (os hooks do registry apontam
         * para ele e os 4 slots sobrevivem ao stop). */
        s_wifi_persistence_coordinator.teardown();
        s_net_coordinator.reset();
        s_wifi_event_stop_requested.store(false, std::memory_order_release);
        s_net_stop_requested.store(false, std::memory_order_release);
        s_retry_timer_pending.store(false, std::memory_order_release);
        s_scan_timer_pending.store(false, std::memory_order_release);
        s_connect_timeout_pending.store(false, std::memory_order_release);
        s_wifi_event_worker_quarantined = false;
        s_started = false;
    };
    return p;
}

} // namespace

esp_err_t wifi_mgr_stop(uint32_t timeout_ms) {
    /* Slice W-runner 1: `wifi_mgr_stop` so monta as portas UMA vez e chama o
     * runner UMA vez; a orquestracao (seam + joins + quiesce + wipe + teardown
     * + delete bounded) vive em `cyberdeck_wifi_stop_runner`. */
    const cyberdeck_wifi_runner::outcome result =
        cyberdeck_wifi_runner::run(wifi_context().stop_lifecycle, make_stop_ports(), timeout_ms);
    switch (result) {
    case cyberdeck_wifi_runner::outcome::stopped:
    case cyberdeck_wifi_runner::outcome::already_stopped:
        return ESP_OK;
    case cyberdeck_wifi_runner::outcome::timeout:
        ESP_LOGE(TAG, "stop Wi-Fi excedeu o limite; recursos retidos (fase pendente para retry)");
        return ESP_ERR_TIMEOUT;
    case cyberdeck_wifi_runner::outcome::invalid_state:
    default:
        ESP_LOGE(TAG, "stop Wi-Fi: estado/teardown nao confirmado; recursos retidos");
        return ESP_ERR_INVALID_STATE;
    }
}

namespace {

/* Portas ESP do runner do START/ROLLBACK (slice 2).  A ORQUESTRACAO vive em
 * `cyberdeck_wifi_start_runner`; aqui existem apenas efeitos tipados.
 *
 * As portas de ROLLBACK sao as MESMAS do stop (`make_stop_ports`): joins
 * bounded, wipe com mutex bounded pelo saldo, delete de timers por handle,
 * teardown observado com allowlist explicita, release de fila/mutexes e
 * teardown dos coordenadores.  Nao ha segunda implementacao de teardown.
 *
 * `hosted_prepare` cobra o settle do rail do SALDO antes de chamar o prepare
 * (P-S2-2); as APIs `esp_hosted_*`/`esp_wifi_*` continuam na limitacao
 * declarada B5-analoga, sem deadline/ACK verificavel. */
cyberdeck_wifi_runner::start_ports make_start_ports() {
    using namespace cyberdeck_wifi_runner;
    start_ports p{};
    const ports shared = make_stop_ports(); /* teardown/joins/wipe/timers unicos */
    p.context = nullptr;
    p.try_enter = shared.try_enter;
    p.leave = shared.leave;
    p.now_us = shared.now_us;
    p.invalidate = shared.invalidate;
    p.join_event = shared.join_event;
    p.join_net = shared.join_net;
    p.wipe_sensitive = shared.wipe_sensitive;
    p.delete_timers = shared.delete_timers;
    p.unregister_handlers = shared.unregister_handlers;
    p.stop_radio = shared.stop_radio;
    p.deinit_radio = shared.deinit_radio;
    p.destroy_netif = shared.destroy_netif;
    p.delete_event_loop = shared.delete_event_loop;
    p.disable_radio_power = shared.disable_radio_power;
    p.release_queue_and_mutexes = shared.release_queue_and_mutexes;
    p.teardown_coordinators = shared.teardown_coordinators;

    /* Recusa ANTES de criar: handles vivos/quarentena de worker nao sao um
     * start limpo (o rollback drena o que restou do ciclo anterior). */
    p.startable = [](void *) -> bool {
        return !s_wifi_event_worker_quarantined && s_wifi_event_worker == NULL && s_net_worker == NULL;
    };
    p.reset_signals = [](void *) {
        s_wifi_event_stop_requested.store(false, std::memory_order_release);
        s_net_stop_requested.store(false, std::memory_order_release);
        s_retry_timer_pending.store(false, std::memory_order_release);
        s_scan_timer_pending.store(false, std::memory_order_release);
        s_connect_timeout_pending.store(false, std::memory_order_release);
    };
    p.create_primitives = [](void *) -> create_result {
        if (s_scan_mutex == NULL)
            s_scan_mutex = xSemaphoreCreateMutex();
        if (s_net_mutex == NULL)
            s_net_mutex = xSemaphoreCreateMutex();
        if (s_scan_mutex == NULL || s_net_mutex == NULL)
            return create_result::error;
        if (s_wifi_event_mutex == NULL)
            s_wifi_event_mutex = xSemaphoreCreateMutex();
        if (s_wifi_event_mutex == NULL)
            return create_result::error;
        if (s_wifi_event_worker_wake == NULL)
            s_wifi_event_worker_wake = xSemaphoreCreateBinary();
        if (s_wifi_event_worker_quiesced == NULL)
            s_wifi_event_worker_quiesced = xSemaphoreCreateBinary();
        if (s_net_worker_wake == NULL)
            s_net_worker_wake = xSemaphoreCreateBinary();
        if (s_net_worker_quiesced == NULL)
            s_net_worker_quiesced = xSemaphoreCreateBinary();
        if (s_wifi_event_worker_wake == NULL || s_wifi_event_worker_quiesced == NULL || s_net_worker_wake == NULL ||
            s_net_worker_quiesced == NULL)
            return create_result::error;
        return create_result::created;
    };
    p.create_queues = [](void *) -> create_result {
        if (s_state_callback_queue == NULL) {
            s_state_callback_queue = xQueueCreate(1, sizeof(wifi_callback_update));
            if (s_state_callback_queue == NULL)
                return create_result::error;
        }
        if (s_net_session_event_queue == NULL) {
            s_net_session_event_queue = xQueueCreate(NET_SESSION_EVENT_QUEUE_LENGTH, sizeof(net_session_event));
            if (s_net_session_event_queue == NULL)
                return create_result::error;
        }
        return create_result::created;
    };
    p.init_coordinator = [](void *) -> init_result {
        if (!s_wifi_persistence_coordinator.initialize())
            return init_result::error;
        if (net_lock()) {
            s_net_coordinator.set_notify(net_notice_sink, NULL);
            net_unlock();
        }
        return init_result::ok;
    };
    p.prepare_state = [](void *) {
        load_nvs_wifi_enabled();
        s_connected = false;
        s_has_ip = false;
        s_connected_ssid[0] = '\0';
        s_network_epoch.fetch_add(1, std::memory_order_acq_rel);
    };
    p.hosted_prepare = [](void *, std::uint32_t budget_ms) -> hosted_result {
        if (s_hosted_transport_ready)
            return hosted_result::ready; /* boot ja preparou: sem espera */
        /* Settle fisico e espera CONTROLADA do codigo: sem saldo para ele a
         * falha e fechada ANTES da espera (nunca encurtar o settle). */
        if (budget_ms < kWifiHostedRailSettleMs)
            return hosted_result::timeout;
        const esp_err_t result = wifi_mgr_hosted_transport_prepare_bounded(budget_ms);
        if (result == ESP_ERR_TIMEOUT)
            return hosted_result::timeout;
        return result == ESP_OK ? hosted_result::ready : hosted_result::error;
    };
    p.load_config = [](void *) -> load_result {
        /* Mount/load falho nao aborta o start (comportamento legado): limpa o
         * segredo parcial/antigo e segue sem config. */
        if (wifi_storage_mount() == ESP_OK && wifi_storage_load(&s_cfg) == ESP_OK) {
            s_has_cfg = s_cfg.ssid[0] != '\0';
            if (s_has_cfg) {
                ESP_LOGI(TAG, "config carregada: ssid=\"%s\"", s_cfg.ssid);
            }
            return load_result::loaded;
        }
        wipe_sensitive_state(false);
        return load_result::none;
    };
    p.init_netif_stack = [](void *) -> init_result {
        return esp_netif_init() == ESP_OK ? init_result::ok : init_result::error;
    };
    p.create_event_loop = [](void *) -> init_result {
        if (esp_event_loop_create_default() != ESP_OK)
            return init_result::error;
        s_event_loop_created = true;
        return init_result::ok;
    };
    p.create_netif = [](void *) -> init_result {
        s_sta_netif = esp_netif_create_default_wifi_sta();
        return s_sta_netif != NULL ? init_result::ok : init_result::error;
    };
    p.wifi_init = [](void *) -> init_result {
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        const int64_t wifi_stage_started_us = esp_timer_get_time();
        ESP_LOGI(TAG, "HOSTED_DIAG wifi stage=esp_wifi_init begin t_us=%lld",
                 static_cast<long long>(wifi_stage_started_us));
        const esp_err_t err = esp_wifi_init(&cfg);
        ESP_LOGI(TAG, "HOSTED_DIAG wifi stage=esp_wifi_init end result=%s duration_ms=%lld t_us=%lld",
                 esp_err_to_name(err), static_cast<long long>((esp_timer_get_time() - wifi_stage_started_us) / 1000),
                 static_cast<long long>(esp_timer_get_time()));
        if (err != ESP_OK)
            return init_result::error;
        s_wifi_initialized = true;
        return init_result::ok;
    };
    p.set_mode = [](void *) -> init_result {
        return esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK ? init_result::ok : init_result::error;
    };
    p.register_handlers = [](void *) -> init_result {
        if (esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, &wifi_context()) != ESP_OK) {
            ESP_LOGE(TAG, "registro WIFI_EVENT falhou");
            return init_result::error;
        }
        s_wifi_handler_registered = true;
        if (esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_event_handler, &wifi_context()) != ESP_OK) {
            ESP_LOGE(TAG, "registro IP_EVENT GOT_IP falhou");
            return init_result::error;
        }
        s_got_ip_handler_registered = true;
        if (esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, ip_event_handler, &wifi_context()) != ESP_OK) {
            ESP_LOGE(TAG, "registro IP_EVENT LOST_IP falhou");
            return init_result::error;
        }
        s_lost_ip_handler_registered = true;
        return init_result::ok;
    };
    p.create_timers = [](void *) -> create_result {
        /* STA_START pode agendar conexao/scan imediatamente: todos os timers
         * existem antes do radio.  Handles criados ficam para o delete bounded
         * do rollback (nenhum portMAX_DELAY no caminho de start). */
        s_scan_timer = xTimerCreate("wifi_scan", pdMS_TO_TICKS(SCAN_PERIOD_MS), pdTRUE, &wifi_context(), scan_timer_cb);
        s_retry_timer =
            xTimerCreate("wifi_retry", pdMS_TO_TICKS(CONNECT_RETRY_BASE_MS), pdFALSE, &wifi_context(), retry_timer_cb);
        s_connect_timeout_timer = xTimerCreate("wifi_connect_timeout", pdMS_TO_TICKS(CONNECT_TIMEOUT_MS), pdFALSE,
                                               &wifi_context(), connect_timeout_timer_cb);
        return s_scan_timer != NULL && s_retry_timer != NULL && s_connect_timeout_timer != NULL ? create_result::created
                                                                                                : create_result::error;
    };
    p.create_event_worker = [](void *) -> worker_result {
        if (s_wifi_event_worker != NULL)
            return worker_result::exists;
        if (xTaskCreate(wifi_event_worker, "wifi_evt_worker", 4096, &wifi_context(), 5, &s_wifi_event_worker) !=
            pdPASS) {
            s_wifi_event_worker = NULL;
            return worker_result::error;
        }
        return worker_result::created;
    };
    p.start_radio = [](void *) -> init_result {
        const int64_t wifi_stage_started_us = esp_timer_get_time();
        ESP_LOGI(TAG, "HOSTED_DIAG wifi stage=esp_wifi_start begin t_us=%lld",
                 static_cast<long long>(wifi_stage_started_us));
        const esp_err_t err = esp_wifi_start();
        ESP_LOGI(TAG, "HOSTED_DIAG wifi stage=esp_wifi_start end result=%s duration_ms=%lld t_us=%lld",
                 esp_err_to_name(err), static_cast<long long>((esp_timer_get_time() - wifi_stage_started_us) / 1000),
                 static_cast<long long>(esp_timer_get_time()));
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_start failed");
            return init_result::error;
        }
        return init_result::ok;
    };
    p.start_scan_timer = [](void *) -> init_result {
        if (!s_wifi_enabled)
            return init_result::ok; /* desabilitado: timer nao inicia (legado) */
        if (s_scan_timer == NULL)
            return init_result::error;
        return xTimerStart(s_scan_timer, 0) == pdPASS ? init_result::ok : init_result::error;
    };
    p.create_net_worker = [](void *) -> worker_result {
        if (s_net_worker != NULL)
            return worker_result::exists;
        if (xTaskCreate(net_worker, "net_worker", 4096, &wifi_context(), 5, &s_net_worker) != pdPASS) {
            s_net_worker = NULL;
            return worker_result::error;
        }
        return worker_result::created;
    };
    p.mark_started = [](void *) { s_started = true; };
    p.discard_snapshot = [](void *) -> discard_result {
        if (s_state_callback_queue == NULL)
            return discard_result::not_created; /* nada stale para descartar */
        return xQueueReset(s_state_callback_queue) == pdPASS ? discard_result::done : discard_result::error;
    };
    p.resume_admission = [](void *) -> resume_result {
        /* Primeiro start (nunca quiesced): a admissao ja esta aberta.  Pos-stop
         * (quiesced): `resume_dispatch` precisa ACK; false => blocked. */
        if (!listeners().dispatch_quiesced())
            return resume_result::already_open;
        return listeners().resume_dispatch() ? resume_result::resumed : resume_result::blocked;
    };
    p.publish_state = [](void *) { notify_state(); };
    p.clear_start_state = [](void *) {
        /* Nunca antes dos joins: limpa scan/cfg/conexao/flags do ciclo falho. */
        s_scan_in_progress = false;
        s_scan_cb = NULL;
        s_scan_cb_ctx = NULL;
        s_scan_callback_pending = false;
        s_pending_scan_cb = NULL;
        s_pending_scan_cb_ctx = NULL;
        s_scan_callback_active = false;
        s_active_scan_cb = NULL;
        s_active_scan_cb_ctx = NULL;
        ++s_scan_generation;
        s_cancel_connect_pending.store(false, std::memory_order_release);
        s_retry_timer_pending.store(false, std::memory_order_release);
        s_scan_timer_pending.store(false, std::memory_order_release);
        s_connect_timeout_pending.store(false, std::memory_order_release);
        s_wifi_disconnect_pending.store(false, std::memory_order_release);
        s_ui_notify_pending.store(false, std::memory_order_release);
        s_scan_done_pending.store(false, std::memory_order_release);
        s_net_session_event_drops.store(0, std::memory_order_relaxed);
        s_persist_retry_armed.store(false, std::memory_order_release);
        s_wifi_enabled = true;
        s_has_cfg = false;
        s_cfg.ssid[0] = '\0';
        clear_secret(s_cfg.password, sizeof(s_cfg.password));
        s_connected = false;
        s_has_ip = false;
        s_connected_ssid[0] = '\0';
        s_network_epoch.fetch_add(1, std::memory_order_acq_rel);
    };
    return p;
}

} // namespace

static esp_err_t wifi_mgr_hosted_transport_prepare_bounded(std::uint32_t budget_ms) {
    if (s_hosted_transport_ready)
        return ESP_OK;
    if (budget_ms != UINT32_MAX && budget_ms < kWifiHostedRailSettleMs)
        return ESP_ERR_TIMEOUT;

    ESP_LOGI(TAG, "HOSTED_DIAG hosted stage=power_enable begin t_us=%lld",
             static_cast<long long>(esp_timer_get_time()));
    const esp_err_t power_err = bsp_feature_enable(BSP_FEATURE_WIFI, true);
    ESP_LOGI(TAG, "HOSTED_DIAG hosted stage=power_enable end result=%s t_us=%lld", esp_err_to_name(power_err),
             static_cast<long long>(esp_timer_get_time()));
    if (power_err != ESP_OK)
        return power_err;
    s_radio_enabled = true;

    /* The Tab5 IO expander controls C6 power and resets its outputs on its
     * first initialization. Recheck the shared deadline after the power API
     * (which has no enforceable ACK budget) and before the controlled settle. */
    if (budget_ms != UINT32_MAX && stop_remaining_ms() < kWifiHostedRailSettleMs)
        return ESP_ERR_TIMEOUT;
    vTaskDelay(pdMS_TO_TICKS(kWifiHostedRailSettleMs));
    ESP_LOGI(TAG, "Initializing ESP-Hosted after enabling the Tab5 C6 power rail");
    const int64_t hosted_init_started_us = esp_timer_get_time();
    ESP_LOGI(TAG, "HOSTED_DIAG hosted stage=esp_hosted_init begin t_us=%lld",
             static_cast<long long>(hosted_init_started_us));
    esp_err_t err = esp_hosted_init();
    ESP_LOGI(TAG, "HOSTED_DIAG hosted stage=esp_hosted_init end result=%s duration_ms=%lld t_us=%lld",
             esp_err_to_name(err), static_cast<long long>((esp_timer_get_time() - hosted_init_started_us) / 1000),
             static_cast<long long>(esp_timer_get_time()));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_hosted_init failed: %d", err);
        return err;
    }
    const int64_t hosted_connect_started_us = esp_timer_get_time();
    ESP_LOGI(TAG, "HOSTED_DIAG hosted stage=connect_to_slave begin t_us=%lld",
             static_cast<long long>(hosted_connect_started_us));
    err = esp_hosted_connect_to_slave();
    ESP_LOGI(TAG, "HOSTED_DIAG hosted stage=connect_to_slave end result=%s duration_ms=%lld t_us=%lld",
             esp_err_to_name(err), static_cast<long long>((esp_timer_get_time() - hosted_connect_started_us) / 1000),
             static_cast<long long>(esp_timer_get_time()));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_hosted_connect_to_slave failed: %d", err);
        return err;
    }
    s_hosted_transport_ready = true;
    ESP_LOGI(TAG, "ESP-Hosted coprocessor connected");
    return ESP_OK;
}

esp_err_t wifi_mgr_hosted_transport_prepare(void) {
    /* Boot-time preparation precedes wifi_mgr_start and has no start deadline. */
    return wifi_mgr_hosted_transport_prepare_bounded(UINT32_MAX);
}

esp_err_t wifi_mgr_start(void) {
    /* Slice W-runner 2: `wifi_mgr_start` so monta as portas UMA vez e chama o
     * runner UMA vez; criacao, hosted, filas, rollback observado, reset da
     * fila coalescida, resume e notify vivem em
     * `cyberdeck_wifi_start_runner`.  O budget e o teto aprovado
     * (`k_max_budget_ms`), compartilhado com o rollback da mesma operacao. */
    const cyberdeck_wifi_runner::start_outcome result = cyberdeck_wifi_runner::run_start(
        wifi_context().stop_lifecycle, make_start_ports(), cyberdeck_wifi_runner::k_max_budget_ms);
    switch (result) {
    case cyberdeck_wifi_runner::start_outcome::started:
        ESP_LOGI(TAG, "WiFi iniciado (radio C6 via SDIO, habilitado=%d)", (int)s_wifi_enabled);
        return ESP_OK;
    case cyberdeck_wifi_runner::start_outcome::already_running:
        return ESP_OK;
    case cyberdeck_wifi_runner::start_outcome::timeout:
        ESP_LOGE(TAG, "start Wi-Fi excedeu o limite; recursos retidos (quarentena para retry do stop)");
        return ESP_ERR_TIMEOUT;
    case cyberdeck_wifi_runner::start_outcome::invalid_state:
    default:
        ESP_LOGE(TAG, "start Wi-Fi: criacao/teardown nao confirmado; recursos retidos ou limpos");
        return ESP_ERR_INVALID_STATE;
    }
}
