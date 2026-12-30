#include "sdkconfig.h"

#if CONFIG_QCBY_VEHICLE_STATUS
#include "byd_legacy_ble.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ble_monitor.h"
#include "ble_vehicle.h"
#include "micro_diag.h"
#include "byd_ble_dk.h"
#include "byd_legacy_frames.h"
#include "byd_legacy_table.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "event_log.h"
#include "vehicle_operation.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "mbedtls/platform_util.h"
#include "nimble/nimble_port.h"
#include "os/os_mbuf.h"

#define SESSION_MS 15000
#define LOCK_REJECTED_41 0x41
#define LOCK_RETRY_MIN_MS 1000
#define CONNECT_MS 6000
#define INITIATE_MS 3000
#define DISCOVER_MS 6000
#define HOST_WRITE_MS 250
#define REPLY_MS 2500
#define RETRY_MIN_MS 4000
#define RETRY_DELAY_MS 250
#define CLOSE_RESERVE_MS 250
#define CLOSE_MAX_MS 2400
#define IDLE_MS 45000
#define DK_IDLE_MS 7000 // Release the vehicle slot before the optional 7.5 s status query.
#define RESIDENCE_MS 120000
#define PRECONNECT_COOLDOWN_MS 60000
#define PRECONNECT_GRACE_MS 1000
#define CAR_OBSERVE_MS 6000
#define CAR_VERIFY_MS 3200

// Only the preconnect worker publishes RUNNING, and only while it owns
// link_mutex. A foreground owner never observes a previous owner's yield.
enum { PRECONNECT_IDLE, PRECONNECT_RUNNING, PRECONNECT_YIELD };
static atomic_uint preconnect_phase;
static atomic_bool retire_idle_link;
enum { READ_IDLE, READ_PENDING, READ_CONNECTING, READ_LISTENING, READ_FAILED, READ_DONE };
static atomic_uint vehicle_read_state;

static const char *const TAG = "byd_legacy";

const ble_uuid128_t byd_dk_service = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x4f, 0x54, 0x55, 0x41, 0x20, 0x44, 0x59, 0x42);
static const ble_uuid16_t service_legacy = BLE_UUID16_INIT(0x3008);
static const ble_uuid128_t service_legacy_full = BLE_UUID128_INIT(
    0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00, 0x08, 0x30, 0x00, 0x00);
static const ble_uuid128_t tx_uuid = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x4f, 0x54, 0x55, 0x41, 0x02, 0x00, 0x59, 0x42);
static const ble_uuid128_t rx_uuid = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x4f, 0x54, 0x55, 0x41, 0x03, 0x00, 0x59, 0x42);
static const ble_uuid16_t cccd_uuid = BLE_UUID16_INIT(0x2902);

typedef enum { LINK, LINK_LOST, SERVICE, CHARACTERS, DESCRIPTOR, SUBSCRIBED, REPLY, CANCEL } event_kind_t;
typedef struct {
    event_kind_t kind;
    int status;
    uint16_t first, second, third;
    bool with_response;
    uint8_t reply[BYD_DK_PAYLOAD_LEN];
    int64_t arrived_ms;
} link_event_t;

typedef struct {
    const char *reason;
    int rc;
    bool cached, retryable, stale_cache, version_ok;
} attempt_t;

static QueueHandle_t events;
static SemaphoreHandle_t closed, written, progress_mutex, link_mutex;
static TaskHandle_t preconnect_task;
static struct ble_npl_event start_event, stop_event, write_event, interval_event;
static struct ble_npl_callout close_watchdog;
static bool cleanup_pending; // Protected by link_mutex, as is the authenticated session.
static atomic_bool car_connected;
static atomic_bool dk_link, dk_authenticated, dk_invalidated;
static atomic_uint disconnect_epoch, observed_presence, suppressed_presence;
static ble_store_read_fn *phone_store_read;
static byd_legacy_progress_t progress = {
    .stage = "idle", .last_channel = "", .last_error = "",
};

// Initialized by the executor before queueing start_event, then read only on the host.
static struct {
    ble_addr_t peer;
    uint16_t cached_rx;
    int64_t connect_deadline;
    uintptr_t id;
    unsigned epoch;
    bool dk, fast_resume, cached_response;
} request;

// Under link_mutex. Only the first authenticated connection of the current
// one-shot may supply the route. No session keys or counters survive close.
typedef struct {
    ble_addr_t peer;
    uintptr_t first_id;
    unsigned epoch;
    bool dk, with_response;
    byd_legacy_gatt_t dk_handles;
} micro_route_t;

// Protected by link_mutex. A retry only schedules a new idle observation.
// It cannot carry a press, lock direction or credentials.
typedef struct {
    int64_t phone_at, since, due;
    unsigned epoch;
    uint8_t step;
    bool dk, compat28, reported;
} listener_retry_t;
static listener_retry_t listener_retry;

static void release_idle_listener(void)
{
    ble_micro_clear();
    listener_retry = (listener_retry_t){0};
}

static struct {
    uint16_t conn, tx;
    byd_legacy_gatt_t dk_handles;
    bool with_response;
    int64_t linked_at, subscribed_at;
    uint8_t seed[16];
    byd_dk_session_t dk;
    int64_t hard_deadline, idle_deadline;
    bool open, ready, cached, reports_requested;
} session;

// The host checks the connection immediately before writing. In a two-link
// system a disconnected handle can be reassigned while a task is preempted.
static struct {
    uint16_t conn, handle, len;
    uint8_t frame[BYD_FRAME_LEN];
    uintptr_t id;
    unsigned epoch;
    int64_t deadline, sent_at;
    ble_auto_request_t automatic;
    ble_unlock_sample_t ac_sample;
    const char *action;
    const char *cancel_reason;
    int rc;
} tx_request;
static uint16_t counter = 1;
static unsigned attempted_presence;
static unsigned auth_rejected_presence, auth_rejected_epoch;
static int64_t preconnect_after_ms, auth_rejected_ms = -1;

// The following state belongs to the NimBLE host task.
static struct {
    uintptr_t id;
    uint16_t conn, start, end, tx, rx, rx_end, cccd;
    bool searching, connecting, closing, write_with_response;
    ble_addr_t peer_id;
    byd_legacy_rx_t parser;
    byd_dk_reassembler_t dk_parser;
} host = { .conn = BLE_HS_CONN_HANDLE_NONE };

static int gap_event(struct ble_gap_event *event, void *arg);
static void post_event(event_kind_t kind, int status, uint16_t first, uint16_t second);
static void connect_on_host(int32_t remaining);

static int read_bond(int obj_type, const union ble_store_key *key, union ble_store_value *value)
{
    // Ignore the car's SMP Security Request while allowing phone bond lookups.
    if (obj_type == BLE_STORE_OBJ_TYPE_PEER_SEC && host.conn != BLE_HS_CONN_HANDLE_NONE &&
            (ble_addr_cmp(&key->sec.peer_addr, &request.peer) == 0 ||
             ble_addr_cmp(&key->sec.peer_addr, &host.peer_id) == 0)) return BLE_HS_EAUTHEN;
    return phone_store_read ? phone_store_read(obj_type, key, value) : BLE_HS_ENOTSUP;
}

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static int64_t step_deadline(int64_t deadline, unsigned ms)
{
    int64_t step = now_ms() + ms;
    return step < deadline ? step : deadline;
}

static bool cancelled(unsigned epoch)
{
    return epoch != atomic_load(&disconnect_epoch) ||
           atomic_load(&preconnect_phase) == PRECONNECT_YIELD;
}

static void yield_background_link(void)
{
    unsigned expected = PRECONNECT_RUNNING;
    if (atomic_compare_exchange_strong(&preconnect_phase, &expected, PRECONNECT_YIELD)) {
        post_event(CANCEL, 0, 0, 0);
    }
}

// Give an almost-ready handshake a chance to finish and be reused. Otherwise
// yield only that background handshake, with time to close its NimBLE handle.
static bool take_foreground_link(int64_t deadline)
{
    int64_t start = now_ms();
    int64_t grace = step_deadline(deadline, PRECONNECT_GRACE_MS) - start;
    if (grace <= 0) return false;
    if (xSemaphoreTake(link_mutex, pdMS_TO_TICKS(grace)) == pdTRUE) return true;
    yield_background_link();
    int64_t remaining = step_deadline(deadline, CLOSE_MAX_MS + 500) - now_ms();
    return remaining > 0 && xSemaphoreTake(link_mutex, pdMS_TO_TICKS(remaining)) == pdTRUE;
}

void byd_legacy_preconnect_wake(void)
{
    if (preconnect_task) xTaskNotifyGive(preconnect_task);
}

void byd_legacy_phone_seen(uint32_t presence)
{
    if (atomic_exchange(&observed_presence, presence) != presence) {
        atomic_store(&retire_idle_link, false);
        byd_legacy_preconnect_wake();
    }
}

void byd_legacy_disconnect(void)
{
    atomic_store(&suppressed_presence, atomic_load(&observed_presence));
    atomic_fetch_add(&disconnect_epoch, 1);
    post_event(CANCEL, 0, 0, 0);
    byd_legacy_preconnect_wake();
}

void byd_legacy_phone_lost(void)
{
    // Loss of the last phone can coincide with a lock or a manual command.
    // Retire idle links without invalidating a foreground command's receipt.
    atomic_store(&observed_presence, 0);
    atomic_store(&retire_idle_link, true);
    // A phone leaving is not a vehicle disconnect in a bench observation.
    if (vehicle_operation_current() != VEHICLE_OP_MICRO_DIAG) yield_background_link();
    byd_legacy_preconnect_wake();
}

static void set_stage(const char *stage)
{
    xSemaphoreTake(progress_mutex, portMAX_DELAY);
    progress.stage = stage;
    xSemaphoreGive(progress_mutex);
}

void byd_legacy_get_progress(byd_legacy_progress_t *out)
{
    xSemaphoreTake(progress_mutex, portMAX_DELAY);
    *out = progress;
    out->connected = atomic_load(&car_connected) && !atomic_load(&dk_link);
    out->authenticated = out->authenticated && out->connected;
    xSemaphoreGive(progress_mutex);
}

void byd_legacy_note_channel(const char *channel, int64_t control_started_us)
{
    xSemaphoreTake(progress_mutex, portMAX_DELAY);
    progress.last_channel = channel;
    progress.control_started_us = control_started_us;
    progress.manual_ack = false;
    progress.sent_ms = progress.ack_ms = 0;
    if (strcmp(channel, "ble") != 0) progress.preconn_hit = false;
    xSemaphoreGive(progress_mutex);
}

static void post_event_at(event_kind_t kind, int status, uint16_t first, uint16_t second, int64_t at)
{
    link_event_t event = {.kind = kind, .status = status, .first = first, .second = second,
                          .arrived_ms = at};
    xQueueSend(events, &event, 0);
}

static void post_event(event_kind_t kind, int status, uint16_t first, uint16_t second)
{
    post_event_at(kind, status, first, second, now_ms());
}

static void complete_close(void)
{
    bool requested = host.closing;
    ble_vehicle_end(host.id);
    ble_npl_callout_stop(&close_watchdog);
    host.id = 0;
    host.closing = false;
    host.searching = false;
    host.connecting = false;
    host.conn = BLE_HS_CONN_HANDLE_NONE;
    atomic_store(&car_connected, false);
    atomic_store(&dk_authenticated, false);
    mbedtls_platform_zeroize(&host.parser, sizeof(host.parser));
    mbedtls_platform_zeroize(&host.dk_parser, sizeof(host.dk_parser));
    if (requested) xSemaphoreGive(closed);
}

static void close_timeout(struct ble_npl_event *event)
{
    (void)event;
    if (host.closing) ble_hs_sched_reset(BLE_HS_ECONTROLLER);
}

void byd_legacy_ble_host_reset(void)
{
    if (host.id) {
        post_event(LINK_LOST, BLE_HS_ENOTCONN, 0, 0);
        complete_close();
    }
    ble_monitor_car_scan(false);
    ble_monitor_release_scan();
    byd_legacy_preconnect_wake();
}

static void stop_on_host(struct ble_npl_event *event)
{
    (void)event;
    // The host reset path may have already discarded the session.
    if (!host.id) {
        xSemaphoreGive(closed);
        return;
    }
    host.closing = true;
    if (host.searching) {
        host.searching = false;
        ble_monitor_car_scan(false);
    }
    if (host.connecting) ble_gap_conn_cancel();
    if (host.conn != BLE_HS_CONN_HANDLE_NONE) {
        int rc = ble_gap_terminate(host.conn, BLE_ERR_REM_USER_CONN_TERM);
        if (rc == BLE_HS_ENOTCONN) host.conn = BLE_HS_CONN_HANDLE_NONE;
    }
    if (!host.connecting && host.conn == BLE_HS_CONN_HANDLE_NONE) {
        complete_close();
    } else {
        ble_npl_callout_reset(&close_watchdog, ble_npl_time_ms_to_ticks32(1500));
    }
}

static void start_on_host(struct ble_npl_event *event)
{
    (void)event;
    host.id = request.id;
    host.start = host.end = host.tx = host.rx_end = host.cccd = 0;
    host.rx = request.cached_rx;
    host.parser.len = 0;
    host.dk_parser.len = 0;
    host.write_with_response = request.cached_response;
    atomic_store(&dk_link, request.dk);
    atomic_store(&dk_authenticated, false);
    atomic_store(&dk_invalidated, false);
    int64_t remaining = request.connect_deadline - now_ms();
    if (remaining <= 0 || request.epoch != atomic_load(&disconnect_epoch)) {
        post_event(LINK, BLE_HS_ETIMEOUT, 0, 0);
        return;
    }
    if (request.fast_resume) {
        // prepare_resume validated the same peer and key. Start the controller
        // immediately, including after a fast write without a verified result.
        connect_on_host((int32_t)remaining);
        return;
    }
    host.searching = ble_monitor_car_scan(true);
    if (!host.searching) {
        ble_monitor_car_scan(false);
        post_event(LINK, BLE_HS_EBUSY, 0, 0);
    } else if (request.dk) {
        connect_on_host((int32_t)remaining);
    }
}

static int on_dk_write(uint16_t conn, const struct ble_gatt_error *error,
                       struct ble_gatt_attr *attr, void *arg)
{
    (void)attr;
    if ((uintptr_t)arg == host.id && conn == host.conn && !host.closing && error->status) {
        post_event(LINK_LOST, error->status, 0, 0);
    }
    return 0;
}

static bool locked_again(uintptr_t link)
{
    car_view_t v;
    ble_vehicle_view(&v);
    return v.connected && v.link == link && v.lock == CAR_LOCKED &&
           ble_vehicle_stable(&v, 0, now_ms());
}

static bool still_unlocked(uintptr_t link, int64_t after)
{
    car_view_t v;
    ble_vehicle_view(&v);
    return v.last_not_unlocked_at <= after &&
           ble_vehicle_check(&v, link, false, after, now_ms()) == CAR_MATCH;
}

static void write_on_host(struct ble_npl_event *event)
{
    (void)event;
    bool ac = tx_request.automatic.presence_session && tx_request.action && !strcmp(tx_request.action, "ac_on");
    if (host.id != tx_request.id || host.conn != tx_request.conn || host.closing) {
        tx_request.rc = BLE_HS_ENOTCONN;
    } else if (tx_request.action && vehicle_operation_current() == VEHICLE_OP_MICRO_DIAG) {
        tx_request.rc = BLE_HS_EAPP;
    } else if (request.dk && atomic_load(&dk_invalidated)) {
        tx_request.rc = BLE_HS_EAUTHEN;
    } else if (ble_request_has_guard(&tx_request.automatic) &&
               !ble_monitor_can_write_auto(&tx_request.automatic, tx_request.action, &tx_request.cancel_reason,
                                           ac ? &tx_request.ac_sample : NULL)) {
        tx_request.rc = BLE_HS_EAPP;
    } else if (tx_request.automatic.lock_retry_after_ms &&
               !still_unlocked(host.id, tx_request.automatic.lock_retry_after_ms)) {
        tx_request.cancel_reason = "ble_status_mismatch";
        tx_request.rc = BLE_HS_EAPP;
    } else if (ac && locked_again(host.id)) {
        tx_request.cancel_reason = "ble_status_mismatch";
        tx_request.rc = BLE_HS_EAPP;
    } else if ((tx_request.sent_at = now_ms()) >= tx_request.deadline || cancelled(tx_request.epoch)) {
        tx_request.rc = BLE_HS_ETIMEOUT;
    } else if (tx_request.action && (!strcmp(tx_request.action, "micro_lock") ||
               !strcmp(tx_request.action, "micro_unlock")) &&
               (vehicle_operation_current() != VEHICLE_OP_MICRO ||
                ble_micro_recheck(host.id, !strcmp(tx_request.action, "micro_lock"),
                                  ble_monitor_micro_phone(), now_ms(), true) != CAR_MATCH)) {
        tx_request.cancel_reason = "micro_cancelled";
        tx_request.rc = BLE_HS_EAPP;
    } else if (tx_request.action && (!strcmp(tx_request.action, "micro_resend_lock") ||
               !strcmp(tx_request.action, "micro_resend_unlock")) &&
               (vehicle_operation_current() != VEHICLE_OP_MICRO ||
                !ble_micro_can_resend(host.id, !strcmp(tx_request.action, "micro_resend_lock"),
                                      ble_monitor_micro_phone(), now_ms(), true))) {
        tx_request.cancel_reason = "micro_cancelled";
        tx_request.rc = BLE_HS_EAPP;
    } else if (host.write_with_response) {
        tx_request.rc = ble_gattc_write_flat(host.conn, tx_request.handle, tx_request.frame, tx_request.len,
                                            on_dk_write, (void *)host.id);
    } else {
        tx_request.rc = ble_gattc_write_no_rsp_flat(host.conn, tx_request.handle, tx_request.frame, tx_request.len);
    }
    if (!tx_request.rc && !tx_request.action) {
        if (request.dk) ble_micro_written(host.id, tx_request.sent_at);
        if (vehicle_operation_current() == VEHICLE_OP_MICRO_DIAG)
            micro_diag_written(host.id, tx_request.sent_at);
    }
    mbedtls_platform_zeroize(tx_request.frame, sizeof(tx_request.frame));
    xSemaphoreGive(written);
}

