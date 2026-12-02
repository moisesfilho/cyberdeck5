#pragma once

#include "apps/wifi/cyberdeck_wifi_event_dispatch.h"
#include "apps/wifi/cyberdeck_wifi_persistence_queue.h"
#include <atomic>
#include <cstdint>
#include <type_traits>

namespace cyberdeck_wifi_test {

class storage_sink {
  public:
    virtual ~storage_sink() = default;
    virtual bool persist(const ip_snapshot &snapshot) = 0;
};

class retry_scheduler {
  public:
    virtual ~retry_scheduler() = default;
    virtual void arm() = 0;
    virtual void cancel() = 0;
};

/* Pure decision for the portal SD handoff (NEG-OWNER-WIFI-01..04).  The caller
 * samples the values under the Wi-Fi event lock and interprets:
 *  - network_changed: association/IP changed (or is absent) during the handoff;
 *  - draining: pending producer/persist/retry/queue or an armed retry;
 *  - clean: every queue acknowledged and no active write is possible. */
enum class portal_handoff { clean, draining, network_changed };
portal_handoff evaluate_portal_handoff(bool connected, bool has_ip, bool epoch_changed, bool producer_pending,
                                       bool persist_pending, bool retry_pending, bool queue_pending, bool retry_armed);

struct portal_predrain_snapshot {
    bool connected = false;
    bool has_ip = false;
    std::uint64_t network_epoch = 0;
    bool producer_pending = false;
    bool persist_pending = false;
    bool retry_pending = false;
    bool queue_pending = false;
    bool retry_armed = false;
};

/* Shared sticky B1 state/decision nucleus. Call begin() and observe() while
 * holding the same caller-owned event mutex used by producer and worker
 * mutations. Atomic queries let the existing worker and event ingress honor
 * the published fence without introducing another lock or worker. */
class portal_predrain {
  public:
    bool begin(std::uint64_t network_epoch);
    /* Caller holds the Wi-Fi event mutex and has already proved that portal
     * HTTP stopped and the normal SD gate reopened. */
    bool resume_after_portal(bool sd_open);
    portal_handoff observe(const portal_predrain_snapshot &snapshot);
    void note_network_change();
    bool fenced() const;
    bool pumps_allowed() const;
    bool network_changed() const;
    std::uint64_t fenced_epoch() const;

  private:
    std::atomic<bool> m_fenced{false};
    std::atomic<bool> m_pumps_frozen{false};
    std::atomic<bool> m_network_changed{false};
    std::atomic<std::uint64_t> m_fenced_epoch{0};
};

template <typename Tick>
constexpr bool portal_predrain_deadline_expired(Tick started_tick, Tick now_tick, Tick budget_ticks) {
    static_assert(std::is_unsigned<Tick>::value, "FreeRTOS tick counters must be unsigned");
    return static_cast<Tick>(now_tick - started_tick) >= budget_ticks;
}

/* Serialized owner of the two bounded persistence hand-off slots. */
class persistence_coordinator {
  public:
    persistence_coordinator(event_dispatch &producer, persistence_queue &persistence, storage_sink &storage,
                            retry_scheduler &scheduler);

    bool initialize();
    void on_connected(std::uint64_t token, const char *ssid);
    admission_result admit_got_ip(const got_ip_event_data &event_data, const connection_config &config);
    bool on_got_ip(const got_ip_event_data &event_data, const connection_config &config);
    void on_lost_ip(std::uint64_t token, const char *ssid);

    bool pump_producer();
    bool pump_persistence();
    void on_retry_timer();
    void rollback();
    void disconnect(std::uint64_t invalidated_token);
    void teardown();

    bool producer_pending() const;
    bool persist_pending() const;
    bool retry_pending() const;

  private:
    struct state {
        event_dispatch *producer = nullptr;
        persistence_queue *persistence = nullptr;
        storage_sink *storage = nullptr;
        retry_scheduler *scheduler = nullptr;
        action producer_slot{};
        action persist_slot{};
        bool has_producer = false;
        bool has_persist = false;
        bool retry = false;
        bool torn_down = false;
    };
    state m_state;
};

} // namespace cyberdeck_wifi_test