static void on_payload(const uint8_t reply[BYD_REPLY_LEN], void *arg)
{
    (void)arg;
    if (micro_diag_feed(host.id, reply, BYD_REPLY_LEN, now_ms())) return;
    if (ble_vehicle_feed(host.id, reply, BYD_REPLY_LEN, now_ms())) {
        if (ble_micro_wake_needed(host.id, reply[0])) byd_legacy_preconnect_wake();
        return;
    }
    if (reply[0] != BYD_RSP_VERSION && reply[0] != BYD_RSP_KA &&
            reply[0] != BYD_RSP_AUTH && reply[0] != BYD_RSP_CONTROL) return;
    link_event_t event = {.kind = REPLY, .arrived_ms = now_ms()};
    memcpy(event.reply, reply, BYD_REPLY_LEN);
    xQueueSend(events, &event, 0);
}

static void on_dk_payload(const uint8_t reply[BYD_DK_PAYLOAD_LEN], void *arg)
{
    (void)arg;
    // DK's last octet is the transport CRC. Never treat it as vehicle data.
    if (micro_diag_feed(host.id, reply, BYD_REPLY_LEN, now_ms())) return;
    if (ble_vehicle_feed(host.id, reply, BYD_REPLY_LEN, now_ms())) {
        if (ble_micro_wake_needed(host.id, reply[0])) byd_legacy_preconnect_wake();
        return;
    }
    bool challenge = reply[0] == 0x2a && reply[1] == 0xd6;
    bool auth = reply[0] == 0x2b && reply[1] == 0xd8;
    if (atomic_load(&dk_authenticated) && (challenge || (auth && reply[2] != 1))) {
        // A small number of head units use this negative response for an
        // unsupported status subscription. Only isolate a single outstanding
        // write on an authenticated idle listener, never a login or command.
        if (auth && reply[2] == 0x60 && !atomic_load(&dk_invalidated) &&
            (micro_diag_refused(host.id, now_ms()) || ble_micro_subscription_refused(host.id, now_ms()))) {
            byd_legacy_preconnect_wake();
            return;
        }
        ble_vehicle_end(host.id);
        atomic_store(&dk_invalidated, true);
        post_event(LINK_LOST, BLE_HS_EAUTHEN, 0, 0);
        byd_legacy_preconnect_wake();
        return;
    }
    if (!challenge && !auth && (reply[0] != 0x24 || reply[1] != 0xe5)) return;
    link_event_t event = {.kind = REPLY, .arrived_ms = now_ms()};
    memcpy(event.reply, reply, sizeof(event.reply));
    xQueueSend(events, &event, 0);
    if (auth && reply[2] == 1) atomic_store(&dk_authenticated, true);
}

static void connect_on_host(int32_t remaining)
{
    uint8_t own_addr_type;
    int rc = ble_monitor_pause_scan(&own_addr_type);
    if (rc) {
        host.searching = false;
        ble_monitor_car_scan(false);
        post_event(LINK, rc, 0, 0);
        return;
    }
    host.searching = false;
    struct ble_gap_conn_params params = {
        .scan_itvl = request.fast_resume ? 0x0030 : 0x0060, .scan_window = 0x0030,
        .itvl_min = BLE_GAP_INITIAL_CONN_ITVL_MIN, .itvl_max = BLE_GAP_INITIAL_CONN_ITVL_MAX,
        .supervision_timeout = 0x0c80,
    };
    rc = ble_gap_connect(own_addr_type, &request.peer, remaining,
                         &params, gap_event, (void *)host.id);
    host.connecting = rc == 0;
    if (rc) {
        ble_monitor_release_scan();
        post_event(LINK, rc, 0, 0);
    }
}

void byd_legacy_ble_advertisement(const struct ble_gap_disc_desc *disc)
{
    if (!host.searching || host.closing || request.dk || cancelled(request.epoch) ||
            ble_addr_cmp(&disc->addr, &request.peer) != 0 ||
            (disc->event_type != BLE_HCI_ADV_RPT_EVTYPE_ADV_IND &&
             disc->event_type != BLE_HCI_ADV_RPT_EVTYPE_DIR_IND)) return;
    int64_t remaining = step_deadline(request.connect_deadline, INITIATE_MS) - now_ms();
    if (remaining > 0) connect_on_host((int32_t)remaining);
}

// Best effort on the authenticated car only. Rejected updates are harmless.
static void micro_interval_on_host(struct ble_npl_event *event)
{
    (void)event;
    struct ble_gap_conn_desc desc;
    if (!host.id || host.closing || !ble_micro_listening(host.id) ||
        ble_gap_conn_find(host.conn, &desc)) return;
    if (desc.conn_itvl <= 12 && !desc.conn_latency) return;
    const struct ble_gap_upd_params params = {
        .itvl_min = 9, .itvl_max = 12, .latency = 0, // 11.25–15 ms
        .supervision_timeout = desc.supervision_timeout,
    };
    (void)ble_gap_update_params(host.conn, &params);
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    if ((uintptr_t)arg != host.id) return 0;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT: {
        // Exclude address lookup and restoring the phone scan from link time.
        int64_t arrived = now_ms();
        host.connecting = false;
        if (event->connect.status == 0) {
            host.conn = event->connect.conn_handle;
            struct ble_gap_conn_desc desc;
            host.peer_id = request.peer;
            if (ble_gap_conn_find(host.conn, &desc) == 0) host.peer_id = desc.peer_id_addr;
            atomic_store(&car_connected, true);
        }
        ble_monitor_release_scan();
        if (host.closing) {
            if (host.conn == BLE_HS_CONN_HANDLE_NONE) complete_close();
            else ble_gap_terminate(host.conn, BLE_ERR_REM_USER_CONN_TERM);
        } else {
            post_event_at(LINK, event->connect.status, host.conn, 0, arrived);
        }
        break;
    }
    case BLE_GAP_EVENT_DISCONNECT:
        if (event->disconnect.conn.conn_handle != host.conn) break;
        if (!host.closing) {
            int64_t dropped = now_ms();
            micro_diag_disconnected(host.id, event->disconnect.reason, dropped);
            ble_micro_disconnected(host.id, event->disconnect.reason, dropped);
        }
        ble_vehicle_end(host.id);
        host.conn = BLE_HS_CONN_HANDLE_NONE;
        atomic_store(&car_connected, false);
        if (host.closing) complete_close();
        else post_event(LINK_LOST, event->disconnect.reason, 0, 0);
        byd_legacy_preconnect_wake();
        break;
    case BLE_GAP_EVENT_NOTIFY_RX:
        if (!host.closing && event->notify_rx.conn_handle == host.conn &&
                event->notify_rx.attr_handle == host.rx) {
            for (struct os_mbuf *part = event->notify_rx.om; part; part = SLIST_NEXT(part, om_next)) {
                if (request.dk) {
                    byd_dk_feed(&host.dk_parser, part->om_data, part->om_len, on_dk_payload, NULL);
                } else {
                    byd_legacy_rx_feed(&host.parser, part->om_data, part->om_len, on_payload, NULL);
                }
            }
        }
        break;
    case BLE_GAP_EVENT_REPEAT_PAIRING:
        return BLE_GAP_REPEAT_PAIRING_IGNORE;
    default:
        break;
    }
    return 0;
}

static bool same_link(uint16_t conn, void *arg)
{
    return !host.closing && host.conn == conn && host.id == (uintptr_t)arg;
}

static int on_service(uint16_t conn, const struct ble_gatt_error *error,
                      const struct ble_gatt_svc *svc, void *arg)
{
    if (!same_link(conn, arg)) return 0;
    if (error->status == 0 && svc) {
        host.start = svc->start_handle;
        host.end = svc->end_handle;
    } else {
        post_event(SERVICE, error->status == BLE_HS_EDONE ? 0 : error->status, host.start, host.end);
    }
    return 0;
}

static int on_characteristic(uint16_t conn, const struct ble_gatt_error *error,
                             const struct ble_gatt_chr *chr, void *arg)
{
    if (!same_link(conn, arg)) return 0;
    if (error->status == 0 && chr) {
        if (host.rx && host.rx_end == host.end && chr->def_handle > host.rx) {
            host.rx_end = chr->def_handle - 1;
        }
        unsigned write_properties = BLE_GATT_CHR_PROP_WRITE_NO_RSP;
        if (request.dk) write_properties |= BLE_GATT_CHR_PROP_WRITE;
        if (ble_uuid_cmp(&chr->uuid.u, &tx_uuid.u) == 0 && (chr->properties & write_properties)) {
            host.tx = chr->val_handle;
            host.write_with_response = !(chr->properties & BLE_GATT_CHR_PROP_WRITE_NO_RSP);
        } else if (ble_uuid_cmp(&chr->uuid.u, &rx_uuid.u) == 0 && (chr->properties & BLE_GATT_CHR_PROP_NOTIFY)) {
            host.rx = chr->val_handle;
            host.rx_end = host.end;
        }
    } else {
        link_event_t done = {
            .kind = CHARACTERS, .status = error->status == BLE_HS_EDONE ? 0 : error->status,
            .first = host.tx, .second = host.rx, .third = host.rx_end,
            .with_response = host.write_with_response,
        };
        xQueueSend(events, &done, 0);
    }
    return 0;
}

static int on_descriptor(uint16_t conn, const struct ble_gatt_error *error,
                         uint16_t chr_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    if (!same_link(conn, arg)) return 0;
    if (error->status == 0 && dsc) {
        if (chr_handle == host.rx && ble_uuid_cmp(&dsc->uuid.u, &cccd_uuid.u) == 0) host.cccd = dsc->handle;
    } else {
        post_event(DESCRIPTOR, error->status == BLE_HS_EDONE ? 0 : error->status, host.cccd, 0);
    }
    return 0;
}

static int on_subscribed(uint16_t conn, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg)
{
    (void)attr;
    if (same_link(conn, arg)) post_event(SUBSCRIBED, error->status, 0, 0);
    return 0;
}

static int wait_event(event_kind_t kind, uint8_t reply_type, int64_t earliest, int64_t deadline,
                      link_event_t *event)
{
    for (;;) {
        if (cancelled(request.epoch)) return BLE_HS_EAPP;
        int64_t remaining = deadline - now_ms();
        if (remaining <= 0 || xQueueReceive(events, event, pdMS_TO_TICKS(remaining) + 1) != pdTRUE) {
            return BLE_HS_ETIMEOUT;
        }
        if (event->kind == LINK_LOST) return event->status ? event->status : BLE_HS_ENOTCONN;
        if (event->kind == kind && (kind != REPLY ||
                (event->reply[0] == reply_type && event->arrived_ms >= earliest && event->arrived_ms <= deadline))) {
            return event->status;
        }
    }
}

static int gatt_completion(int rc, event_kind_t kind, int64_t deadline, link_event_t *event)
{
    return rc ? rc : wait_event(kind, 0, 0, deadline, event);
}

static bool link_failure(attempt_t *attempt, const char *reason, int rc)
{
    attempt->reason = reason;
    attempt->rc = rc;
    attempt->retryable = true;
    return false;
}

static bool discover(uint16_t conn, int64_t total_deadline, byd_legacy_gatt_t *handles, attempt_t *attempt)
{
    link_event_t found = {0};
    void *arg = (void *)request.id;
    int64_t deadline = step_deadline(total_deadline, DISCOVER_MS);
    const ble_uuid_t *const services[] = {&byd_dk_service.u, &service_legacy.u, &service_legacy_full.u};
    // Both Legacy and DK vehicles share the 128-bit BYD AUTO service UUID; Legacy
    // also falls back to 0x3008 for older cars. Family separation is by auth codec.
    size_t service_count = request.dk ? 1 : sizeof(services) / sizeof(services[0]);
    for (size_t i = 0; i < service_count && !found.first; ++i) {
        if (now_ms() >= deadline) return link_failure(attempt, "ble_disc_svc", BLE_HS_ETIMEOUT);
        int rc = ble_gattc_disc_svc_by_uuid(conn, services[i], on_service, arg);
        rc = gatt_completion(rc, SERVICE, deadline, &found);
        if (rc) return link_failure(attempt, "ble_disc_svc", rc);
    }
    if (!found.first) return link_failure(attempt, "ble_disc_svc", BLE_HS_ENOENT);

    deadline = step_deadline(total_deadline, DISCOVER_MS);
    if (now_ms() >= deadline) return link_failure(attempt, "ble_disc_chr", BLE_HS_ETIMEOUT);
    int rc = ble_gattc_disc_all_chrs(conn, found.first, found.second, on_characteristic, arg);
    rc = gatt_completion(rc, CHARACTERS, deadline, &found);
    if (rc || !found.first || !found.second) return link_failure(attempt, "ble_disc_chr", rc ? rc : BLE_HS_ENOENT);
    handles->tx_handle = found.first;
    handles->rx_handle = found.second;
    session.with_response = found.with_response;

    deadline = step_deadline(total_deadline, DISCOVER_MS);
    if (now_ms() >= deadline) return link_failure(attempt, "ble_disc_dsc", BLE_HS_ETIMEOUT);
    if (found.second >= found.third) return link_failure(attempt, "ble_disc_dsc", BLE_HS_ENOENT);
    rc = ble_gattc_disc_all_dscs(conn, found.second, found.third, on_descriptor, arg);
    rc = gatt_completion(rc, DESCRIPTOR, deadline, &found);
    if (rc || !found.first) return link_failure(attempt, "ble_disc_dsc", rc ? rc : BLE_HS_ENOENT);
    handles->cccd_handle = found.first;
    return true;
}

static bool subscribe(uint16_t conn, uint16_t cccd, int64_t total_deadline, attempt_t *attempt)
{
    const uint8_t enable_notify[] = {1, 0};
    link_event_t reply;
    int64_t deadline = step_deadline(total_deadline, REPLY_MS);
    int rc = now_ms() >= deadline ? BLE_HS_ETIMEOUT :
        ble_gattc_write_flat(conn, cccd, enable_notify, sizeof(enable_notify), on_subscribed, (void *)request.id);
    rc = gatt_completion(rc, SUBSCRIBED, deadline, &reply);
    if (!rc) return true;
    attempt->stale_cache = attempt->cached;
    return link_failure(attempt, "ble_cccd", rc);
}

static bool delay_with_budget(unsigned ms, int64_t deadline)
{
    if (cancelled(request.epoch) || now_ms() + ms >= deadline) return false;
    vTaskDelay(pdMS_TO_TICKS(ms) + 1);
    return !cancelled(request.epoch) && now_ms() < deadline;
}

// Keep logging and formatting off the NimBLE host. A negative wait marks a
// second snapshot taken at the point of writing, not a second waiting period.
static void log_ac_sample(const ble_auto_request_t *r, const ble_unlock_sample_t *s,
                          int64_t waited, bool ready)
{
    const char *stage = waited < 0 ? "空调发送前" : "空调复核";
    char wait[32] = "";
    if (waited >= 0) snprintf(wait, sizeof(wait), " 等待%lldms", (long long)waited);
    if (s->age_ms < 0) {
        event_log_add("ctrl", 'W', "%s 触发%d dBm，暂无手机样本，近%d/远%d%s",
                      stage, r->trigger_rssi, s->near, s->far, wait);
        return;
    }
    const char *source = s->connected_sample ? "连接" : "广播";
    event_log_add("ctrl", ready ? 'I' : 'W',
                  "%s 触发%d 最新%d dBm(%s%s) 近%d/远%d 样本%lldms%s",
                  stage, r->trigger_rssi, s->rssi, s->other_phone ? "其他" : "", source,
                  s->near, s->far, (long long)s->age_ms, wait);
}

static int finish_frame_write(int64_t *sent_at, const char **reason)
{
    if (sent_at) *sent_at = tx_request.sent_at;
    if (tx_request.cancel_reason) {
        if (reason) *reason = tx_request.cancel_reason;
        if (tx_request.automatic.presence_session && tx_request.action && !strcmp(tx_request.action, "ac_on"))
            log_ac_sample(&tx_request.automatic, &tx_request.ac_sample, -1, false);
    }
    return tx_request.rc;
}

static int submit_frame(uint16_t conn, uint16_t tx, const uint8_t *frame, size_t len,
                        int64_t deadline, int64_t *sent_at, const ble_auto_request_t *automatic,
                        const char *action, const char **reason)
{
    int64_t write_deadline = step_deadline(deadline, HOST_WRITE_MS);
    int64_t remaining = write_deadline - now_ms();
    if (remaining <= 0 || cancelled(request.epoch)) return BLE_HS_ETIMEOUT;
    if (!atomic_load(&car_connected)) return BLE_HS_ENOTCONN;
    configASSERT(len <= sizeof(tx_request.frame));
    xSemaphoreTake(written, 0);
    tx_request.conn = conn;
    tx_request.handle = tx;
    tx_request.len = len;
    tx_request.id = request.id;
    tx_request.epoch = request.epoch;
    tx_request.deadline = write_deadline;
    tx_request.automatic = automatic ? *automatic : (ble_auto_request_t){0};
    tx_request.action = action;
    tx_request.cancel_reason = NULL;
    memcpy(tx_request.frame, frame, len);
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &write_event);
    if (xSemaphoreTake(written, pdMS_TO_TICKS(remaining) + 1) != pdTRUE) {
        // A stalled host might have submitted the frame before the caller timed out.
        return BLE_HS_EUNKNOWN;
    }
    return finish_frame_write(sent_at, reason);
}

static bool write_frame(uint16_t conn, uint16_t tx, const uint8_t *frame, size_t len, int64_t deadline)
{
    return submit_frame(conn, tx, frame, len, deadline, NULL, NULL, NULL, NULL) == 0;
}

static byd_ble_result_t authenticate(uint16_t conn, uint16_t tx, int64_t deadline,
                                      const byd_legacy_key_t *key, attempt_t *attempt)
{
    byd_ble_result_t result = BLE_CTRL_FAIL_BEFORE_TX;
    uint8_t frame[BYD_FRAME_LEN];
    uint8_t *seed = session.seed;
    link_event_t reply;
    uint16_t g2;
    int64_t sent_ms;

    set_stage("wake");
    attempt->reason = "ble_wake_ver_write";
    for (unsigned wake = 0; wake < 2; ++wake) {
        if (!write_frame(conn, tx, byd_legacy_wake, sizeof(byd_legacy_wake), deadline) ||
                !delay_with_budget(request.fast_resume ? 120 : 200, deadline)) goto done;
    }

    set_stage("version");
    sent_ms = now_ms();
    if (!write_frame(conn, tx, byd_legacy_version, sizeof(byd_legacy_version), deadline)) goto done;
    attempt->reason = "ble_wake_ver_timeout";
    if (wait_event(REPLY, BYD_RSP_VERSION, sent_ms, step_deadline(deadline, REPLY_MS), &reply)) goto done;
    attempt->reason = "ble_wake_ver_invalid";
    if (reply.reply[1] != 1) goto done;
    attempt->version_ok = true;

    set_stage("ka");
    attempt->reason = "ble_ka_write";
    if (!delay_with_budget(60, deadline)) goto done;
    sent_ms = now_ms();
    if (!write_frame(conn, tx, key->ka, sizeof(key->ka), deadline)) goto done;
    attempt->reason = "ble_ka_timeout";
    if (wait_event(REPLY, BYD_RSP_KA, sent_ms, step_deadline(deadline, REPLY_MS), &reply)) goto done;
    attempt->reason = "ble_ka_invalid";
    if (!byd_legacy_parse_ka(reply.reply, &g2) || !delay_with_budget(60, deadline) ||
            !byd_legacy_read_seed(key, g2, seed)) goto done;

    set_stage("auth");
    attempt->reason = "ble_auth_write";
    int64_t auth_started = now_ms();
    byd_build_uid_frame(key->uid11, seed, frame);
    if (!write_frame(conn, tx, frame, sizeof(frame), deadline) || !delay_with_budget(60, deadline)) goto done;
    byd_build_pwd_frame(key->pwd14, seed, frame);
    sent_ms = now_ms();
    if (!write_frame(conn, tx, frame, sizeof(frame), deadline)) goto done;
    int64_t auth_deadline = step_deadline(deadline, REPLY_MS);
    bool unexpected_auth = false;
    for (;;) {
        int rc = wait_event(REPLY, BYD_RSP_AUTH, auth_started, auth_deadline, &reply);
        if (rc) {
            attempt->rc = rc;
            attempt->reason = unexpected_auth ? "ble_auth_invalid" :
                              rc == BLE_HS_ETIMEOUT ? "ble_auth_timeout" : "ble_auth_interrupted";
            goto done;
        }
        if (reply.reply[1] != 0xe1 && reply.reply[1] != 0xe2) {
            unexpected_auth = true;
            continue;
        }
        if (reply.reply[1] == 0xe2 && reply.arrived_ms < sent_ms) continue;
        if (reply.reply[2] == 0) {
            attempt->reason = "ble_auth_fail";
            result = BLE_CTRL_AUTH_REJECTED;
            goto done;
        }
        if (byd_legacy_parse_auth(reply.reply)) break;
        if (reply.reply[2] != 1) unexpected_auth = true;
    }
    int64_t auth_guard = 40 - (now_ms() - sent_ms);
    if (auth_guard > 0 && !delay_with_budget((unsigned)auth_guard, deadline)) {
        attempt->reason = "ble_auth_interrupted";
        goto done;
    }
    result = BLE_CTRL_OK;
    attempt->reason = "ble_authenticated";

done:
    mbedtls_platform_zeroize(frame, sizeof(frame));
    return result;
}

static void log_extra_reply(uint8_t cmd, const uint8_t *reply)
{
    if (byd_extra_command(cmd) && reply[1] == 0xe5) {
        event_log_add("ctrl", reply[2] == cmd ? 'I' : 'W',
                      "TX=%02X RX=24 E5 opcode=%02X status=%02X", cmd, reply[2], reply[3]);
    }
}

// Lock and unlock never wait for another phone packet. Only an optional AC
// follow-up can briefly wait for a fresh sample from the same visit.
static bool await_control_signal(const ble_auto_request_t *automatic, const char *action,
                                 int64_t deadline, const char **reason)
{
    if (!automatic) return true;
    bool ac = !strcmp(action, "ac_on");
    int64_t start = now_ms();
    // Reserve enough time to submit on the original link even if the phone
    // sample arrives at the very end of the wait.
    int64_t last_write = deadline - HOST_WRITE_MS;
    if (automatic->deadline_us / 1000 < last_write) last_write = automatic->deadline_us / 1000;
    int64_t limit = step_deadline(last_write, BLE_AC_SAMPLE_WAIT_MS);
    const char *why = "";
    ble_unlock_sample_t sample = { .age_ms = -1 };
    bool ready = false, sampled = false;
    for (;;) {
        if (cancelled(request.epoch)) {
            why = "ble_cancelled";
            break;
        }
        bool invalidated = request.dk && atomic_load(&dk_invalidated);
        if (!atomic_load(&car_connected) || invalidated) {
            why = ac && invalidated ? "ac_auth_lost" : "ble_link_unavailable";
            break;
        }
        if (!ac) return ble_monitor_can_submit_auto(automatic, action, reason);
        if (now_ms() >= last_write) {
            why = "queue_expired";
            break;
        }
        ready = ble_monitor_can_write_auto(automatic, action, &why, &sample);
        sampled = true;
        if (ready || strcmp(why, "near_sample_pending")) break;
        if (!delay_with_budget(50, limit)) {
            if (cancelled(request.epoch)) why = "ble_cancelled";
            else if (limit == last_write) why = "queue_expired";
            break;
        }
    }
    if (!ready && reason) *reason = why;
    if (sampled) log_ac_sample(automatic, &sample, now_ms() - start, ready);
    return ready;
}

static bool reports_available(void)
{
    return session.ready && !cancelled(request.epoch) && atomic_load(&car_connected) &&
           (!request.dk || !atomic_load(&dk_invalidated));
}

// Only the three read-only status types can be submitted through this path.
static bool write_status_report(uint8_t type, int64_t deadline, bool listener)
{
    if (type != CAR_LOCK && type != CAR_PRIMARY && type != CAR_AUX) return false;
    uint8_t frame[BYD_FRAME_LEN];
    bool made = request.dk ? byd_dk_subscribe_status(&session.dk, type, frame) :
                             byd_legacy_subscribe_status(session.seed, type, frame);
    bool ok = made && (!listener || ble_micro_submitting(request.id, type, now_ms())) &&
              write_frame(session.conn, session.tx, frame, sizeof(frame), deadline);
    mbedtls_platform_zeroize(frame, sizeof(frame));
    return ok;
}

// All reads share the same authenticated transport. No probing of alternate
// keys, no periodic reconnects, and no use of a lock/unlock as a status query.
static bool subscribe_status(int64_t deadline, bool background, uint8_t type)
{
    bool diagnostic = type != CAR_LOCK || vehicle_operation_current() == VEHICLE_OP_MICRO ||
                      (background && ble_micro_listening(request.id));
    if ((!diagnostic && session.reports_requested) || !reports_available()) return false;
    car_view_t v;
    ble_vehicle_view(&v);
    if (!v.connected || v.link != request.id || v.dk != request.dk) return false;
    // Only an authenticated switch reconnect can request early lock reports.
    const int settle_ms = request.fast_resume && diagnostic && type == CAR_LOCK ? MICRO_LOCK_EARLY_MS : 800;
    while (now_ms() < v.auth_at + settle_ms) {
        if ((background && vehicle_operation_current() != VEHICLE_OP_IDLE) ||
            (diagnostic && !ble_micro_listening(request.id)) ||
            !reports_available() || !delay_with_budget(40, deadline)) return false;
    }
    if (!reports_available() || now_ms() + HOST_WRITE_MS >= deadline ||
        (diagnostic && ((!background && vehicle_operation_current() != VEHICLE_OP_MICRO) ||
                        !ble_micro_listening(request.id))) ||
        (background && vehicle_operation_current() != VEHICLE_OP_IDLE)) return false;
    if (!diagnostic) session.reports_requested = true;
    bool ok = write_status_report(type, deadline, diagnostic);
    if (!diagnostic) ble_vehicle_submitted(request.id, ok);
    else ble_micro_submitted(request.id, type, ok, now_ms());
    return ok;
}

static const char *verify_lock(uint8_t cmd, int64_t sent, int64_t ack, int64_t deadline,
                               const char *interactive_source)
{
    if (cmd != BYD_CMD_LOCK && !byd_unlock_command(cmd)) return "ble_ack";
    ble_vehicle_after(request.id, ack);
    int64_t limit = step_deadline(deadline, CAR_VERIFY_MS);
    // Only a matched, positive reply reaches here. Keep the operation pending
    // until the independent lock reports have been checked.
    if (interactive_source) {
        xSemaphoreTake(progress_mutex, portMAX_DELAY);
        progress.sent_ms = sent - progress.control_started_us / 1000;
        progress.ack_ms = ack - progress.control_started_us / 1000;
        progress.manual_ack = true;
        int64_t elapsed = progress.ack_ms;
        xSemaphoreGive(progress_mutex);
        event_log_add("ctrl", 'I', "%s%s [ble] 收到回执，正在核验门锁 cmd=%02X status=01 %lldms",
                      interactive_source, cmd == BYD_CMD_LOCK ? "锁车" : "解锁", cmd, (long long)elapsed);
    }
    // The one-shot already has a live lock subscription. Keep it streaming.
    if (vehicle_operation_current() != VEHICLE_OP_MICRO && delay_with_budget(65, limit))
        subscribe_status(limit, false, CAR_LOCK);
    // Let a transient opposite reading settle. Require two fresh observations
    // after this very receipt, even when reusing an existing connection.
    car_verdict_t verdict = CAR_UNVERIFIED;
    while (reports_available()) {
        car_view_t v;
        ble_vehicle_view(&v);
        verdict = ble_vehicle_check(&v, request.id, cmd == BYD_CMD_LOCK, ack, now_ms());
        if (verdict == CAR_MATCH) return "ble_status_confirmed";
        if (!delay_with_budget(50, limit)) break;
    }
    if (reports_available() && verdict == CAR_OPPOSITE) return "ble_status_mismatch";
    return "ble_ack";
}

// A sequence owns link_mutex across all steps, including the inter-command delays.
typedef struct {
    unsigned epoch;
    bool keep;
    bool cached, preconn;
    bool lock_skipped;
    const uint8_t *probe_type; // Only for a single, uncached unlock test under link_mutex.
    int64_t ack_ms;
} sequence_t;

// BOOT shares the automated executor but still exposes receipt timing like
// the web buttons. Linked commands must not overwrite the door receipt.
static const char *interactive_source(const sequence_t *seq, const ble_auto_request_t *automatic)
{
    if (automatic && automatic->boot) return "BOOT ";
    return !seq && !automatic ? "手动" : NULL;
}

// Only a verified micro lock can request this read. Start a new observation
// boundary after the optional power-off, even on a reused authenticated link.
// Keep the normal lock path (and all its guards) if we cannot prove the target.
static bool already_locked(sequence_t *seq, uint8_t cmd, const ble_auto_request_t *automatic, int64_t deadline)
{
    if (!seq || cmd != BYD_CMD_LOCK || !automatic || !automatic->lock ||
        !automatic->verify_before_lock || automatic->lock_retry_after_ms) return false;
    if (automatic->deadline_us / 1000 < deadline) deadline = automatic->deadline_us / 1000;
    int64_t after = now_ms();
    int64_t limit = step_deadline(deadline - HOST_WRITE_MS, CAR_VERIFY_MS);
    if (after >= limit) return false;
    ble_vehicle_after(request.id, after);
    if (!session.reports_requested) subscribe_status(limit, false, CAR_LOCK);
    while (reports_available() && now_ms() < limit) {
        car_view_t v;
        ble_vehicle_view(&v);
        car_verdict_t verdict = ble_vehicle_check(&v, request.id, true, after, now_ms());
        if (verdict == CAR_MATCH && v.dk == request.dk &&
            ble_monitor_can_submit_auto(automatic, "lock", NULL)) {
            seq->lock_skipped = true;
            return true;
        }
        if (verdict != CAR_UNVERIFIED || !delay_with_budget(50, limit)) break;
    }
    event_log_add("ctrl", 'I', "%s复查未确认已锁，按原条件尝试锁车", automatic->boot ? "BOOT " : "远离");
    return false;
}

static byd_ble_result_t send_control(sequence_t *seq, const byd_legacy_key_t *key, uint8_t cmd,
                                     const ble_auto_request_t *automatic, const char *action,
                                     int64_t deadline, attempt_t *attempt, uint8_t *reject_code)
{
    if (cancelled(request.epoch)) {
        attempt->reason = "ble_cancelled";
        return BLE_CTRL_CANCELLED;
    }
    if (session.hard_deadline < deadline) deadline = session.hard_deadline;
    if (!atomic_load(&car_connected) || now_ms() >= deadline) {
        attempt->reason = "ble_link_unavailable";
        attempt->retryable = true;
        return BLE_CTRL_FAIL_BEFORE_TX;
    }
    if (!await_control_signal(automatic, action, deadline, &attempt->reason)) return BLE_CTRL_CANCELLED;
    if (already_locked(seq, cmd, automatic, deadline)) {
        attempt->reason = "ble_status_confirmed";
        return BLE_CTRL_OK;
    }
    // Discard unsolicited or late replies from the idle period before the next frame.
    xQueueReset(events);
    set_stage("control");
    attempt->reason = "ble_write_failed";
    uint8_t frame[BYD_FRAME_LEN];
    // The verified old-key client advances its process-wide sequence when it builds a frame.
    byd_build_ctrl_frame(cmd, counter++, key->uid11, key->pwd14, session.seed, frame);
    int64_t sent_ms;
    int rc = submit_frame(session.conn, session.tx, frame, sizeof(frame), deadline, &sent_ms,
                          automatic, action, &attempt->reason);
    mbedtls_platform_zeroize(frame, sizeof(frame));
    if (rc) {
        attempt->rc = rc;
        if (rc == BLE_HS_EAPP) return BLE_CTRL_CANCELLED;
        if (attempt->cached && (rc == BLE_HS_ENOTCONN || rc == BLE_HS_ETIMEOUT || rc == BLE_HS_EUNKNOWN)) {
            byd_legacy_mark_gatt_suspect();
        }
        attempt->retryable = rc == BLE_HS_ENOTCONN;
        if (rc != BLE_HS_EUNKNOWN) return BLE_CTRL_FAIL_BEFORE_TX;
        attempt->reason = "ble_ctrl_no_ack";
        return BLE_CTRL_TX_NO_ACK;
    }
    byd_ble_result_t result = BLE_CTRL_TX_NO_ACK;
    attempt->reason = "ble_ctrl_no_ack";
    int64_t ack_deadline = sent_ms + REPLY_MS;
    if (deadline < ack_deadline) ack_deadline = deadline;
    link_event_t reply;
    while (!wait_event(REPLY, BYD_RSP_CONTROL, sent_ms, ack_deadline, &reply)) {
        log_extra_reply(cmd, reply.reply);
        if (!byd_legacy_parse_control(reply.reply, cmd, reject_code)) continue;
        if (seq) seq->ack_ms = reply.arrived_ms - sent_ms;
        result = *reject_code == 1 ? BLE_CTRL_OK : BLE_CTRL_REJECTED;
        attempt->reason = result != BLE_CTRL_OK ? "ble_ctrl_rejected" :
                          verify_lock(cmd, sent_ms, reply.arrived_ms, deadline, interactive_source(seq, automatic));
        break;
    }
    // An unsupported extra can time out on the same handles that just authenticated.
    // Keep the cache unless the link dropped or a regular lock/unlock went unanswered.
    if (attempt->cached && result == BLE_CTRL_TX_NO_ACK &&
            (!byd_extra_command(cmd) || !atomic_load(&car_connected))) {
        byd_legacy_mark_gatt_suspect();
    }
    int64_t guard_remaining = 40 - (now_ms() - sent_ms);
    if (guard_remaining > 0) delay_with_budget((unsigned)guard_remaining, deadline);
    return result;
}

static bool prepare_resume(const micro_route_t *route)
{
    request.fast_resume = false;
    request.cached_response = false;
    if (!route) return true;
    if (!route->first_id || route->first_id != request.id || route->epoch != request.epoch ||
        route->dk != request.dk || route->peer.type != request.peer.type ||
        memcmp(route->peer.val, request.peer.val, sizeof(request.peer.val)) ||
        vehicle_operation_current() != VEHICLE_OP_MICRO || cancelled(request.epoch)) return false;
    request.fast_resume = true;
    return true;
}

static byd_ble_result_t open_session(const byd_legacy_key_t *key, int64_t deadline, attempt_t *attempt,
                                      bool allow_cache, const micro_route_t *route)
{
    if (!prepare_resume(route)) return BLE_CTRL_CANCELLED;
    byd_legacy_gatt_t storage;
    byd_legacy_gatt_t *handles = &storage;
    // The A/B/C/D comparison always performs service discovery. Do not let
    // one run warm, replace or invalidate the ordinary connection cache.
    bool comparison = vehicle_operation_current() == VEHICLE_OP_MICRO_DIAG;
    bool use_cache = allow_cache && !comparison && byd_legacy_get_gatt(handles);
    attempt->cached = use_cache;
    request.cached_rx = use_cache ? handles->rx_handle : 0;
    request.connect_deadline = step_deadline(deadline, CONNECT_MS);
    if (++request.id == 0) ++request.id;
    xQueueReset(events);
    xSemaphoreTake(closed, 0);
    set_stage("scan_connect");
    session.open = true;
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &start_event);
    link_event_t link;
    int rc = wait_event(LINK, 0, 0, request.connect_deadline, &link);
    if (rc) {
        link_failure(attempt, !allow_cache && rc == BLE_HS_ETIMEOUT ? "ble_connect_timeout" : "ble_connect", rc);
        if (use_cache && (rc == BLE_HS_ENOTCONN || rc == BLE_HS_ETIMEOUT) && !cancelled(request.epoch)) {
            byd_legacy_mark_gatt_suspect();
        }
        return BLE_CTRL_FAIL_BEFORE_TX;
    }

    session.conn = link.first;
    session.linked_at = link.arrived_ms;
    session.hard_deadline = link.arrived_ms + RESIDENCE_MS;
    if (!use_cache) {
        set_stage("discover");
        if (!discover(link.first, deadline, handles, attempt)) return BLE_CTRL_FAIL_BEFORE_TX;
    }
    set_stage("subscribe");
    byd_ble_result_t result = BLE_CTRL_FAIL_BEFORE_TX;
    if (subscribe(link.first, handles->cccd_handle, deadline, attempt)) {
        session.subscribed_at = now_ms();
        result = authenticate(link.first, handles->tx_handle, deadline, key, attempt);
        if (use_cache && !attempt->version_ok) {
            attempt->stale_cache = true;
            attempt->retryable = true;
        }
    }
    if (result == BLE_CTRL_OK) {
        session.tx = handles->tx_handle;
        session.ready = true;
        session.cached = use_cache;
        if (allow_cache && atomic_load(&car_connected)) {
            if (atomic_load(&vehicle_read_state) != READ_CONNECTING) atomic_store(&vehicle_read_state, READ_IDLE);
            ble_vehicle_begin(request.id, false, now_ms());
        }
        xSemaphoreTake(progress_mutex, portMAX_DELAY);
        progress.authenticated = true;
        xSemaphoreGive(progress_mutex);
    }
    if (!allow_cache || comparison) return result;
    if (attempt->stale_cache && !cancelled(request.epoch)) {
        byd_legacy_mark_gatt_suspect();
    } else if (!use_cache && attempt->version_ok && !cancelled(request.epoch)) {
        esp_err_t err = byd_legacy_save_gatt(handles);
        if (err != ESP_OK) ESP_LOGW(TAG, "ble_gatt_cache_save(rc=%d)", (int)err);
    }
    return result;
}

static bool close_attempt(int64_t deadline)
{
    if (!session.open) return true;
    ble_vehicle_end(request.id);
    if (atomic_load(&vehicle_read_state) == READ_LISTENING) {
        car_view_t v;
        ble_vehicle_view(&v);
        const char *status = !ble_vehicle_stable(&v, 0, now_ms()) ? "未核实" :
                             v.lock == CAR_LOCKED ? "已锁定" : "已解锁";
        event_log_add("ble", 'I', "只读门锁 · %s，收到 %u 条，忽略 %u 条", status, v.frames, v.ignored);
        atomic_store(&vehicle_read_state, READ_DONE);
    }
    bool dk = request.dk;
    int64_t started = now_ms();
    if (dk) byd_ble_dk_stage("disconnect");
    else set_stage("disconnect");
    mbedtls_platform_zeroize(&session, sizeof(session));
    xSemaphoreTake(progress_mutex, portMAX_DELAY);
    progress.authenticated = false;
    xSemaphoreGive(progress_mutex);
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &stop_event);
    int64_t remaining = step_deadline(deadline, CLOSE_MAX_MS) - now_ms();
    bool clean = xSemaphoreTake(closed, remaining > 0 ? pdMS_TO_TICKS(remaining) : 0) == pdTRUE;
    if (!clean) {
        cleanup_pending = true;
        ble_hs_sched_reset(BLE_HS_ECONTROLLER);
    }
    if (dk) {
        byd_ble_dk_log("disconnect", now_ms() - started, clean ? 0 : BLE_HS_ETIMEOUT, 0, 0);
        byd_ble_dk_stage(clean ? "idle" : "disconnect");
    }
    return clean;
}

static void log_attempt(const attempt_t *attempt, byd_ble_result_t result, uint8_t reject_code,
                        unsigned retry, bool preconn, int64_t elapsed, bool in_sequence)
{
    char detail[64];
    if (attempt->rc) {
        snprintf(detail, sizeof(detail), "%s(rc=%d)", attempt->reason, attempt->rc);
    } else if (result == BLE_CTRL_REJECTED) {
        snprintf(detail, sizeof(detail), "%s(code=0x%02X)", attempt->reason, reject_code);
    } else {
        snprintf(detail, sizeof(detail), "%s", attempt->reason);
    }
    if (result == BLE_CTRL_OK) {
        ESP_LOGI(TAG, "%s cached=%d retry=%u preconn=%d ms=%lld", detail, attempt->cached, retry,
                 preconn, (long long)elapsed);
        event_log_add("ctrl", 'I', "%s preconn=%d ms=%lld", detail, preconn, (long long)elapsed);
    } else {
        ESP_LOGW(TAG, "%s cached=%d retry=%u preconn=%d ms=%lld", detail, attempt->cached, retry,
                 preconn, (long long)elapsed);
        // The sequence owns the single persisted outcome, including failed attempts.
        (in_sequence ? event_log_add : event_log_add_critical)(
            "ctrl", 'W', "%s cached=%d retry=%u preconn=%d ms=%lld", detail,
            attempt->cached, retry, preconn, (long long)elapsed);
    }
}

static bool open_key(byd_legacy_key_t *key, attempt_t *attempt, bool manual_probe)
{
    if (byd_legacy_open_key(key, manual_probe) != ESP_OK) return false;
    bool valid = key->ka[0] == 0x5a && key->ka[1] == 0xa5 && key->ka[18] == 0xf5 && key->ka[19] == 0xfa;
    if (!valid) {
        attempt->reason = "ble_seed_invalid";
        byd_legacy_close_key();
    }
    return valid;
}

static bool link_available(void)
{
    if (cleanup_pending && xSemaphoreTake(closed, 0) == pdTRUE) {
        cleanup_pending = false;
        if (request.dk) byd_ble_dk_stage("idle");
    }
    return !cleanup_pending;
}

static int dk_exchange(const uint8_t *frame, size_t len, uint8_t expect,
                       uint8_t reply[16], unsigned timeout_ms, int64_t deadline)
{
    int64_t sent_at;
    int rc = submit_frame(session.conn, session.tx, frame, len, deadline, &sent_at, NULL, NULL, NULL);
    if (rc || !expect) return rc;
    link_event_t event;
    int64_t reply_deadline = sent_at + timeout_ms;
    if (deadline < reply_deadline) reply_deadline = deadline;
    rc = wait_event(REPLY, expect, sent_at, reply_deadline, &event);
    if (!rc) memcpy(reply, event.reply, BYD_DK_PAYLOAD_LEN);
    mbedtls_platform_zeroize(&event, sizeof(event));
    return rc;
}

static byd_ble_result_t open_dk_session(int64_t deadline, unsigned epoch, const uint8_t *probe_type,
                                        byd_dk_result_t *out, const micro_route_t *route)
{
    byd_dk_key_t key;
    bool configured = byd_ble_dk_open_key(&key);
    if (!configured) {
        out->message = "dk_not_configured";
        out->status = BLE_HS_ENOENT;
        return BLE_CTRL_FAIL_BEFORE_TX;
    }
    request.dk = true;
    request.cached_rx = 0;
    request.epoch = epoch;
    request.peer.type = probe_type ? *probe_type : key.car_addr_type;
    memcpy(request.peer.val, key.car_mac, sizeof(request.peer.val));
    if (!prepare_resume(route)) {
        mbedtls_platform_zeroize(&key, sizeof(key));
        return BLE_CTRL_CANCELLED;
    }
    if (route && route->dk_handles.tx_handle && route->dk_handles.rx_handle && route->dk_handles.cccd_handle) {
        request.cached_rx = route->dk_handles.rx_handle;
        request.cached_response = route->with_response;
    }
    request.connect_deadline = step_deadline(deadline, CONNECT_MS);
    if (++request.id == 0) ++request.id;
    xQueueReset(events);
    xSemaphoreTake(closed, 0);
    out->stage = "connect";
    out->message = "dk_connect_failed";
    byd_ble_dk_stage(out->stage);
    int64_t started = now_ms();
    session.open = true;
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &start_event);
    link_event_t link;
    out->status = wait_event(LINK, 0, 0, request.connect_deadline, &link);
    if (probe_type && out->status == BLE_HS_ETIMEOUT) out->message = "ble_connect_timeout";
    byd_ble_dk_log(out->stage, now_ms() - started, out->status, 0, 0);
    byd_ble_result_t result = BLE_CTRL_FAIL_BEFORE_TX;
    if (out->status) goto done;

    session.conn = link.first;
    session.linked_at = link.arrived_ms;
    byd_legacy_gatt_t handles;
    attempt_t attempt = {0};
    if (request.cached_rx) {
        handles = route->dk_handles;
        session.with_response = request.cached_response;
    } else {
        out->stage = "discover";
        byd_ble_dk_stage(out->stage);
        started = now_ms();
        bool found = discover(link.first, deadline, &handles, &attempt);
        byd_ble_dk_log(out->stage, now_ms() - started, attempt.rc, 0, 0);
        if (!found) {
            out->message = attempt.reason;
            out->status = attempt.rc;
            goto done;
        }
    }
    out->stage = "subscribe";
    byd_ble_dk_stage(out->stage);
    started = now_ms();
    bool subscribed = subscribe(link.first, handles.cccd_handle, deadline, &attempt);
    byd_ble_dk_log(out->stage, now_ms() - started, attempt.rc, 0, 0);
    if (!subscribed) {
        out->message = "dk_subscription_failed";
        out->status = attempt.rc;
        goto done;
    }
    session.tx = handles.tx_handle;
    session.subscribed_at = now_ms();
    result = byd_ble_dk_authenticate(&key, &session.dk, dk_exchange, deadline, out, request.fast_resume);
    if (result == BLE_CTRL_OK) {
        session.dk_handles = handles;
        session.ready = true;
        session.idle_deadline = now_ms() + DK_IDLE_MS;
        if (atomic_load(&car_connected) && !atomic_load(&dk_invalidated)) {
            if (atomic_load(&vehicle_read_state) != READ_CONNECTING) atomic_store(&vehicle_read_state, READ_IDLE);
            ble_vehicle_begin(request.id, true, now_ms());
        }
        byd_ble_dk_stage("ready");
    }
done:
    mbedtls_platform_zeroize(&key, sizeof(key));
    return result;
}

static byd_ble_result_t dk_control(sequence_t *seq, uint8_t cmd, const ble_auto_request_t *automatic, const char *action,
                                  int64_t deadline, byd_dk_result_t *out, uint8_t *reject_code)
{
    if (!await_control_signal(automatic, action, deadline, &out->message)) {
        out->stage = "signal_check";
        out->status = BLE_HS_EAPP;
        byd_ble_dk_stage(out->stage);
        return BLE_CTRL_CANCELLED;
    }
    if (already_locked(seq, cmd, automatic, deadline)) {
        out->stage = "lock_check";
        out->status = 0;
        out->message = "ble_status_confirmed";
        return BLE_CTRL_OK;
    }
    out->stage = "E5_cmd";
    out->message = "dk_write_failed";
    byd_ble_dk_stage(out->stage);
    int64_t started = now_ms();
    uint8_t frame[BYD_DK_FRAME_LEN];
    uint8_t opcode = 0;
    byd_ble_result_t result = BLE_CTRL_FAIL_BEFORE_TX;
    int rc = BLE_HS_EAPP;
    if (!byd_dk_control_frame(&session.dk, cmd, frame)) goto done;
    xQueueReset(events);
    int64_t sent_at;
    rc = submit_frame(session.conn, session.tx, frame, sizeof(frame), deadline, &sent_at,
                      automatic, action, &out->message);
    if (rc == BLE_HS_EAPP || cancelled(request.epoch)) result = BLE_CTRL_CANCELLED;
    if (!rc || rc == BLE_HS_EUNKNOWN) {
        result = BLE_CTRL_TX_NO_ACK;
        out->message = "ble_ctrl_no_ack";
    }
    if (rc) goto done;

    link_event_t reply;
    int64_t ack_deadline = sent_at + 3000;
    if (deadline < ack_deadline) ack_deadline = deadline;
    while ((rc = wait_event(REPLY, 0x24, sent_at, ack_deadline, &reply)) == 0) {
        log_extra_reply(cmd, reply.reply);
        if (!byd_dk_parse_ack(reply.reply, sizeof(reply.reply), cmd, reject_code)) continue;
        opcode = 0x24;
        if (seq) seq->ack_ms = reply.arrived_ms - sent_at;
        result = *reject_code == 1 ? BLE_CTRL_OK : BLE_CTRL_REJECTED;
        out->message = result != BLE_CTRL_OK ? "ble_ctrl_rejected" :
                       verify_lock(cmd, sent_at, reply.arrived_ms, deadline, interactive_source(seq, automatic));
        break;
    }
    mbedtls_platform_zeroize(&reply, sizeof(reply));
done:
    mbedtls_platform_zeroize(frame, sizeof(frame));
    out->status = rc;
    byd_ble_dk_log(out->stage, now_ms() - started, rc, opcode, *reject_code);
    return result;
}

// The original lock was already transmitted. Keep the rejection terminal if
// the single follow-up cannot be sent, so no reconnect, queue or cloud path
// can turn a failed verification into a blind retry.
static byd_ble_result_t retry_lock_41(sequence_t *seq, const byd_legacy_key_t *key,
                                      const ble_auto_request_t *automatic, int64_t deadline,
                                      const char **reason, uint8_t *status)
{
    int64_t after = now_ms();
    if (automatic->deadline_us / 1000 < deadline) deadline = automatic->deadline_us / 1000;
    if (key && session.hard_deadline < deadline) deadline = session.hard_deadline;
    int64_t limit = step_deadline(deadline, CAR_VERIFY_MS);
    const char *source = automatic->boot ? "BOOT " : "自动";
    event_log_add_critical("ctrl", 'W', "%s锁车 0x41 车机拒绝执行，正在读取实际锁态", source);
    ble_vehicle_after(request.id, after);
    if (!session.reports_requested && delay_with_budget(65, limit))
        subscribe_status(limit, false, CAR_LOCK);

    int64_t retry_at = 0;
    const char *skip = "未确认锁态";
    while (reports_available()) {
        car_view_t v;
        ble_vehicle_view(&v);
        int64_t now = now_ms();
        car_verdict_t verdict = ble_vehicle_check(&v, request.id, true, after, now);
        if (verdict == CAR_MATCH) {
            skip = "已核实车门锁定";
            break;
        }
        if (retry_at && v.last_not_unlocked_at > after) {
            skip = "等待期间锁态变化或无效";
            break;
        }
        if (verdict == CAR_OPPOSITE && v.last_not_unlocked_at <= after && !retry_at && now < limit) {
            unsigned wait = automatic->lock_step_ms;
            if (wait < LOCK_RETRY_MIN_MS) wait = LOCK_RETRY_MIN_MS;
            retry_at = now + wait;
            if (retry_at + HOST_WRITE_MS >= deadline) {
                skip = "剩余时间不足";
                break;
            }
            limit = retry_at + 100;
            event_log_add("ctrl", 'I', "%s锁车 0x41 连续两次上报未锁定，%u 毫秒后复查", source, wait);
        }
        if (retry_at && now >= retry_at) {
            if (!still_unlocked(request.id, after)) {
                skip = "复查锁态失效";
                break;
            }
            if (now + HOST_WRITE_MS >= deadline || !ble_monitor_can_submit_auto(automatic, "lock", NULL)) {
                skip = automatic->boot ? "按键锁车条件已失效" : "自动锁车条件已失效";
                break;
            }
            ble_auto_request_t retry = *automatic;
            retry.lock_retry_after_ms = after;
            uint8_t code = 0;
            byd_ble_result_t result;
            const char *why;
            // Direct submission on this link only. The host checks freshness
            // and cancellation again immediately before the actual write.
            if (key) {
                attempt_t attempt = {.cached = session.cached};
                result = send_control(seq, key, BYD_CMD_LOCK, &retry, "lock", deadline, &attempt, &code);
                why = attempt.reason;
            } else {
                byd_dk_result_t out = {0};
                result = dk_control(seq, BYD_CMD_LOCK, &retry, "lock", deadline, &out, &code);
                why = out.message;
            }
            if (result != BLE_CTRL_OK && result != BLE_CTRL_REJECTED && result != BLE_CTRL_TX_NO_ACK) {
                skip = "写入前条件失效";
                break;
            }
            *reason = why;
            *status = code;
            const char *outcome = result == BLE_CTRL_TX_NO_ACK ? "未收到回执" :
                                  result == BLE_CTRL_REJECTED ? "车机再次拒绝" :
                                  !strcmp(why, "ble_status_confirmed") ? "已核实锁定" :
                                  !strcmp(why, "ble_status_mismatch") ? "仍未锁定" : "收到回执，锁态未核实";
            event_log_add_critical("ctrl", result == BLE_CTRL_OK && !strcmp(why, "ble_status_confirmed") ? 'I' : 'W',
                                   "%s锁车 0x41 已重试一次，%s", source, outcome);
            return result;
        }
        if (!delay_with_budget(50, limit)) break;
    }
    if (!reports_available()) skip = "连接中断或认证失效";
    event_log_add_critical("ctrl", 'W', "%s锁车 0x41 %s，不再发送", source, skip);
    return BLE_CTRL_REJECTED;
}

static const char *ac_skip_reason(const char *why)
{
    if (!why) return "车机连接不可用";
    if (!strcmp(why, "ac_departed")) return "手机已确认远离";
    if (!strcmp(why, "ac_lost")) return "手机已失联或样本已超时";
    if (!strcmp(why, "ac_visit_changed")) return "原靠近会话已结束";
    if (!strcmp(why, "ac_monitor_changed")) return "绑定设备或监测状态已变化";
    if (!strcmp(why, "ac_paused")) return "手机信号监测已暂停";
    if (!strcmp(why, "near_sample_pending")) return "未及时收到新的手机信号";
    if (!strcmp(why, "stay_mode")) return "已进入临时驻留";
    if (!strcmp(why, "config_changed")) return "自动化设置或钥匙已改变";
    if (!strcmp(why, "queue_expired")) return "本次联动时间不足";
    if (!strcmp(why, "ble_status_mismatch")) return "发送前车机已上报锁定";
    if (!strcmp(why, "ac_auth_lost")) return "车机鉴权已失效";
    if (!strcmp(why, "ble_link_unavailable")) return "原车机连接已断开或失效";
    if (!strcmp(why, "ble_cancelled")) return "本次控车已取消";
    return "蓝牙指令未能写入";
}

// Run once under the original connection lock. Do not recursively dispatch a
// second unlock, open a new link, retry an uncertain write, or use the gateway.
static const char *unlock_ac(const ble_auto_request_t *automatic, const char *unlock_reason,
                             const byd_legacy_key_t *key, int64_t deadline)
{
    if (!automatic || !automatic->presence_session || !automatic->auto_unlock_ac ||
        automatic->lock || automatic->signal_loss) return NULL;
    const char *family = automatic->boot ? (request.dk ? "BOOT 新钥匙" : "BOOT 老钥匙") :
                                          (request.dk ? "新钥匙" : "老钥匙");
    if (!unlock_reason || (strcmp(unlock_reason, "ble_ack") && strcmp(unlock_reason, "ble_status_confirmed")) ||
        locked_again(request.id)) {
        event_log_add("ctrl", 'W', "%s自动开空调已跳过 · 门锁状态不符", family);
        return "locked";
    }
    // Both key families enter await_control_signal before building the frame.
    // Do not pre-empt its wait for a fresh phone sample with a stricter gate.
    const char *why = NULL;
    if (request.dk && atomic_load(&dk_invalidated)) why = "ac_auth_lost";
    else if (cancelled(request.epoch)) why = "ble_cancelled";
    else if (!reports_available() || request.dk != (key == NULL)) why = "ble_link_unavailable";
    else if (now_ms() + HOST_WRITE_MS >= deadline) why = "queue_expired";
    if (why) {
        event_log_add("ctrl", 'W', "%s自动开空调已跳过 · %s", family, ac_skip_reason(why));
        return "skipped";
    }
    uint8_t status = 0;
    byd_ble_result_t result;
    if (request.dk) {
        byd_dk_result_t extra = {0};
        result = dk_control(NULL, BYD_CMD_AC_ON, automatic, "ac_on", deadline, &extra, &status);
        why = extra.message;
    } else {
        attempt_t extra = {.cached = session.cached};
        result = send_control(NULL, key, BYD_CMD_AC_ON, automatic, "ac_on", deadline, &extra, &status);
        why = extra.reason;
    }
    if (result == BLE_CTRL_OK) {
        event_log_add("ctrl", 'I', "%s自动开空调 · %s，收到空调回执，运行状态未核实", family,
                      !strcmp(unlock_reason, "ble_status_confirmed") ? "已核实解锁" : "解锁仅回执");
        return "acknowledged";
    }
    if (result == BLE_CTRL_REJECTED) {
        event_log_add("ctrl", 'W', "%s自动开空调 · 车机拒绝 0x%02X，不补发", family, status);
        return "rejected";
    }
    if (result == BLE_CTRL_TX_NO_ACK) {
        event_log_add("ctrl", 'W', "%s自动开空调 · 未收到回执，不补发", family);
        return "unknown";
    }
    if (result != BLE_CTRL_CANCELLED) {
        if (request.dk && atomic_load(&dk_invalidated)) why = "ac_auth_lost";
        else if (!atomic_load(&car_connected)) why = "ble_link_unavailable";
    }
    event_log_add("ctrl", 'W', "%s自动开空调未发送 · %s", family, ac_skip_reason(why));
    return why && !strcmp(why, "ble_status_mismatch") ? "locked" : "skipped";
}

static bool keep_link(const sequence_t *seq, byd_ble_result_t result)
{
    return seq && seq->keep && !cancelled(seq->epoch) && atomic_load(&car_connected) &&
           (result == BLE_CTRL_OK || result == BLE_CTRL_TX_NO_ACK || result == BLE_CTRL_REJECTED);
}

static byd_ble_result_t run_dk(sequence_t *seq, uint8_t cmd, const ble_auto_request_t *automatic, const char *action,
                               byd_dk_result_t *out, uint8_t *reject_code)
{
    int64_t start = now_ms(), deadline = start + SESSION_MS;
    *out = (byd_dk_result_t){.stage = "connect", .message = "ble_radio_busy", .status = BLE_HS_EBUSY};
    const char *ac_result = NULL;
    unsigned epoch = seq ? seq->epoch : atomic_load(&disconnect_epoch);
    byd_ble_result_t result = BLE_CTRL_FAIL_BEFORE_TX;
    if (!seq && !take_foreground_link(deadline)) {
        out->elapsed_ms = now_ms() - start;
        return BLE_CTRL_CANCELLED;
    }
    // Never consume an idle press that overlapped another foreground action.
    release_idle_listener();
    // A handshake can finish while a foreground command is queued. In fresh mode
    // retire it before authentication, even if the worker has already made it ready.
    const uint8_t *probe_type = seq ? seq->probe_type : NULL;
    bool fresh_unlock = automatic && cmd == BYD_CMD_UNLOCK && !automatic->dk_auto_preconnect;
    bool hit = !probe_type && !fresh_unlock && session.ready && request.dk && cmd && !cancelled(request.epoch) &&
               !atomic_load(&dk_invalidated) && atomic_load(&car_connected) && now_ms() < session.idle_deadline;
    if (!hit) close_attempt(deadline);
    if (cancelled(epoch) || (automatic && !ble_monitor_can_submit_auto(automatic, action, &out->message))) {
        if (cancelled(epoch)) out->message = "ble_cancelled";
        result = BLE_CTRL_CANCELLED;
    } else if (now_ms() < deadline - CLOSE_RESERVE_MS && link_available() && !ble_monitor_pairing()) {
        int64_t work_deadline = deadline - CLOSE_RESERVE_MS;
        result = hit ? BLE_CTRL_OK : open_dk_session(work_deadline, epoch, probe_type, out, NULL);
        if (result == BLE_CTRL_OK && cmd) {
            if (cmd == BYD_CMD_UNLOCK && !seq) {
                ble_unlock_sample_t sample;
                if (!automatic && ble_monitor_latest_sample(&sample)) {
                    event_log_add("dk", 'I', "手动解锁 %s 最近手机%d dBm(%s) 样本%lldms",
                                  hit ? "复用预连" : "新建连接", sample.rssi,
                                  sample.connected_sample ? "已连接" : "广播", (long long)sample.age_ms);
                } else {
                    event_log_add("dk", 'I', "%s解锁 %s", !automatic ? "手动" : automatic->boot ? "BOOT " : "自动",
                                  hit ? "复用预连" : "新建连接");
                }
            }
            result = dk_control(seq, cmd, automatic, action, work_deadline, out, reject_code);
            // A reused link can disappear between the readiness check and host submission.
            if (seq && hit && result == BLE_CTRL_FAIL_BEFORE_TX &&
                    (out->status == BLE_HS_ENOTCONN || atomic_load(&dk_invalidated)) &&
                    !cancelled(epoch) && close_attempt(deadline) && now_ms() < work_deadline) {
                hit = false;
                result = open_dk_session(work_deadline, epoch, probe_type, out, NULL);
                if (result == BLE_CTRL_OK) {
                    result = dk_control(seq, cmd, automatic, action, work_deadline, out, reject_code);
                }
            }
        }
        if (result == BLE_CTRL_FAIL_BEFORE_TX && cancelled(epoch)) {
            out->message = "ble_cancelled";
            result = BLE_CTRL_CANCELLED;
        }
    }
    if (automatic && automatic->lock && cmd == BYD_CMD_LOCK &&
        result == BLE_CTRL_REJECTED && *reject_code == LOCK_REJECTED_41)
        result = retry_lock_41(seq, NULL, automatic, deadline - CLOSE_RESERVE_MS, &out->message, reject_code);
    if (!seq && cmd == BYD_CMD_UNLOCK && result == BLE_CTRL_OK)
        ac_result = unlock_ac(automatic, out->message, NULL, deadline - CLOSE_RESERVE_MS);
    // Suppress a fresh approach pre-connect for the current presence after a command or test.
    uint32_t presence = atomic_load(&observed_presence);
    if (presence) attempted_presence = presence;
    if (seq) seq->preconn = hit;
    if (keep_link(seq, result) && !atomic_load(&dk_invalidated)) {
        session.idle_deadline = now_ms() + DK_IDLE_MS;
    } else if (!close_attempt(probe_type ? now_ms() + CLOSE_MAX_MS : deadline) && !cmd && result == BLE_CTRL_OK) {
        *out = (byd_dk_result_t){.stage = "disconnect", .message = "dk_disconnect_timeout", .status = BLE_HS_ETIMEOUT};
        result = BLE_CTRL_FAIL_BEFORE_TX;
    }
    out->elapsed_ms = now_ms() - start;
    if (cmd) {
        xSemaphoreTake(progress_mutex, portMAX_DELAY);
        progress.preconn_hit = hit;
        progress.auto_ac_result = ac_result;
        progress.cached = false;
        progress.last_ms = out->elapsed_ms;
        xSemaphoreGive(progress_mutex);
    }
    if (!seq) {
        xSemaphoreGive(link_mutex);
        byd_legacy_preconnect_wake();
    }
    return result;
}

bool byd_ble_dk_test_auth(byd_dk_result_t *result)
{
    bool ok = run_dk(NULL, 0, NULL, NULL, result, NULL) == BLE_CTRL_OK;
    char reply[24] = "opcode=-- status=--";
    if (result->reply_opcode) {
        snprintf(reply, sizeof(reply), "opcode=%02X status=%02X", result->reply_opcode, result->reply_status);
    }
    event_log_add_critical("dk", ok ? 'I' : 'W', "实测 dk auth stage=%s rc=%d %s %lldms",
                           result->stage, result->status, reply, (long long)result->elapsed_ms);
    return ok;
}

byd_ble_result_t byd_ble_dk_execute(uint8_t cmd, const ble_auto_request_t *automatic,
                                   const char *action, const char **reason, uint8_t *reject_code)
{
    *reject_code = 0;
    if (!byd_unlock_command(cmd) && cmd != BYD_CMD_LOCK && !byd_extra_command(cmd)) {
        *reason = "invalid_action";
        return BLE_CTRL_CANCELLED;
    }
    byd_dk_result_t out;
    byd_ble_result_t result = run_dk(NULL, cmd, automatic, action, &out, reject_code);
    *reason = out.message;
    return result;
}

static void hold_session(void)
{
    session.idle_deadline = step_deadline(session.hard_deadline, IDLE_MS);
    set_stage("ready");
}

static void expire_session(int64_t deadline)
{
    if (!session.ready) return;
    bool requested = cancelled(request.epoch);
    bool disconnected = !atomic_load(&car_connected) || (request.dk && atomic_load(&dk_invalidated));
    if (!requested && !disconnected && now_ms() < session.idle_deadline) return;

    if (request.dk) {
        if (!requested && !disconnected) event_log_add("dk", 'I', "keepalive idle timeout ms=%d", DK_IDLE_MS);
        close_attempt(deadline);
        return;
    }
    const char *why = requested ? "requested" : now_ms() >= session.hard_deadline ? "limit" : "idle";
    if (disconnected && !requested) {
        if (session.cached) byd_legacy_mark_gatt_suspect();
        event_log_add_critical("ble", 'W', "preconn link lost");
    } else {
        event_log_add("ble", 'I', "preconn disconnected (%s)", why);
    }
    close_attempt(deadline);
    set_stage("idle");
}

// A manual read is a single, bounded observation on the preconnect worker.
// It has no command, presence event, control fallback or retry attached to it.
bool byd_ble_request_vehicle_read(void)
{
    if (xSemaphoreTake(link_mutex, 0) != pdTRUE) return false;
    unsigned last = atomic_load(&vehicle_read_state);
    bool ok = last != READ_PENDING && last != READ_CONNECTING && last != READ_LISTENING &&
              vehicle_operation_current() == VEHICLE_OP_IDLE;
    if (ok) atomic_store(&vehicle_read_state, READ_PENDING);
    xSemaphoreGive(link_mutex);
    if (ok) byd_legacy_preconnect_wake();
    return ok;
}

const char *byd_ble_vehicle_read_state(void)
{
    static const char *const states[] = {"idle", "pending", "connecting", "listening", "failed", "done"};
    return states[atomic_load(&vehicle_read_state)];
}

void byd_ble_vehicle_reset(void)
{
    atomic_store(&vehicle_read_state, READ_IDLE);
    micro_diag_clear();
    ble_vehicle_reset();
    ble_micro_clear();
}

// Only transport problems qualify for a shorter passive-listener retry.
// Explicit authentication refusals and malformed responses keep their cooldown.
static bool temporary_link_error(int rc)
{
    return rc == BLE_HS_ETIMEOUT || rc == BLE_HS_EBUSY || rc == BLE_HS_ENOTCONN ||
           rc == BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM) ||
           rc == BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO) ||
           rc == BLE_HS_HCI_ERR(BLE_ERR_CONN_ESTABLISHMENT);
}

static bool open_observation(unsigned epoch, int64_t deadline, bool diagnostic, bool expected_dk,
                             const micro_route_t *route, bool *transient)
{
    if (transient) *transient = false;
    byd_legacy_config_status_t cfg;
    byd_legacy_get_config(&cfg);
    byd_key_family_t family = byd_key_active(&cfg);
    bool dk = family == BYD_KEY_DK;
    if (diagnostic && (dk != expected_dk || (!dk &&
            (family != BYD_KEY_LEGACY || !cfg.ready || cfg.mode == BYD_CLOUD_ONLY)))) return false;
    if (session.ready && (request.dk != dk || !reports_available() ||
            (diagnostic && !dk && session.hard_deadline < now_ms() + MICRO_ACTION_MS + 1500)))
        close_attempt(deadline);
    bool can_open = link_available() && !ble_monitor_pairing() && !cancelled(epoch);
    if (!session.ready && can_open) {
        ble_vehicle_reset();
        if (dk) {
            byd_dk_result_t detail = {0};
            byd_ble_result_t result = open_dk_session(deadline - CLOSE_RESERVE_MS, epoch, NULL, &detail, route);
            if (transient && result == BLE_CTRL_FAIL_BEFORE_TX)
                *transient = temporary_link_error(detail.status);
            if (diagnostic && result != BLE_CTRL_OK && !cancelled(epoch)) {
                const char *stage = detail.stage ? detail.stage : "";
                const char *why = result == BLE_CTRL_AUTH_REJECTED ? "车机拒绝鉴权" :
                                  !strcmp(stage, "connect") ? "车机连接失败" :
                                  !strcmp(stage, "discover") ? "服务发现失败" :
                                  !strcmp(stage, "subscribe") ? "通知订阅失败" :
                                  detail.status == BLE_HS_ETIMEOUT ? "鉴权超时" : "会话未建立";
                event_log_add("ble", 'W', "微动 DK %s · %s（阶段%.12s，码%d）",
                              route ? "重连" : "监听", why, stage, detail.status);
            }
        } else if (family == BYD_KEY_LEGACY && cfg.ready && cfg.mode != BYD_CLOUD_ONLY) {
            byd_legacy_key_t key;
            attempt_t attempt = {.reason = "ble_not_ready"};
            if (open_key(&key, &attempt, false)) {
                request.epoch = epoch;
                request.dk = false;
                request.peer.type = key.car_addr_type;
                memcpy(request.peer.val, key.car_mac, sizeof(request.peer.val));
                byd_ble_result_t result = open_session(&key, deadline - CLOSE_RESERVE_MS, &attempt, true, route);
                if (transient && result == BLE_CTRL_FAIL_BEFORE_TX)
                    *transient = temporary_link_error(attempt.rc) && strcmp(attempt.reason, "ble_auth_invalid") != 0;
                if (diagnostic && result != BLE_CTRL_OK && !cancelled(epoch))
                    event_log_add("ble", 'W', "微动老钥匙%s · %s（%.24s，码%d）",
                                  route ? "重连" : "监听",
                                  result == BLE_CTRL_AUTH_REJECTED ? "车机拒绝鉴权" :
                                  attempt.rc == BLE_HS_ETIMEOUT ? "连接或鉴权超时" : "会话未建立",
                                  attempt.reason ? attempt.reason : "", attempt.rc);
                byd_legacy_close_key();
            }
            mbedtls_platform_zeroize(&key, sizeof(key));
        }
    }
    return can_open && reports_available();
}

static int64_t service_vehicle_read(unsigned epoch)
{
    if (vehicle_operation_current() != VEHICLE_OP_IDLE) {
        atomic_store(&vehicle_read_state, READ_FAILED);
        return session.ready ? session.idle_deadline : 0;
    }
    atomic_store(&vehicle_read_state, READ_CONNECTING);
    int64_t deadline = now_ms() + SESSION_MS;
    bool opened = open_observation(epoch, deadline, false, false, NULL, NULL);
    bool dk = request.dk;
    if (opened) {
        ble_vehicle_after(request.id, now_ms());
        subscribe_status(deadline - CLOSE_RESERVE_MS, true, CAR_LOCK);
        if (reports_available()) {
            session.idle_deadline = dk ? now_ms() + CAR_OBSERVE_MS :
                                    step_deadline(session.hard_deadline, CAR_OBSERVE_MS);
            if (!dk) set_stage("ready");
            atomic_store(&vehicle_read_state, READ_LISTENING);
            event_log_add("ble", 'I', "%s 只读门锁，等待车辆上报", dk ? "DK" : "老钥匙");
            return session.idle_deadline;
        }
    }
    close_attempt(now_ms() + CLOSE_MAX_MS);
    if (!dk) set_stage("idle");
    atomic_store(&vehicle_read_state, READ_FAILED);
    event_log_add("ble", 'W', "读取门锁未建立可用连接");
    return 0;
}

// Build one fresh frame on the current authenticated link. A resend has its
// own host-side claim and can never request another recovery.
static const char *send_micro_once(bool dk, bool lock, unsigned epoch, bool resend, bool *uncertain, bool *verified)
{
    sequence_t seq = {.epoch = epoch};
    uint8_t cmd = lock ? BYD_CMD_LOCK : BYD_CMD_UNLOCK, status = 0;
    const char *action = resend ? (lock ? "micro_resend_lock" : "micro_resend_unlock") :
                                  (lock ? "micro_lock" : "micro_unlock");
    int64_t deadline = now_ms() + SESSION_MS;
    byd_ble_result_t result;
    const char *reason;
    if (dk) {
        byd_dk_result_t out = {0};
        result = dk_control(&seq, cmd, NULL, action, deadline, &out, &status);
        reason = out.message;
    } else {
        byd_legacy_key_t key = {0};
        attempt_t attempt = {0};
        bool opened = open_key(&key, &attempt, false);
        if (opened) {
            result = send_control(&seq, &key, cmd, NULL, action, deadline, &attempt, &status);
            byd_legacy_close_key();
        }
        mbedtls_platform_zeroize(&key, sizeof(key));
        if (!opened) return resend ? "钥匙不可用，未补发，请现场确认" : "钥匙不可用，未发送指令";
        reason = attempt.reason;
    }
    ble_micro_receipt(resend, result == BLE_CTRL_OK ? MICRO_RECEIPT_ACK :
        result == BLE_CTRL_REJECTED ? MICRO_RECEIPT_REJECTED :
        result == BLE_CTRL_TX_NO_ACK ? MICRO_RECEIPT_MISSING : MICRO_RECEIPT_FAILED);
    if (result == BLE_CTRL_OK) {
        if (reason && !strcmp(reason, "ble_status_confirmed")) {
            *verified = true;
            return lock ? "已核验，车门已锁定" : "已核验，车门已解锁";
        }
        if (reason && !strcmp(reason, "ble_status_mismatch"))
            return lock ? "收到回执，车门仍未锁定" : "收到回执，车门仍锁定";
        *uncertain = !resend;
        return "收到回执，未核实门锁，请现场确认";
    }
    if (result == BLE_CTRL_REJECTED) {
        event_log_add("ble", 'W', "微动%s · 车机拒绝指令，状态码0x%02X", lock ? "锁车" : "解锁", status);
        return "车机拒绝指令，请现场确认";
    }
    if (result == BLE_CTRL_TX_NO_ACK) {
        *uncertain = !resend;
        if (resend) return "补发未收到回执，请现场确认门锁";
        return "未收到回执，不补发，请现场确认门锁";
    }
    if (dk && atomic_load(&dk_invalidated)) return "新钥匙鉴权会话失效，请确认门锁";
    if (reason && !strcmp(reason, "micro_cancelled")) return "手机或锁态已变化，发送已取消";
    return resend ? "补发中止，请现场确认门锁" : "发送中止，请现场确认门锁";
}

// Waiting for a button only borrows the authenticated idle link. Manual
// commands, OTA and settings retain priority until a real press takes ownership.
static micro_route_t micro_route;
static int64_t micro_next;

static bool listener_eligible(int64_t phone, unsigned epoch, bool compat28)
{
    bool current_mode = false;
    return phone && !cancelled(epoch) && vehicle_operation_current() == VEHICLE_OP_IDLE &&
           phone == ble_monitor_micro_session(&current_mode) && compat28 == current_mode;
}

static int64_t retry_listener(int64_t phone, unsigned epoch, bool dk, bool compat28, int64_t dropped_at)
{
    static const uint16_t delay_ms[] = {250, 1000, 2000, 4000, 8000, 15000};
    int64_t now = now_ms();
    if (!listener_retry.phone_at) {
        listener_retry = (listener_retry_t){
            .phone_at = phone, .epoch = epoch, .dk = dk, .compat28 = compat28,
            .step = dropped_at ? 0 : 1,
        };
    }
    if (!listener_retry.since || listener_retry.reported) listener_retry.since = dropped_at ? dropped_at : now;
    unsigned wait = delay_ms[listener_retry.step];
    if (listener_retry.step + 1u < sizeof(delay_ms) / sizeof(delay_ms[0])) ++listener_retry.step;
    listener_retry.due = now + wait;
    listener_retry.reported = false;
    event_log_add("ble", 'I', "微动监听%s，%u ms 后重试", dropped_at ? "断开" : "暂未连通", wait);
    return listener_retry.due;
}

static void listener_progress(const micro_view_t *m)
{
    int64_t now = now_ms();
    if (!listener_retry.phone_at || !ble_micro_ready(now)) return;
    if (!listener_retry.reported) {
        listener_retry.reported = true;
        event_log_add("ble", 'I', "微动监听已恢复，按键和锁态就绪，恢复耗时 %lld ms",
                      (long long)(now - listener_retry.since));
    }
    // A short-lived connection must not repeatedly restart the 250 ms tier.
    if (now - m->started_at >= 5000) listener_retry = (listener_retry_t){0};
}

static const char *micro_skip_reason(micro_skip_t skip)
{
    switch (skip) {
    case MICRO_SKIP_LOCK: return "缺少两条一致的锁态";
    case MICRO_SKIP_SUB: return "锁态订阅未生效";
    case MICRO_SKIP_ORDER: return "锁态未早于按下";
    case MICRO_SKIP_STALE: return "锁态超过暂存时限";
    case MICRO_SKIP_BASE: return "缺少同通道松开信号";
    case MICRO_SKIP_START: return "首帧过早或重复按下";
    case MICRO_SKIP_INVALID: return "无效电平或占位帧";
    default: return "未确认按下";
    }
}

static void log_micro_drop(const micro_view_t *m)
{
    if (!m->dropped || m->state != MICRO_LISTENING) return;
    char age[32] = "";
    if (m->drop_lock_at)
        snprintf(age, sizeof(age), " 距断链%lldms", (long long)(m->dropped_at - m->drop_lock_at));
    const char *value = !m->drop_lock_at ? "未收到" : m->drop_lock == CAR_LOCKED ? "已锁定" :
                        m->drop_lock == CAR_UNLOCKED ? "已解锁" : "无效";
    const char *why = m->reason == BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM) ? "车机断开" :
                      m->reason == BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO) ? "连接超时" : "其他";
    event_log_add("ble", 'I', "微动断链前 0x23=%d 0x28=%d 0x32末帧=%s%s 原因%d(%s)",
                  m->primary.frames ? m->primary.level : -1, m->aux.frames ? m->aux.level : -1,
                  value, age, m->reason, why);
}

// Emit summaries on the worker, never from NimBLE callbacks. Repeated
// levels are common (several per second), so only log state transitions.
static void micro_diagnostics(const micro_view_t *m)
{
    static uintptr_t logged_link;
    static unsigned rejected;
    static bool aux_paused;
    static int lock;
    static micro_skip_t skipped;
    static uint8_t skipped_type;
    static int64_t logged_at;
    if (logged_link != m->link) {
        logged_link = m->link;
        rejected = 0;
        aux_paused = false;
        skipped = MICRO_SKIP_NONE;
        lock = -2;
        logged_at = 0;
    }
    if (m->aux_paused && !aux_paused) {
        aux_paused = true;
        event_log_add("ble", 'W', "微动 0x28 上报期间锁态中断，已续订 0x32，本次连接不再续订 0x28");
    }
    unsigned diff = m->rejected & ~rejected;
    if (diff) {
        rejected = m->rejected;
        if (diff & MICRO_SUB_23) event_log_add("ble", 'W', "微动 DK 0x23 疑似订阅被拒(0x60)，暂停该通道");
        if (diff & MICRO_SUB_28) event_log_add("ble", 'W', "微动 DK 0x28 疑似订阅被拒(0x60)，暂停该通道");
        if (diff & MICRO_SUB_32) event_log_add("ble", 'W', "微动 DK 锁态订阅疑似被拒(0x60)，本次连接不控车");
    }
    if (m->skipped && (m->skipped != skipped || m->skipped_type != skipped_type)) {
        skipped = m->skipped;
        skipped_type = m->skipped_type;
        event_log_add("ble", 'W', "微动 0x%02X 忽略 · %s", skipped_type, micro_skip_reason(skipped));
    }
    if (m->dropped) return; // The disconnect snapshot has the pre-drop value.
    car_view_t v;
    ble_vehicle_view(&v);
    int64_t now = now_ms();
    int live = m->lock_sent && v.link == m->link && v.connected &&
               ble_vehicle_stable(&v, m->after, now) && now - v.received_at <= CAR_PAIR_MS ?
               v.lock : CAR_UNKNOWN;
    if (now - m->started_at >= 3000 && (lock == -2 || (live != lock && now - logged_at >= 5000))) {
        lock = live;
        logged_at = now;
        char aux[36] = "";
        if (m->compat28)
            snprintf(aux, sizeof(aux), " 0x28=%u条(%d)", m->aux.frames, m->aux.frames ? m->aux.level : -1);
        event_log_add("ble", live == CAR_UNKNOWN ? 'W' : 'I',
            "微动%s 0x23=%u条(%d)%s 0x32=%u条 · %s",
            m->dk ? "新钥匙" : "老钥匙", m->primary.frames, m->primary.frames ? m->primary.level : -1,
            aux, v.frames,
            live == CAR_UNKNOWN ? "锁态未核实" : live == CAR_LOCKED ? "已锁定" : "已解锁");
    }
}

static int64_t service_micro(unsigned epoch)
{
    micro_view_t m;
    ble_micro_view(&m);
    bool compat28;
    int64_t phone = ble_monitor_micro_session(&compat28);
    bool uncertain = false, verified = false, refresh = false;
    const bool lock = m.candidate == CAR_UNLOCKED;
    int64_t deadline = m.pressed_at + MICRO_ACTION_MS;
    const char *outcome = NULL;
    if (!m.pressed_at || cancelled(micro_route.epoch) || epoch != micro_route.epoch) {
        outcome = "监听会话已变化，已取消";
    } else if (m.changed_after) {
        outcome = "锁态变化，已取消";
    } else if (m.lock_expired && m.invalid_after) {
        outcome = "暂存后收到无效锁态，已取消";
    } else if (now_ms() >= deadline) {
        outcome = m.lock_expired && m.resumed ? "重连未取得一致锁态，按键已超时" : "按键已超时，已取消";
    } else if (m.compat28 != compat28) {
        outcome = "微动模式已切换，已取消";
    } else if (m.phone_at != phone) {
        outcome = "手机不满足靠近条件，已取消";
    } else if (m.state == MICRO_RECONNECTING) {
        if (open_observation(epoch, deadline, true, m.dk, &micro_route, NULL) &&
            reports_available() && ble_micro_listen(request.id, m.dk, m.phone_at, now_ms(), true, m.compat28)) {
            ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &interval_event);
            if (subscribe_status(deadline, false, CAR_LOCK)) return now_ms() + 80;
            outcome = "重连后锁态订阅失败";
        } else outcome = "重连或重新鉴权失败";
    } else if (m.state != MICRO_LISTENING || m.link != request.id || !reports_available() || m.dropped) {
        outcome = m.dk && atomic_load(&dk_invalidated) ? "新钥匙鉴权会话失效" : "连接中断";
    } else if (m.lock_expired && !m.resumed) {
        // A fresh report on the old link must never authorize this press.
        refresh = true;
        outcome = "锁态已过期，未能重连复核";
    } else {
        if (ble_micro_repeat_lock(request.id, now_ms())) subscribe_status(deadline, false, CAR_LOCK);
        if (m.verifying) {
            car_view_t v;
            ble_vehicle_view(&v);
            car_verdict_t check = ble_vehicle_check(&v, request.id, lock, m.after, now_ms());
            if (check == CAR_MATCH) {
                verified = true;
                outcome = lock ? "已核验，重连时车门已锁定" : "已核验，重连时车门已解锁";
            } else if (check == CAR_OPPOSITE &&
                       ble_micro_can_resend(request.id, lock, m.phone_at, now_ms(), false)) {
                outcome = send_micro_once(m.dk, lock, epoch, true, &uncertain, &verified);
            } else if (now_ms() < m.second_at + MICRO_VERIFY_MS) return now_ms() + 80;
            else outcome = check == CAR_OPPOSITE ? "锁态未变，未满足补发条件" : "重连未核实门锁";
        } else {
            car_verdict_t check = ble_micro_recheck(request.id, lock, m.phone_at, now_ms(), false);
            if (check == CAR_UNVERIFIED) return now_ms() + 80;
            if (m.lock_expired && check == CAR_MATCH)
                event_log_add("ble", 'I', "微动重连 · 两条新锁态均与按下前一致");
            outcome = check == CAR_MATCH ? send_micro_once(m.dk, lock, epoch, false, &uncertain, &verified) :
                                          "锁态发生变化，未发送指令";
        }
    }
    // Log after the fast write, not in the short press-to-disconnect window.
    if (!m.resumed && m.state == MICRO_LISTENING && m.pressed_at)
        event_log_add("ble", 'I', "微动%s 0x%02X %s · 按下前%s，锁态距按下%lldms",
                      m.dk ? "新钥匙" : "老钥匙", m.source, m.first_event ? "首帧按下" : "松开→按下",
                      lock ? "已解锁" : "已锁定", (long long)(m.pressed_at - m.lock_at));
    bool clean = close_attempt(now_ms() + CLOSE_MAX_MS);
    if (!m.dk) set_stage("idle");
    ble_micro_view(&m);
    log_micro_drop(&m);
    // The only planned reconnect is for an expired pair before any write.
    // Unexpected disconnects still require remote termination or timeout.
    bool recoverable = m.reason == BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM) ||
                       m.reason == BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO);
    if (clean && (recoverable || (refresh && !m.dropped)) &&
        !(m.dk && atomic_load(&dk_invalidated)) && !cancelled(micro_route.epoch) &&
        ble_monitor_micro_phone() == m.phone_at &&
        ble_micro_resume(now_ms(), uncertain)) {
        if (m.lock_expired)
            event_log_add("ble", 'I', "微动按下已暂存 · 锁态过期，重连核实原锁态");
        else
            event_log_add("ble", 'I', "微动按下后断链，重连核实锁态 (原因%d)", m.reason);
        return now_ms();
    }
    if (m.lock_expired && !m.resumed && m.state == MICRO_LISTENING) {
        if (m.changed_after || m.invalid_after) outcome = "暂存后锁态变化或无效，已取消";
        else if (!clean) outcome = "原连接关闭失败，未重连";
        else if (m.dropped && !recoverable) outcome = "断链原因不允许重连，已取消";
    }
    if (!verified && m.resumed && m.verifying)
        event_log_add("ble", 'W', "微动重连 · 锁态未变%u/%u，%s", m.resend_samples, MICRO_RESEND_SAMPLES,
                      m.resend_blocked ? "锁态无效或变化，禁止补发" : "请确认实际门锁");
    event_log_add_critical("ctrl", verified ? 'I' : 'W', "微动%s%s · %s%s",
        lock ? "锁车" : "解锁", m.resend_claimed ? "（补发一次）" : "",
        m.claimed && m.verifying && !verified && !m.resend_claimed ? "首发已提交，未补发，请确认门锁 · " : "",
        outcome);
    ble_micro_clear();
    micro_route = (micro_route_t){0};
    ble_monitor_finish_micro(lock, verified, m.claimed);
    micro_next = now_ms() + 3000;
    return micro_next;
}

// Called only by the preconnect worker under link_mutex. Return -1 to
// continue the normal foreground/read/preconnect path.
static int64_t service_micro_listener(unsigned epoch)
{
    micro_view_t m;
    ble_micro_view(&m);
    unsigned read = atomic_load(&vehicle_read_state);
    bool idle = vehicle_operation_current() == VEHICLE_OP_IDLE &&
                read != READ_PENDING && read != READ_CONNECTING && read != READ_LISTENING &&
                !cancelled(epoch);
    bool compat28 = false;
    int64_t phone = idle ? ble_monitor_micro_session(&compat28) : 0;
    if (listener_retry.phone_at && (phone != listener_retry.phone_at || epoch != listener_retry.epoch ||
            compat28 != listener_retry.compat28 || cancelled(epoch)))
        listener_retry = (listener_retry_t){0};
    if (m.state == MICRO_LISTENING) {
        // The host publishes the disconnect snapshot before lowering car_connected.
        // Refresh it if the connection disappeared while checking phone eligibility.
        bool available = reports_available();
        if (!available && !m.dropped) ble_micro_view(&m);
        bool mode_changed = phone && m.compat28 != compat28;
        bool same = phone && !mode_changed && phone == m.phone_at && request.id == m.link &&
                    request.epoch == epoch && micro_route.epoch == epoch;
        // A remote disconnect may arrive in the same scheduling slice as
        // the press. Consume that edge before expiring the idle link.
        const char *refused = NULL;
        if (same && m.pressed_at && now_ms() < m.pressed_at + MICRO_FAST_SAMPLE_MS) {
            refused = ble_monitor_begin_micro(phone, compat28, m.candidate == CAR_UNLOCKED, m.pressed_at);
            if (!refused) {
                listener_retry = (listener_retry_t){0};
                return service_micro(epoch);
            }
        }
        if (same && !m.pressed_at && available && !m.dropped &&
            now_ms() < session.idle_deadline) {
            listener_progress(&m);
            micro_diagnostics(&m);
            uint8_t due = ble_micro_due(request.id, now_ms());
            if (due) {
                bool ok = subscribe_status(step_deadline(session.idle_deadline, 600), true, due);
                event_log_add("ble", ok ? 'I' : 'W', "微动%s 0x%02X %s",
                              due == CAR_AUX && !m.aux.sent_at ? "补订" : "续订", due,
                              ok ? "已写入" : "写入失败或监听已暂停");
            }
            return step_deadline(session.idle_deadline, 750);
        }
        bool failed_auth = m.dk && atomic_load(&dk_invalidated);
        log_micro_drop(&m);
        if (failed_auth)
            event_log_add("ble", 'W', "微动 DK 鉴权会话失效，停止监听并重新认证");
        else if (m.pressed_at) {
            const char *why = refused ? refused : !idle ? "其他任务占用或监听已取消" :
                              mode_changed ? "微动模式已切换" :
                              phone != m.phone_at ? "原手机已断开或不满足靠近条件" :
                              !same ? "监听会话已变化" :
                              now_ms() >= m.pressed_at + MICRO_FAST_SAMPLE_MS ? "按键事件已过期" : "控车任务忙";
            event_log_add("ble", 'W', "微动 0x%02X 按下已取消 · %s", m.source, why);
        } else if (m.dropped) {
            micro_diagnostics(&m);
            event_log_add("ble", 'W', "微动监听断链(原因%d)，%s，不控车", m.reason, micro_skip_reason(m.skipped));
        }
        ble_micro_clear();
        micro_route = (micro_route_t){0};
        bool clean = true;
        if (session.ready && request.id == m.link) {
            // Give a queued manual command the warm link, but retire passive
            // subscriptions promptly on departure, mode switch or expiry.
            if (idle || !reports_available()) {
                clean = close_attempt(now_ms() + CLOSE_MAX_MS);
                if (!m.dk) set_stage("idle");
            } else session.idle_deadline = step_deadline(session.idle_deadline, 1000);
        }
        if (same && clean && !failed_auth && !m.pressed_at && m.dropped && !m.rejected &&
            temporary_link_error(m.reason) && listener_eligible(phone, epoch, compat28))
            return retry_listener(phone, epoch, m.dk, compat28, m.dropped_at);
        listener_retry = (listener_retry_t){0};
        micro_next = now_ms() + (failed_auth ? 15000 : m.dropped ? 3000 : 500);
        // No fresh phone event is required to wake the background worker.
        return (same || mode_changed) && !cancelled(epoch) ? micro_next : -1;
    }
    if (!phone || m.state != MICRO_IDLE) return -1;
    int64_t due = listener_retry.due > micro_next ? listener_retry.due : micro_next;
    if (now_ms() < due) {
        expire_session(now_ms() + CLOSE_MAX_MS);
        return session.ready && session.idle_deadline < due ? session.idle_deadline : due;
    }
    byd_legacy_config_status_t cfg;
    byd_legacy_get_config(&cfg);
    byd_key_family_t family = byd_key_active(&cfg);
    bool dk = family == BYD_KEY_DK;
    if (listener_retry.phone_at && listener_retry.dk != dk) listener_retry = (listener_retry_t){0};
    if (!dk && (family != BYD_KEY_LEGACY || !cfg.ready || cfg.mode == BYD_CLOUD_ONLY)) return -1;
    if (!link_available() || ble_monitor_pairing()) return now_ms() + 1000;
    int64_t deadline = now_ms() + SESSION_MS;
    expire_session(now_ms() + CLOSE_MAX_MS);
    bool transient;
    if (open_observation(epoch, deadline, true, dk, NULL, &transient) &&
        listener_eligible(phone, epoch, compat28) &&
        ble_micro_listen(request.id, dk, phone, now_ms(), false, compat28)) {
        micro_route = (micro_route_t){.peer = request.peer, .dk = dk, .epoch = request.epoch,
            .first_id = request.id, .dk_handles = session.dk_handles, .with_response = session.with_response};
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &interval_event);
        int64_t limit = deadline - CLOSE_RESERVE_MS;
        bool primary = subscribe_status(limit, true, CAR_PRIMARY);
        // Isolate DK's untagged negative subscription responses. Poll for
        // foreground ownership during the gap rather than sleeping through it.
        int64_t until = now_ms() + (dk ? MICRO_SUB_REPLY_MS + 50 : 65);
        while (now_ms() < until && vehicle_operation_current() == VEHICLE_OP_IDLE &&
               reports_available() && !cancelled(epoch) && delay_with_budget(35, limit)) {}
        if (now_ms() >= until && subscribe_status(limit, true, CAR_LOCK) && reports_available() &&
            listener_eligible(phone, epoch, compat28)) {
            if (!primary) event_log_add("ble", 'W', "微动 0x23 写入失败，%s",
                                        compat28 ? "等待补订 0x28" : "稍后重试 0x23");
            session.idle_deadline = dk ? now_ms() + RESIDENCE_MS : session.hard_deadline;
            return now_ms() + 750;
        }
    }
    // A new link can drop while either initial subscription is being written.
    ble_micro_view(&m);
    if (m.dropped && !m.rejected && !m.pressed_at && temporary_link_error(m.reason))
        transient = true;
    if (dk && atomic_load(&dk_invalidated)) transient = false;
    ble_micro_clear();
    micro_route = (micro_route_t){0};
    bool clean = close_attempt(now_ms() + CLOSE_MAX_MS);
    if (!dk) set_stage("idle");
    bool eligible = listener_eligible(phone, epoch, compat28);
    if (transient && clean && eligible)
        return retry_listener(phone, epoch, dk, compat28, m.dropped_at);
    listener_retry = (listener_retry_t){0};
    micro_next = now_ms() + (eligible ? 15000 : 1000);
    if (eligible)
        event_log_add("ble", 'W', "微动监听未就绪，请检查车机连接、钥匙及锁态订阅");
    return micro_next;
}

// The HTTP task only admits work. The existing worker owns link_mutex and
// all radio transitions, including closing an ordinary preconnected session.
bool byd_ble_start_diag(unsigned group, unsigned trial)
{
    if (group >= DIAG_GROUPS || trial > DIAG_SECOND || xSemaphoreTake(link_mutex, 0) != pdTRUE) return false;
    unsigned read = atomic_load(&vehicle_read_state);
    bool ok = false;
    if (read != READ_PENDING && read != READ_CONNECTING && read != READ_LISTENING &&
        link_available() && !ble_monitor_pairing()) {
        vehicle_operation_t owner = vehicle_operation_try_acquire(VEHICLE_OP_MICRO_DIAG);
        if (owner == VEHICLE_OP_IDLE || owner == VEHICLE_OP_MICRO_DIAG) {
            byd_legacy_config_status_t cfg;
            byd_legacy_get_config(&cfg);
            byd_key_family_t family = byd_key_active(&cfg);
            bool dk = family == BYD_KEY_DK;
            if (dk || (family == BYD_KEY_LEGACY && cfg.ready && cfg.mode != BYD_CLOUD_ONLY))
                ok = micro_diag_queue(group, (diag_trial_t)trial, dk, now_ms());
            if (ok) {
                if (owner == VEHICLE_OP_IDLE) ble_monitor_diag_boundary(false);
                release_idle_listener();
                micro_route = (micro_route_t){0};
            } else if (owner == VEHICLE_OP_IDLE) {
                vehicle_operation_release(VEHICLE_OP_MICRO_DIAG);
            }
        }
    }
    xSemaphoreGive(link_mutex);
    if (ok) byd_legacy_preconnect_wake();
    return ok;
}

bool byd_ble_stop_diag(void)
{
    if (!micro_diag_stop()) return false;
    // A connection attempt may be blocked waiting for the host. Interrupt
    // that wait without treating it as a user request to disable preconnect.
    yield_background_link();
    byd_legacy_preconnect_wake();
    return true;
}

static int64_t release_diag(void)
{
    ble_micro_clear();
    micro_next = now_ms() + MICRO_GAP_MS;
    micro_diag_release();
    ble_monitor_diag_boundary(true);
    event_log_add("ble", 'I', "微动诊断结束，已恢复原设置");
    return now_ms() + 1;
}

static int64_t finish_diag(diag_outcome_t outcome)
{
    micro_diag_freeze(outcome, now_ms());
    bool clean = close_attempt(now_ms() + CLOSE_MAX_MS) && link_available();
    if (!request.dk) set_stage("idle");
    ble_vehicle_reset();
    micro_diag_pause(clean, now_ms());
    diag_info_t info;
    diag_result_t r;
    micro_diag_info(&info);
    micro_diag_result(info.group, &r);
    char group = 'A' + info.group;
    if (r.drop_at) {
        event_log_add("ble", 'W', "微动诊断 %c 第%lldms断链，原因%d，0x23/28/32 共%u/%u/%u条",
                      group, (long long)(r.drop_at - r.start_at), r.reason,
                      r.primary.frames, r.aux.frames, r.lock.frames);
    } else {
        const char *why = !clean ? "连接清理超时" : r.outcome == DIAG_HELD ? "观察期未断链" :
                          r.outcome == DIAG_CANCELLED ? "已停止" : r.outcome == DIAG_REFUSED ? "疑似订阅被拒" :
                          r.outcome == DIAG_WRITE_FAILED ? "订阅失败" : r.outcome == DIAG_AUTH_LOST ?
                          "认证已失效" : r.outcome == DIAG_LOST ? "连接不可用" : "建连或认证未完成";
        event_log_add("ble", clean && r.outcome == DIAG_HELD ? 'I' : 'W',
                      "微动诊断 %c %s，0x23/28/32 共%u/%u/%u条", group, why,
                      r.primary.frames, r.aux.frames, r.lock.frames);
    }
    if (r.refused || r.outcome == DIAG_WRITE_FAILED) {
        uint8_t type = r.attempted ? micro_diag_type(info.group, r.attempted - 1) : 0;
        if (type) event_log_add("ble", 'W', "微动诊断 %c · 0x%02X %s，停止本轮",
                                group, type, r.refused ? "疑似拒绝订阅(0x60)" : "未写入");
    } else if (r.notices || r.compare.frames) {
        event_log_add("ble", 'I', "微动诊断 %c · 0x25 通知%u条，0x36 对照%u条，仅记录",
                      group, r.notices, r.compare.frames);
    }
    // Keep the guard across manual group changes. It expires even if the
    // phone disappears. Polling the results never extends this deadline.
    if (info.stopping || !clean) return release_diag();
    return info.deadline;
}

// Only the diagnostic worker can request the comparison status. The ordinary
// subscription allowlist and the production switch decoder stay unchanged.
static bool write_diag_status(uint8_t type)
{
    if (vehicle_operation_current() != VEHICLE_OP_MICRO_DIAG || !reports_available() ||
        !micro_diag_prepare(request.id, type)) return false;
    int64_t deadline = now_ms() + HOST_WRITE_MS + 100;
    if (type != DIAG_COMPARE) return write_status_report(type, deadline, false);
    uint8_t frame[BYD_FRAME_LEN];
    bool made = request.dk ? byd_dk_diag_status36(&session.dk, frame) :
                             byd_legacy_diag_status36(session.seed, frame);
    bool ok = made && write_frame(session.conn, session.tx, frame, sizeof(frame), deadline);
    mbedtls_platform_zeroize(frame, sizeof(frame));
    return ok;
}

static int64_t service_diag(unsigned epoch)
{
    diag_info_t info;
    diag_result_t r;
    micro_diag_info(&info);
    if (info.phase == DIAG_PAUSE)
        return info.stopping || now_ms() >= info.deadline ? release_diag() : info.deadline;
    if (info.stopping) return finish_diag(DIAG_CANCELLED);
    micro_diag_result(info.group, &r);
    if (info.phase == DIAG_QUEUED) {
        if (!close_attempt(now_ms() + CLOSE_MAX_MS) || !link_available())
            return finish_diag(DIAG_CLEANUP);
        if (!request.dk) set_stage("idle");
        micro_diag_opening();
        micro_diag_info(&info);
        if (info.stopping) return finish_diag(DIAG_CANCELLED);
        int64_t deadline = now_ms() + SESSION_MS;
        const char *trial = r.trial == DIAG_BLANK ? "空白对照" : r.trial == DIAG_FIRST ? "第1轮" :
                            r.trial == DIAG_SECOND ? "第2轮" : "单次";
        event_log_add("ble", 'I', "微动诊断 %c · %s %s，独立连接，只读", 'A' + info.group,
                      r.dk ? "新钥匙" : "老钥匙", trial);
        if (!open_observation(epoch, deadline, true, r.dk, NULL, NULL) ||
            !micro_diag_attach(request.id, now_ms())) return finish_diag(DIAG_OPEN_FAILED);
        // Same settle time for all groups. Only the group's explicit plan,
        // no interval request, renewal, retry, lock read-back or control.
        if (!delay_with_budget(DIAG_SETTLE_MS, now_ms() + DIAG_SETTLE_MS + 1000) ||
            !reports_available()) return finish_diag(r.dk && atomic_load(&dk_invalidated) ?
                                                       DIAG_AUTH_LOST : DIAG_LOST);
        micro_diag_info(&info);
        if (info.stopping) return finish_diag(DIAG_CANCELLED);
        for (unsigned i = 0; i < DIAG_WRITES; ++i) {
            uint8_t type = micro_diag_type(info.group, i);
            if (!type) break;
            // DK negative replies are untagged. Separate the requests just
            // like the normal listener and stop on the first failed step.
            if (i) {
                unsigned gap = r.dk ? MICRO_SUB_REPLY_MS + 50 : 65;
                if (!delay_with_budget(gap, now_ms() + gap + 1000) || !reports_available())
                    return finish_diag(r.dk && atomic_load(&dk_invalidated) ? DIAG_AUTH_LOST : DIAG_LOST);
            }
            if (!write_diag_status(type))
                return finish_diag(r.dk && atomic_load(&dk_invalidated) ? DIAG_AUTH_LOST : DIAG_WRITE_FAILED);
        }
        if (!micro_diag_observe(request.id, now_ms())) return finish_diag(DIAG_WRITE_FAILED);
        micro_diag_info(&info);
    }
    // Only a completed observation earns "held". A host reset, refusal or
    // authentication loss cannot turn into an apparent successful baseline.
    micro_diag_result(info.group, &r);
    if (r.drop_at) return finish_diag(DIAG_DROP);
    if (r.refused) return finish_diag(DIAG_REFUSED);
    if (r.dk && atomic_load(&dk_invalidated)) return finish_diag(DIAG_AUTH_LOST);
    if (!reports_available() || info.phase != DIAG_OBSERVE) return finish_diag(DIAG_LOST);
    struct ble_gap_conn_desc desc;
    if (!ble_gap_conn_find(session.conn, &desc)) micro_diag_interval(request.id, desc.conn_itvl);
    if (now_ms() >= info.deadline) return finish_diag(DIAG_HELD);
    return step_deadline(info.deadline, 500);
}

// Foreground commands have priority over opening another idle session.
static int64_t service_preconnect(void)
{
    unsigned epoch = atomic_load(&disconnect_epoch);
    if (vehicle_operation_current() == VEHICLE_OP_MICRO_DIAG) return service_diag(epoch);
    if (vehicle_operation_current() == VEHICLE_OP_MICRO) return service_micro(epoch);
    int64_t next = service_micro_listener(epoch);
    if (next >= 0) return next;
    // A just-queued lock can still use the warm link. Do not extend the
    // idle deadline during an unrelated, potentially slow cloud operation.
    bool foreground = vehicle_operation_current() == VEHICLE_OP_CONTROL;
    if (!foreground && atomic_exchange(&retire_idle_link, false) && session.ready)
        session.idle_deadline = 0;
    expire_session(now_ms() + CLOSE_MAX_MS);
    if (atomic_load(&vehicle_read_state) == READ_PENDING) return service_vehicle_read(epoch);
    if (session.ready) {
        return foreground && atomic_load(&retire_idle_link) ?
               step_deadline(session.idle_deadline, 500) : session.idle_deadline;
    }
    uint32_t pause_generation;
    bool allow_dk;
    uint32_t presence = ble_monitor_preconnect_session(&pause_generation, &allow_dk);
    if (!presence || presence == attempted_presence || presence == atomic_load(&suppressed_presence) ||
            cancelled(epoch)) return 0;
    if (vehicle_operation_current() != VEHICLE_OP_IDLE) return now_ms() + 500;

    byd_legacy_config_status_t config;
    byd_legacy_get_config(&config);
    if (byd_key_active(&config) == BYD_KEY_DK) {
        if (!allow_dk) return 0;
        if (!link_available()) return now_ms() + CLOSE_MAX_MS;
        int64_t deadline = now_ms() + SESSION_MS;
        byd_dk_result_t out = {.stage = "connect", .message = "dk_not_configured"};
        byd_ble_result_t result = open_dk_session(deadline - CLOSE_RESERVE_MS, epoch, NULL, &out, NULL);
        if (out.status != BLE_HS_EBUSY && !cancelled(epoch)) attempted_presence = presence;
        if (result == BLE_CTRL_OK && atomic_load(&car_connected) && !cancelled(epoch)) {
            return session.idle_deadline;
        }
        close_attempt(deadline);
        return out.status == BLE_HS_EBUSY ? now_ms() + CLOSE_MAX_MS : 0;
    }
    if (!config.ready || !config.preconnect || config.mode == BYD_CLOUD_ONLY) return 0;
    int64_t start = now_ms();
    if (start < preconnect_after_ms) return preconnect_after_ms;
    if (!link_available()) return start + CLOSE_MAX_MS;

    request.epoch = epoch;
    request.dk = false;
    int64_t deadline = start + SESSION_MS;
    byd_legacy_key_t key;
    attempt_t attempt = {.reason = "ble_not_ready"};
    event_log_add("ble", 'I', "preconn start");
    byd_ble_result_t result = BLE_CTRL_FAIL_BEFORE_TX;
    if (open_key(&key, &attempt, false)) {
        request.peer.type = key.car_addr_type;
        memcpy(request.peer.val, key.car_mac, sizeof(request.peer.val));
        result = open_session(&key, deadline - CLOSE_RESERVE_MS, &attempt, true, NULL);
        byd_legacy_close_key();
    }
    mbedtls_platform_zeroize(&key, sizeof(key));
    // The host can reject scan start if Wi-Fi or OTA suspended it after eligibility was checked.
    uint32_t last_pause_generation;
    uint32_t eligible_presence = ble_monitor_preconnect_session(&last_pause_generation, NULL);
    bool scan_deferred = result == BLE_CTRL_FAIL_BEFORE_TX &&
                         (pause_generation != last_pause_generation ||
                          (attempt.rc == BLE_HS_EBUSY && strcmp(attempt.reason, "ble_connect") == 0));
    if (!scan_deferred && !cancelled(epoch)) attempted_presence = presence;
    if (result == BLE_CTRL_OK && atomic_load(&car_connected) && !cancelled(epoch)) {
        hold_session();
        event_log_add("ble", 'I', "preconn ready ms=%lld", (long long)(now_ms() - start));
        return session.idle_deadline;
    }
    close_attempt(deadline);
    if (scan_deferred) {
        set_stage("idle");
        return eligible_presence ? now_ms() + CLOSE_MAX_MS : 0;
    }
    if (result == BLE_CTRL_AUTH_REJECTED) {
        auth_rejected_ms = now_ms();
        auth_rejected_presence = presence;
        auth_rejected_epoch = epoch;
    }
    if (!cancelled(epoch)) {
        preconnect_after_ms = now_ms() + PRECONNECT_COOLDOWN_MS;
        event_log_add_critical("ble", 'W', "preconn failed %s(rc=%d) cached=%d",
                               result == BLE_CTRL_OK ? "ble_link_unavailable" : attempt.reason,
                               attempt.rc, attempt.cached);
    }
    set_stage("idle");
    return 0;
}

static void preconnect_worker(void *arg)
{
    (void)arg;
    TickType_t wait = portMAX_DELAY;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, wait);
        xSemaphoreTake(link_mutex, portMAX_DELAY);
        atomic_store(&preconnect_phase, PRECONNECT_RUNNING);
        int64_t next = service_preconnect();
        atomic_store(&preconnect_phase, PRECONNECT_IDLE);
        xSemaphoreGive(link_mutex);
        int64_t remaining = next - now_ms();
        wait = !next ? portMAX_DELAY : remaining > 0 ? pdMS_TO_TICKS(remaining) + 1 : 0;
    }
}

bool byd_legacy_begin_settings(void)
{
    if (xSemaphoreTake(link_mutex, 0) != pdTRUE) {
        byd_legacy_disconnect();
        if (xSemaphoreTake(link_mutex, pdMS_TO_TICKS(CLOSE_MAX_MS)) != pdTRUE) return false;
    }
    release_idle_listener();
    return true;
}

void byd_legacy_end_settings(void)
{
    expire_session(now_ms() + CLOSE_MAX_MS);
    xSemaphoreGive(link_mutex);
    byd_legacy_preconnect_wake();
}

// The OTA task owns link_mutex until it calls byd_legacy_end_settings() or restarts.
bool byd_legacy_pause_preconnect(void)
{
    if (!byd_legacy_begin_settings()) return false;
    if (session.ready) {
        byd_legacy_disconnect();
        expire_session(now_ms() + CLOSE_MAX_MS);
    }
    if (link_available() && !atomic_load(&car_connected)) return true;
    byd_legacy_end_settings();
    return false;
}

static byd_ble_result_t run_legacy(sequence_t *seq, uint8_t cmd, const ble_auto_request_t *automatic, const char *action,
                                    const char **reason, uint8_t *reject_code)
{
    const char *ac_result = NULL;
    int64_t start = now_ms();
    int64_t deadline = start + SESSION_MS;
    int64_t work_deadline = deadline - CLOSE_RESERVE_MS;
    byd_ble_result_t result = BLE_CTRL_FAIL_BEFORE_TX;
    unsigned epoch = seq ? seq->epoch : atomic_load(&disconnect_epoch);
    byd_legacy_key_t key;
    attempt_t attempt = {.reason = "ble_not_ready"};
    bool hit = false, logged = false;
    unsigned retry = 0;
    *reject_code = 0;
    xSemaphoreTake(progress_mutex, portMAX_DELAY);
    progress.busy = true;
    progress.last_channel = "ble";
    progress.last_error = "";
    xSemaphoreGive(progress_mutex);

    if (!byd_unlock_command(cmd) && cmd != BYD_CMD_LOCK && !byd_extra_command(cmd)) {
        result = BLE_CTRL_CANCELLED;
        attempt.reason = "invalid_action";
        goto finish;
    }
    bool waited = !seq && xSemaphoreTake(link_mutex, 0) != pdTRUE;
    if (waited) {
        if (!take_foreground_link(deadline)) {
            result = BLE_CTRL_CANCELLED;
            attempt.reason = "ble_radio_busy";
            goto finish;
        }
    }
    release_idle_listener();
    const uint8_t *probe_type = seq ? seq->probe_type : NULL;
    if (!probe_type) expire_session(deadline);
    if ((waited && auth_rejected_ms >= start) || (automatic && auth_rejected_epoch == epoch &&
            auth_rejected_presence == automatic->presence_session && auth_rejected_ms >= 0)) {
        result = BLE_CTRL_AUTH_REJECTED;
        attempt.reason = "ble_auth_fail";
        goto unlock;
    }
    if (cancelled(epoch)) {
        result = BLE_CTRL_CANCELLED;
        attempt.reason = "ble_cancelled";
        goto unlock;
    }
    if (ble_monitor_pairing() || !link_available() || now_ms() >= work_deadline) {
        attempt.reason = "ble_radio_busy";
        goto unlock;
    }
    if (session.ready && request.dk) {
        if (!close_attempt(deadline)) goto unlock;
    }
    if (!open_key(&key, &attempt, probe_type != NULL)) {
        close_attempt(deadline);
        goto unlock;
    }
    byd_legacy_config_status_t config;
    byd_legacy_get_config(&config);
    if (session.ready) {
        attempt.cached = session.cached;
        result = send_control(seq, &key, cmd, automatic, action, work_deadline, &attempt, reject_code);
        hit = result == BLE_CTRL_OK || result == BLE_CTRL_TX_NO_ACK || result == BLE_CTRL_REJECTED;
        if (result != BLE_CTRL_FAIL_BEFORE_TX) goto complete;
        bool clean = close_attempt(deadline);
        if (!clean) goto complete;
        log_attempt(&attempt, result, *reject_code, 0, true, now_ms() - start, seq != NULL);
    }

    request.epoch = epoch;
    request.dk = false;
    request.peer.type = probe_type ? *probe_type : key.car_addr_type;
    memcpy(request.peer.val, key.car_mac, sizeof(request.peer.val));
    for (;;) {
        attempt = (attempt_t){.reason = "ble_cancelled"};
        if (cancelled(epoch) || (automatic && !ble_monitor_can_submit_auto(automatic, action, &attempt.reason))) {
            result = BLE_CTRL_CANCELLED;
            break;
        }
        result = open_session(&key, work_deadline, &attempt, !probe_type, NULL);
        if (result == BLE_CTRL_OK) {
            result = send_control(seq, &key, cmd, automatic, action, work_deadline, &attempt, reject_code);
        }
        if (seq || result != BLE_CTRL_FAIL_BEFORE_TX || !attempt.retryable || retry ||
                work_deadline - now_ms() <= RETRY_MIN_MS) break;
        if (!close_attempt(deadline) || !delay_with_budget(RETRY_DELAY_MS, work_deadline)) break;
        log_attempt(&attempt, result, *reject_code, retry++, false, now_ms() - start, seq != NULL);
    }
complete:
    if (result == BLE_CTRL_FAIL_BEFORE_TX && cancelled(epoch)) {
        result = BLE_CTRL_CANCELLED;
        attempt.reason = "ble_cancelled";
    }
    if (automatic && automatic->lock && cmd == BYD_CMD_LOCK &&
        result == BLE_CTRL_REJECTED && *reject_code == LOCK_REJECTED_41)
        result = retry_lock_41(seq, &key, automatic, work_deadline, &attempt.reason, reject_code);
    if (!seq && cmd == BYD_CMD_UNLOCK && result == BLE_CTRL_OK)
        ac_result = unlock_ac(automatic, attempt.reason, &key, work_deadline);
    bool regular_hold = !seq && !byd_extra_command(cmd) && result == BLE_CTRL_OK && config.preconnect;
    if ((regular_hold || keep_link(seq, result)) && !cancelled(epoch) &&
            atomic_load(&car_connected) && now_ms() < session.hard_deadline) {
        uint32_t presence = atomic_load(&observed_presence);
        if (presence) attempted_presence = presence;
        hold_session();
    } else {
        close_attempt(probe_type ? now_ms() + CLOSE_MAX_MS : deadline);
    }
    byd_legacy_close_key();
unlock:
    if (!session.ready) set_stage("idle");
    log_attempt(&attempt, result, *reject_code, retry, hit, now_ms() - start, seq != NULL);
    logged = true;
    if (!seq) {
        xSemaphoreGive(link_mutex);
        byd_legacy_preconnect_wake();
    }
finish:
    if (!logged) log_attempt(&attempt, result, *reject_code, retry, hit, now_ms() - start, seq != NULL);
    if (seq) {
        seq->cached = attempt.cached;
        seq->preconn = hit;
    }
    *reason = attempt.reason;
    mbedtls_platform_zeroize(&key, sizeof(key));
    xSemaphoreTake(progress_mutex, portMAX_DELAY);
    progress.busy = false;
    progress.preconn_hit = hit;
    progress.auto_ac_result = ac_result;
    progress.cached = attempt.cached;
    progress.last_error = result == BLE_CTRL_OK ? "" : *reason;
    progress.last_ms = now_ms() - start;
    xSemaphoreGive(progress_mutex);
    return result;
}

byd_ble_result_t byd_legacy_execute(uint8_t cmd, const ble_auto_request_t *automatic, const char *action,
                                    const char **reason, uint8_t *reject_code)
{
    return run_legacy(NULL, cmd, automatic, action, reason, reject_code);
}

static const char *step_label(byd_command_t cmd)
{
    switch (cmd) {
    case BYD_CMD_AC_ON: return "开空调";
    case BYD_CMD_POWER_OFF_ALT:
    case BYD_CMD_POWER_OFF: return "熄火";
    case BYD_CMD_LOCK: return "锁车";
    default: return "关车窗";
    }
}

static const char *step_source(const ble_auto_request_t *automatic)
{
    return !automatic ? "实测" : automatic->boot ? "BOOT" : "自动";
}

static void log_step_result(const sequence_t *seq, byd_key_family_t family, byd_command_t cmd,
                            const ble_auto_request_t *automatic,
                            byd_ble_result_t result, uint8_t status, const char *reason, int64_t elapsed)
{
    char detail[40];
    if (result == BLE_CTRL_OK || result == BLE_CTRL_REJECTED) {
        // Both E5 parsers require the echoed opcode to match cmd before returning status.
        snprintf(detail, sizeof(detail), "opcode=%02X status=%02X ack=%lld", cmd, status, (long long)seq->ack_ms);
    } else {
        // Keep full reason tokens (e.g. ble_connect_timeout) for the log viewer.
        snprintf(detail, sizeof(detail), "cmd=%02X rc=%d %.24s", cmd, result, reason);
    }
    const char *label = "";
    if (result == BLE_CTRL_OK) {
        if (!strcmp(reason, "ble_status_confirmed")) label = "门锁状态已核实 ";
        else if (!strcmp(reason, "ble_status_mismatch")) label = "门锁状态不符 ";
        else label = "收到回执，未核实 ";
    }
    event_log_add_critical("ctrl", result == BLE_CTRL_OK && !strcmp(reason, "ble_status_confirmed") ? 'I' : 'W',
                           "%s %s %s %s%s cached=%d preconn=%d ms=%lld",
                           step_source(automatic), byd_key_family_name(family), step_label(cmd),
                           label,
                           detail, seq->cached, seq->preconn, (long long)elapsed);
}

static byd_ble_result_t sequence_step(byd_key_family_t family, sequence_t *seq, byd_command_t cmd,
                                      const ble_auto_request_t *automatic, const char **reason, uint8_t *status)
{
    *status = 0;
    seq->cached = seq->preconn = false;
    seq->ack_ms = 0;
    int64_t started = now_ms();
    if (cmd == BYD_CMD_LOCK && automatic && automatic->verify_before_lock)
        event_log_add("ctrl", 'I', "微动曾锁车，%s时重新读取门锁", automatic->boot ? "BOOT 上锁" : "远离");
    else
        event_log_add("ctrl", 'I', "%s %s 蓝牙%s cmd=%02X", step_source(automatic),
                      byd_key_family_name(family), step_label(cmd), cmd);
    byd_ble_result_t result;
    if (family == BYD_KEY_DK) {
        byd_dk_result_t out;
        result = run_dk(seq, cmd, automatic, "lock", &out, status);
        *reason = out.message;
    } else {
        result = run_legacy(seq, cmd, automatic, "lock", reason, status);
    }
    if (cmd == BYD_CMD_LOCK && seq->lock_skipped)
        event_log_add_critical("ctrl", 'I', "%s复查 · 两条新锁态确认已锁，跳过重复锁车",
                               automatic && automatic->boot ? "BOOT " : "远离");
    else
        log_step_result(seq, family, cmd, automatic, result, *status, *reason, now_ms() - started);
    return result;
}

static byd_ble_result_t execute_plan(byd_key_family_t family, const ble_auto_request_t *automatic,
                                     byd_command_t primary, const char **reason, uint8_t *status)
{
    int64_t started = now_ms();
    sequence_t seq = {.epoch = atomic_load(&disconnect_epoch)};
    *status = 0;
    if (family != BYD_KEY_LEGACY && family != BYD_KEY_DK) {
        *reason = "ble_not_ready";
        log_step_result(&seq, family, primary, automatic, BLE_CTRL_FAIL_BEFORE_TX, 0, *reason, now_ms() - started);
        return BLE_CTRL_FAIL_BEFORE_TX;
    }
    if (!take_foreground_link(started + SESSION_MS)) {
        *reason = "ble_radio_busy";
        log_step_result(&seq, family, primary, automatic, BLE_CTRL_CANCELLED, 0, *reason, now_ms() - started);
        return BLE_CTRL_CANCELLED;
    }
    bool preconnected = session.ready && request.dk == (family == BYD_KEY_DK) &&
                        atomic_load(&car_connected) && !cancelled(request.epoch) &&
                        now_ms() < session.idle_deadline && (!request.dk || !atomic_load(&dk_invalidated));
    const char *extra_reason;
    uint8_t extra_status;
    if (automatic && automatic->power_cmd) {
        seq.keep = true;
        sequence_step(family, &seq, automatic->power_cmd, automatic, &extra_reason, &extra_status);
        if (automatic->lock_step_ms) vTaskDelay(pdMS_TO_TICKS(automatic->lock_step_ms));
    }
    seq.keep = automatic && automatic->window_cmd;
    byd_ble_result_t result = sequence_step(family, &seq, primary, automatic, reason, status);
    // Only the primary result reaches the router, including its pre-TX fallback decision.
    if (seq.keep && result == BLE_CTRL_OK && strcmp(*reason, "ble_status_mismatch")) {
        seq.keep = false;
        if (automatic->lock_step_ms) vTaskDelay(pdMS_TO_TICKS(automatic->lock_step_ms));
        sequence_step(family, &seq, automatic->window_cmd, automatic, &extra_reason, &extra_status);
    }
    uint32_t presence = atomic_load(&observed_presence);
    if (presence) attempted_presence = presence;
    close_attempt(now_ms() + CLOSE_MAX_MS);
    // A window attempt must not replace the primary command's diagnostics.
    xSemaphoreTake(progress_mutex, portMAX_DELAY);
    progress.preconn_hit = preconnected;
    progress.last_error = result == BLE_CTRL_OK ? "" : *reason;
    progress.last_ms = now_ms() - started;
    xSemaphoreGive(progress_mutex);
    xSemaphoreGive(link_mutex);
    byd_legacy_preconnect_wake();
    return result;
}

byd_ble_result_t byd_ble_auto_lock(byd_key_family_t family, const ble_auto_request_t *automatic,
                                    const char **reason, uint8_t *status)
{
    if (!automatic || (automatic->power_cmd && !byd_power_command(automatic->power_cmd)) ||
            (automatic->window_cmd && automatic->window_cmd != BYD_CMD_CLOSE_WINDOWS &&
                       automatic->window_cmd != BYD_CMD_CLOSE_WINDOWS_ALT)) {
        *reason = "invalid_action";
        return BLE_CTRL_CANCELLED;
    }
    return execute_plan(family, automatic, BYD_CMD_LOCK, reason, status);
}

byd_ble_result_t byd_ble_probe_unlock(byd_key_family_t family, uint8_t car_addr_type,
                                      const char **reason, uint8_t *status)
{
    *status = 0;
    if (car_addr_type > 1 || (family != BYD_KEY_LEGACY && family != BYD_KEY_DK)) {
        *reason = "invalid_action";
        return BLE_CTRL_CANCELLED;
    }
    int64_t started = now_ms();
    uint8_t type = car_addr_type ? BLE_ADDR_RANDOM : BLE_ADDR_PUBLIC;
    sequence_t seq = {.epoch = atomic_load(&disconnect_epoch), .probe_type = &type};
    *reason = "ble_radio_busy";
    if (!take_foreground_link(started + SESSION_MS)) return BLE_CTRL_CANCELLED;

    release_idle_listener();
    // Close directly, without expiring a cached idle link as suspect or advancing
    // disconnect_epoch (which also scopes the normal preconnect auth cooldown).
    byd_ble_result_t result = BLE_CTRL_FAIL_BEFORE_TX;
    if (!close_attempt(now_ms() + CLOSE_MAX_MS) || !link_available()) {
        *reason = "ble_disconnect_timeout";
    } else if (family == BYD_KEY_DK) {
        byd_dk_result_t out;
        result = run_dk(&seq, BYD_CMD_UNLOCK, NULL, "unlock", &out, status);
        *reason = out.message;
    } else {
        result = run_legacy(&seq, BYD_CMD_UNLOCK, NULL, "unlock", reason, status);
    }
    // seq.keep is false, so both executors close before releasing ownership.
    uint32_t presence = atomic_load(&observed_presence);
    if (presence) attempted_presence = presence;
    xSemaphoreGive(link_mutex);
    byd_legacy_preconnect_wake();
    bool verified = result == BLE_CTRL_OK && !strcmp(*reason, "ble_status_confirmed");
    const char *detail = result != BLE_CTRL_OK ? *reason : verified ? "已核验，车门已解锁" :
                         !strcmp(*reason, "ble_status_mismatch") ? "收到回执，车门仍锁定" :
                         "收到回执，门锁未核实";
    event_log_add("ctrl", verified ? 'I' : 'W', "解锁测试 %s %s %s status=%02X %lldms",
                  byd_key_family_name(family), car_addr_type ? "随机" : "公开", detail, *status,
                  (long long)(now_ms() - started));
    return result;
}
void byd_legacy_ble_init(void)
{
    ble_vehicle_reset();
    events = xQueueCreate(16, sizeof(link_event_t));
    closed = xSemaphoreCreateBinary();
    written = xSemaphoreCreateBinary();
    progress_mutex = xSemaphoreCreateMutex();
    link_mutex = xSemaphoreCreateMutex();
    configASSERT(events && closed && written && progress_mutex && link_mutex);
    BaseType_t created = xTaskCreate(preconnect_worker, "byd_preconn", 6144, NULL, 3, &preconnect_task);
    configASSERT(created == pdPASS);
}

void byd_legacy_ble_host_ready(void)
{
    phone_store_read = ble_hs_cfg.store_read_cb;
    ble_hs_cfg.store_read_cb = read_bond;
    ble_npl_event_init(&start_event, start_on_host, NULL);
    ble_npl_event_init(&stop_event, stop_on_host, NULL);
    ble_npl_event_init(&write_event, write_on_host, NULL);
    ble_npl_event_init(&interval_event, micro_interval_on_host, NULL);
    ble_npl_callout_init(&close_watchdog, nimble_port_get_dflt_eventq(), close_timeout, NULL);
}
#endif
