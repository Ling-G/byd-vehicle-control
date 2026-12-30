#include "sdkconfig.h"

#if CONFIG_QCBY_VEHICLE_STATUS
#include "ble_monitor.h"
#include "ble_vehicle.h"
#include "byd_legacy_ble.h"
#include "byd_ble_dk.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "event_log.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "local_admin.h"
#include "vehicle_operation.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define BLE_DISCOVERY_DURATION_MS INT64_C(15000)
#define BLE_DISCOVERY_RESULTS_MS INT64_C(60000)
#define BLE_AUTO_COMMAND_US INT64_C(15000000)
#define BLE_PAIRING_DURATION_MS INT64_C(120000)
#define BLE_NVS_MAGIC UINT32_C(0x51424C31)
#define BLE_NVS_VERSION_1 UINT16_C(1)
#define BLE_NVS_VERSION_2 UINT16_C(2)
#define BLE_NVS_VERSION_3 UINT16_C(3)
#define BLE_NVS_VERSION_4 UINT16_C(4)
#define BLE_NVS_VERSION_5 UINT16_C(5)
// v5 flags bits 0..3 are in use. A clear bit 4 selects 08 on existing devices.
#define BLE_FLAG_POWER_09 (1u << 4)
// Existing v5 records have bit 5 clear. Only DK auto unlock opts into reusing a warm link.
#define BLE_FLAG_DK_AUTO_PRECONNECT (1u << 5)
// Previously unused, so upgrading a v5 record never opts in to starting AC.
#define BLE_FLAG_UNLOCK_AC (1u << 6)
#define BLE_FLAG_MICRO (1u << 7)
// Bits 8..12 store the lock interval. Existing v5 records leave bit 13 clear.
#define BLE_FLAG_MICRO_COMPAT28 (1u << 13)
#define BLE_STAY_NVS_KEY "stay_minutes"
#define LED_BRIGHTNESS_KEY "led_brightness"
#define BLE_APPEARANCE_KEY "appearance"
#define BLE_APPEARANCE_GENERIC_HID 0x03C0
#define BLE_VALID_EPOCH_SEC INT64_C(1700000000)

#define BLE_UUID_HID_SVC 0x1812
#define BLE_KEY_NAME_PREFIX "QCBY-Key-"

// Flags, complete 16-bit UUID, appearance, and complete local name.
_Static_assert(3 + 4 + 4 + 2 + (sizeof(BLE_KEY_NAME_PREFIX) - 1) + 6 <= BLE_HS_ADV_MAX_SZ,
               "BLE key advertising exceeds the legacy payload limit");

void ble_store_config_init(void);

typedef enum {
    SCAN_MODE_OFF = 0,
    SCAN_MODE_MONITOR_BALANCED = 1,
    SCAN_MODE_MONITOR_HIGH = 2,
    SCAN_MODE_DISCOVERY = 3,
} scan_mode_t;

typedef enum {
    ADV_MODE_OFF = 0,
    ADV_MODE_RECONNECT = 1,
    ADV_MODE_PAIRING = 2,
} adv_mode_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    int16_t near;
    int16_t far;
    uint16_t cooldown_seconds;
    char address[BLE_ADDR_STR_LEN + 1];
    char name[BLE_NAME_MAX_LEN + 1];
} ble_nvs_record_v1_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    int16_t near;
    int16_t far;
    uint16_t cooldown_seconds;
    char address[BLE_ADDR_STR_LEN + 1];
    char name[BLE_NAME_MAX_LEN + 1];
    uint8_t irk[BLE_IRK_LEN];
} ble_nvs_record_v2_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    int16_t near;
    int16_t far;
    uint16_t cooldown_seconds;
    uint16_t signal_timeout_seconds;
    char address[BLE_ADDR_STR_LEN + 1];
    char name[BLE_NAME_MAX_LEN + 1];
    uint8_t irk[BLE_IRK_LEN];
} ble_nvs_record_v3_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    int16_t near;
    int16_t far;
    uint16_t cooldown_seconds;
    uint16_t signal_timeout_seconds;
    uint8_t near_samples;
    // v5 uses the three reserved v4 bytes without shifting the binding or IRK.
    uint8_t auto_lock_power_off, auto_lock_close_windows, close_window_cmd;
    char address[BLE_ADDR_STR_LEN + 1];
    char name[BLE_NAME_MAX_LEN + 1];
    uint8_t irk[BLE_IRK_LEN];
} ble_nvs_record_v4_t;

typedef struct {
    char address[BLE_ADDR_STR_LEN + 1];
    char name[BLE_NAME_MAX_LEN + 1];
    const char *addr_type;
    int rssi;
    int64_t seen_ms;
} nearby_entry_t;

// Car slots only mark "someone is in the car". The record lives in its own NVS
// key so devices_v1 keeps its original layout and older firmware still reads it.
#define BLE_CAR_NVS_KEY "carmacs"
#define BLE_CAR_MAGIC UINT32_C(0x314D5243)
#define BLE_IRK_ONLY_KEY "irk_only"
#define BLE_IRK_ONLY_MAGIC UINT32_C(0x314D5249)
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t count;
    char macs[BLE_MAX_BOUND_DEVICES][BLE_ADDR_STR_LEN + 1];
} ble_mac_record_t;

// The fourth controller connection is exclusively for the vehicle key.
// A pending handshake and a link being released each still use one slot.
#define BLE_PEER_LINKS 3
#define BLE_CAR_LINKS 2
#if defined(CONFIG_BT_NIMBLE_MAX_CONNECTIONS)
_Static_assert(BLE_PEER_LINKS + 1 <= CONFIG_BT_NIMBLE_MAX_CONNECTIONS, "Keep a vehicle connection");
#endif
typedef enum { LINK_FREE, LINK_SECURING, LINK_ACTIVE, LINK_CLOSING } link_phase_t;
typedef struct {
    link_phase_t phase;
    bool pairing, repeat_pairing;
    uint16_t handle;
    int64_t started_ms;
    char mac[BLE_ADDR_STR_LEN + 1]; // Stable across binding-list compaction.
} ble_peer_link_t;

typedef struct {
    const char *source, *logged_source;
    int64_t last_irk_ms, log_ms, reject_ms, wait_since_ms;
    uint32_t irk_hits, max_irk_gap_ms;
    int logged_rssi;
} ble_signal_stats_t;

static const char *const TAG = "ble_monitor";
static const char apple_discovery_name[] = "Apple 设备（请用配对模式）";

static SemaphoreHandle_t ble_mutex;
static TaskHandle_t monitor_task;
static struct ble_npl_event refresh_scan_event, poll_phone_event;
static nvs_handle_t ble_nvs;
static bool have_nvs;
static uint16_t hid_report_handle;

static struct {
    bool synced;
    uint8_t own_addr_type;
    int64_t radio_paused_ms;
    bool scan_paused, car_scan;
    char key_name[BLE_KEY_NAME_MAX];

    scan_mode_t active_scan_mode;
    adv_mode_t active_adv_mode;
    bool wifi_active, wifi_joining;
    bool discovery_params_changed;
    bool ota_scan_paused;
    uint32_t preconnect_pause_generation;
    TaskHandle_t ota_scan_waiter;
    bool discovery_active;
    int64_t discovery_deadline_ms;
    const char *scan_state;

    bool pairing_active;
    int64_t pairing_deadline_ms;
    const char *pair_state;

    ble_peer_link_t links[BLE_PEER_LINKS];
    uint8_t adv_mask;
    bool filter_failed;
    char remove_bonds[BLE_MAX_BOUND_DEVICES][BLE_ADDR_STR_LEN + 1];
    unsigned remove_count;
    bool clear_bonds_requested;

    ble_automation_config_t config;
    ble_devices_t devices;
    bool devices_invalid;
    ble_mac_record_t cars, irk_only;
    ble_presence_t phones[BLE_MAX_BOUND_DEVICES];
    ble_signal_stats_t stats[BLE_MAX_BOUND_DEVICES];
    int last_slot, departure_slot;
    bool far_waiting, unlock_waiting, lock_armed;
    // Volatile visit state. Only fresh vehicle reports can skip a lock.
    bool micro_hold, micro_lock_hint, micro_consumed_near;
    int64_t reverse_guard_until_ms;
    uint16_t stay_minutes;
    uint16_t appearance, gap_appearance, adv_appearance;
#if CONFIG_IDF_TARGET_ESP32S3
    uint8_t tx_brightness, rgb_brightness;
#endif
    int64_t stay_until_ms; // Only the duration persists. The current deadline is RAM only.
    uint32_t preconnect_session;
    bool config_saved;
    uint32_t config_session;
    uint32_t presence_session;
    uint32_t approach_generation;
    bool loss_lock_waiting;
    bool host_suspended, resume_needs_sample;
    int64_t last_resume_ms;
    int64_t retry_at_ms; // zero if there is no pending, definitely unsent request
    ble_auto_request_t retry_request;

    ble_proximity_logic_t logic;
    ble_scan_recovery_t recovery;
    bool has_rssi;
    int bound_rssi;
    int64_t bound_seen_ms;
    int64_t bound_sample_ms;
    const char *signal_source;
    char resolved_rpa[BLE_ADDR_STR_LEN + 1];

    ble_crossing_t pending_trigger;
    int pending_trigger_rssi;
    ble_auto_request_t pending_trigger_request;

    bool auto_pending;
    ble_auto_request_t auto_request;

    ble_last_event_t last_event;
    int64_t last_event_mono_ms;
    bool watch_unlock_signal; // Diagnostic only. Never schedules or retries a command.

    nearby_entry_t *nearby;
    int64_t nearby_expires_ms;
    size_t nearby_count;
} state = {
    .scan_state = "idle",
    .pair_state = "idle",
    .wifi_active = true,
    .signal_source = "",
    .last_event = { .action = "", .mode = "", .state = "", .reason = "" },
};

static int64_t now_mono_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static bool scan_suspended_locked(void)
{
    return state.scan_paused || state.wifi_joining || state.ota_scan_paused ||
           state.pairing_active || state.host_suspended;
}

// Charge the union of radio outages once. Only the presence clock is frozen.
// Freshness before transmission, cooldown and request deadlines use real time.
static void set_scan_pause_locked(bool *cause, bool paused)
{
    if (*cause == paused) return;
    if (paused && cause != &state.scan_paused) {
        state.resume_needs_sample = true;
        ++state.preconnect_pause_generation;
    }
    bool before = scan_suspended_locked();
    *cause = paused;
    if (before == scan_suspended_locked()) return;
    int64_t now = now_mono_ms();
    if (!before) {
        state.radio_paused_ms = now;
        return;
    }
    if (state.resume_needs_sample) {
        state.last_resume_ms = now;
        state.resume_needs_sample = false;
    }
    int64_t elapsed = now - state.radio_paused_ms;
    if (state.has_rssi) {
        state.bound_seen_ms += elapsed;
        state.recovery.seen_at_ms += elapsed;
    }
    for (unsigned i = 0; i < state.devices.count; ++i) {
        ble_presence_t *p = &state.phones[i];
        if (p->visible) p->timeout_base_ms += elapsed;
        if (state.stats[i].wait_since_ms > 0) state.stats[i].wait_since_ms += elapsed;
        if (p->logic.candidate != BLE_CROSSING_NONE) p->logic.since_ms += elapsed;
    }
}

static bool loss_guard_locked(int64_t now)
{
    return state.last_resume_ms && now - state.last_resume_ms < BLE_SIGNAL_RESUME_GRACE_MS;
}

static void end_pairing_locked(const char *result)
{
    if (state.pairing_active) {
        set_scan_pause_locked(&state.pairing_active, false);
        vehicle_operation_release(VEHICLE_OP_PAIRING);
    }
    state.pair_state = result;
}

static int64_t now_epoch_ms(void)
{
    time_t now = time(NULL);
    return now >= BLE_VALID_EPOCH_SEC ? (int64_t)now * 1000 : 0;
}

static void notify_worker(void)
{
    if (monitor_task) {
        xTaskNotifyGive(monitor_task);
    }
}

static void format_ble_addr(const uint8_t val[6], char out[BLE_ADDR_STR_LEN + 1])
{
    snprintf(out, BLE_ADDR_STR_LEN + 1, "%02X:%02X:%02X:%02X:%02X:%02X",
             val[5], val[4], val[3], val[2], val[1], val[0]);
}

static int64_t signal_timeout_ms_locked(void)
{
    int sec = state.config.signal_timeout_seconds;
    if (sec < BLE_SIGNAL_TIMEOUT_MIN_SEC || sec > BLE_SIGNAL_TIMEOUT_MAX_SEC) sec = BLE_DEFAULT_SIGNAL_TIMEOUT_SEC;
    return (int64_t)sec * 1000;
}

static void release_nearby_locked(void)
{
    free(state.nearby);
    state.nearby = NULL;
    state.nearby_count = 0;
    state.discovery_active = false;
    state.scan_state = "idle";
}

static bool save_config_nvs_locked(void)
{
    if (!have_nvs) {
        state.config_saved = false;
        return false;
    }
    ble_nvs_record_v4_t rec = {0};
    rec.magic = BLE_NVS_MAGIC;
    rec.version = BLE_NVS_VERSION_5;
    rec.auto_lock_power_off = state.config.auto_lock_power_off;
    rec.auto_lock_close_windows = state.config.auto_lock_close_windows;
    rec.close_window_cmd = state.config.close_window_cmd;
    rec.flags = (state.config.auto_unlock ? 1u : 0u) |
                (state.config.auto_lock ? 2u : 0u) |
                (state.config.dry_run ? 4u : 0u) |
                (state.config.has_irk ? 8u : 0u) |
                (state.config.power_off_cmd == BYD_CMD_POWER_OFF_ALT ? BLE_FLAG_POWER_09 : 0u) |
                (state.config.dk_auto_preconnect ? BLE_FLAG_DK_AUTO_PRECONNECT : 0u) |
                (state.config.auto_unlock && state.config.auto_unlock_ac ? BLE_FLAG_UNLOCK_AC : 0u) |
                (state.config.micro_enabled ? BLE_FLAG_MICRO : 0u) |
                (state.config.micro_compat28 ? BLE_FLAG_MICRO_COMPAT28 : 0u);
    // v5 bits 8..12: 0 = original record (default), 1..31 = 0..3000 ms.
    // Keep the binding layout and commit the entire automation policy atomically.
    if (state.config.lock_step_ms != BLE_LOCK_STEP_DEFAULT_MS)
        rec.flags |= (uint16_t)((state.config.lock_step_ms / BLE_LOCK_STEP_UNIT_MS + 1) << 8);
    rec.near = (int16_t)state.config.near;
    rec.far = (int16_t)state.config.far;
    rec.cooldown_seconds = (uint16_t)state.config.cooldown_seconds;
    rec.signal_timeout_seconds = (uint16_t)state.config.signal_timeout_seconds;
    rec.near_samples = (uint8_t)state.config.near_samples;
    strlcpy(rec.address, state.config.address, sizeof(rec.address));
    strlcpy(rec.name, state.config.name, sizeof(rec.name));
    if (state.config.has_irk) {
        memcpy(rec.irk, state.config.irk, BLE_IRK_LEN);
    }

    esp_err_t err = nvs_set_blob(ble_nvs, "config", &rec, sizeof(rec));
    memset(&rec, 0, sizeof(rec));
    if (err == ESP_OK) err = nvs_commit(ble_nvs);
    state.config_saved = (err == ESP_OK);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BLE config kept in RAM: %s", esp_err_to_name(err));
    }
    return state.config_saved;
}

static void load_legacy_config(void)
{
    ble_automation_config_defaults(&state.config);
    state.config_saved = false;
    if (!have_nvs) return;

    union {
        ble_nvs_record_v1_t v1;
        ble_nvs_record_v2_t v2;
        ble_nvs_record_v3_t v3;
        ble_nvs_record_v4_t v4;
    } raw = {0};
    size_t size = sizeof(raw);
    if (nvs_get_blob(ble_nvs, "config", &raw, &size) != ESP_OK || raw.v1.magic != BLE_NVS_MAGIC) {
        return;
    }
    bool is_v1 = (raw.v1.version == BLE_NVS_VERSION_1 && size == sizeof(ble_nvs_record_v1_t));
    bool is_v2 = (raw.v1.version == BLE_NVS_VERSION_2 && size == sizeof(ble_nvs_record_v2_t));
    bool is_v3 = (raw.v1.version == BLE_NVS_VERSION_3 && size == sizeof(ble_nvs_record_v3_t));
    bool is_v4 = (raw.v1.version == BLE_NVS_VERSION_4 && size == sizeof(ble_nvs_record_v4_t));
    bool is_v5 = raw.v1.version == BLE_NVS_VERSION_5 && size == sizeof(raw.v4);
    bool modern = is_v4 || is_v5;
    if (!is_v1 && !is_v2 && !is_v3 && !modern) {
        return;
    }
    const char *addr = modern ? raw.v4.address : (is_v3 ? raw.v3.address : raw.v2.address);
    const char *name = modern ? raw.v4.name : (is_v3 ? raw.v3.name : raw.v2.name);
    uint16_t flags = raw.v1.flags;
    int near = raw.v1.near;
    int far = raw.v1.far;
    int cooldown = raw.v1.cooldown_seconds;
    int sig_timeout = modern ? raw.v4.signal_timeout_seconds
                    : (is_v3 ? raw.v3.signal_timeout_seconds : BLE_DEFAULT_SIGNAL_TIMEOUT_SEC);
    int near_samples = modern ? raw.v4.near_samples : BLE_DEFAULT_NEAR_SAMPLES;
    bool has_irk = (is_v2 || is_v3 || modern) && ((flags & 8u) != 0);
    const uint8_t *irk = modern ? raw.v4.irk : (is_v3 ? raw.v3.irk : (is_v2 ? raw.v2.irk : NULL));

    char addr_copy[BLE_ADDR_STR_LEN + 1];
    char name_copy[BLE_NAME_MAX_LEN + 1];
    strlcpy(addr_copy, addr, sizeof(addr_copy));
    strlcpy(name_copy, name, sizeof(name_copy));

    if (!ble_config_bind_paired(&state.config, addr_copy, name_copy,
                                has_irk ? irk : NULL, has_irk)) {
        ble_automation_config_defaults(&state.config);
        memset(&raw, 0, sizeof(raw));
        return;
    }
    bool auto_unlock = (flags & 1u) != 0;
    bool auto_lock = (flags & 2u) != 0;
    bool dry_run = (flags & 4u) != 0;
    if (!ble_config_update(&state.config, auto_unlock, auto_lock, dry_run,
                           near, far, cooldown, sig_timeout, near_samples)) {
        state.config.auto_unlock = false;
        state.config.auto_lock = false;
        state.config.dry_run = dry_run;
        state.config.near = BLE_DEFAULT_NEAR;
        state.config.far = BLE_DEFAULT_FAR;
        state.config.cooldown_seconds = BLE_DEFAULT_COOLDOWN_SEC;
        state.config.signal_timeout_seconds = BLE_DEFAULT_SIGNAL_TIMEOUT_SEC;
        state.config.near_samples = BLE_DEFAULT_NEAR_SAMPLES;
    } else {
        state.config.micro_enabled = is_v5 && (flags & BLE_FLAG_MICRO);
        state.config.micro_compat28 = is_v5 && (flags & BLE_FLAG_MICRO_COMPAT28);
    }
    if (is_v5 && (flags & BLE_FLAG_POWER_09)) state.config.power_off_cmd = BYD_CMD_POWER_OFF_ALT;
    unsigned step = (flags >> 8) & 31u;
    if (is_v5 && step) state.config.lock_step_ms = (step - 1) * BLE_LOCK_STEP_UNIT_MS;
    state.config.dk_auto_preconnect = is_v5 && (flags & BLE_FLAG_DK_AUTO_PRECONNECT);
    state.config.auto_unlock_ac = state.config.auto_unlock && is_v5 && (flags & BLE_FLAG_UNLOCK_AC);
    if (is_v5 && (raw.v4.close_window_cmd == 0x0c || raw.v4.close_window_cmd == 0x0b)) {
        state.config.auto_lock_power_off = raw.v4.auto_lock_power_off == 1;
        state.config.auto_lock_close_windows = raw.v4.auto_lock_close_windows == 1;
        state.config.close_window_cmd = raw.v4.close_window_cmd;
    }
    memset(&raw, 0, sizeof(raw));
    state.config_saved = true;
    if (is_v4) save_config_nvs_locked();
}

#define DEVICES_MAGIC UINT32_C(0x51424431)

static int mark_index(const ble_mac_record_t *record, const char *mac)
{
    for (unsigned i = 0; i < record->count; ++i)
        if (!strcmp(record->macs[i], mac)) return (int)i;
    return -1;
}

static int car_index_locked(const char *mac)
{
    return mark_index(&state.cars, mac);
}

static bool slot_irk_only(int slot)
{
    return slot >= 0 && slot < state.devices.count &&
           mark_index(&state.irk_only, state.devices.slots[slot].mac) >= 0;
}

static bool slot_is_car(int slot)
{
    return slot >= 0 && slot < state.devices.count &&
           car_index_locked(state.devices.slots[slot].mac) >= 0;
}

static bool has_phone_locked(bool require_irk)
{
    for (unsigned i = 0; i < state.devices.count; ++i)
        if (!slot_is_car(i) && (!require_irk || state.devices.slots[i].has_irk)) return true;
    return false;
}

static bool any_phone_near_locked(void)
{
    for (unsigned i = 0; i < state.devices.count; ++i)
        if (!slot_is_car(i) && !state.phones[i].awaiting_phone_sample &&
            state.phones[i].logic.stable == BLE_CROSSING_NEAR) return true;
    return false;
}

static bool car_present_locked(void)
{
    for (unsigned i = 0; i < state.devices.count; ++i)
        if (slot_is_car(i) && state.phones[i].visible) return true;
    return false;
}

static ble_peer_link_t *link_by_handle_locked(uint16_t handle)
{
    for (unsigned i = 0; i < BLE_PEER_LINKS; ++i)
        if (state.links[i].phase != LINK_FREE && state.links[i].handle == handle) return &state.links[i];
    return NULL;
}

static int link_slot_locked(const ble_peer_link_t *link)
{
    return link->phase == LINK_ACTIVE ? ble_device_find(&state.devices, link->mac, NULL) : -1;
}

static ble_peer_link_t *slot_link_locked(int slot)
{
    if (slot < 0 || slot >= state.devices.count) return NULL;
    for (unsigned i = 0; i < BLE_PEER_LINKS; ++i)
        if (link_slot_locked(&state.links[i]) == slot) return &state.links[i];
    return NULL;
}

static bool car_connected_locked(int slot)
{
    return slot_is_car(slot) && slot_link_locked(slot);
}

// Reserve a place for each connectable head unit (at most two), even while
// the car sleeps. Passive bindings never advertise or take a reservation.
static unsigned car_limit_locked(void)
{
    unsigned count = 0;
    for (int i = 0; i < state.devices.count; ++i)
        if (slot_is_car(i) && state.devices.slots[i].has_irk && !slot_irk_only(i)) ++count;
    return count > BLE_CAR_LINKS ? BLE_CAR_LINKS : count;
}

static unsigned connected_count_locked(bool car)
{
    unsigned count = 0;
    for (unsigned i = 0; i < BLE_PEER_LINKS; ++i) {
        int slot = link_slot_locked(&state.links[i]);
        if (slot >= 0 && slot_is_car(slot) == car) ++count;
    }
    return count;
}

static bool room_for_locked(int slot)
{
    bool car = slot_is_car(slot);
    unsigned reserved = car_limit_locked();
    return slot >= 0 && !slot_irk_only(slot) && !slot_link_locked(slot) &&
           connected_count_locked(car) < (car ? reserved : BLE_PEER_LINKS - reserved);
}

static uint8_t reconnect_mask_locked(void)
{
    uint8_t mask = 0;
    for (int i = 0; i < state.devices.count; ++i)
        if (state.devices.slots[i].has_irk && room_for_locked(i)) mask |= (1u << i);
    return mask;
}

static ble_peer_link_t *available_link_locked(void)
{
    if (state.clear_bonds_requested || state.remove_count) return NULL;
    ble_peer_link_t *free_link = NULL;
    for (int i = BLE_PEER_LINKS - 1; i >= 0; --i) {
        ble_peer_link_t *link = &state.links[i];
        if (link->phase == LINK_SECURING) return NULL;
        if (link->phase == LINK_FREE) free_link = link;
    }
    return free_link;
}

static void release_link_locked(ble_peer_link_t *link)
{
    int slot = link_slot_locked(link);
    if (slot >= 0 && slot_is_car(slot)) {
        ble_presence_t *p = &state.phones[slot];
        p->connected_sample = false;
        p->timeout_base_ms = scan_suspended_locked() ? state.radio_paused_ms : now_mono_ms();
    }
    link->phase = LINK_CLOSING;
}

// Never turn a role or policy edit into a departure. The host will close
// only the affected peer(s), with all other handles and samples untouched.
static void rebalance_links_locked(void)
{
    unsigned cars = car_limit_locked(), phones = BLE_PEER_LINKS - cars;
    for (unsigned i = 0; i < BLE_PEER_LINKS; ++i) {
        ble_peer_link_t *link = &state.links[i];
        if (link->phase != LINK_ACTIVE) continue;
        int slot = link_slot_locked(link);
        unsigned *left = slot_is_car(slot) ? &cars : &phones;
        if (slot < 0 || slot_irk_only(slot) || !*left) {
            if (slot >= 0 && !slot_irk_only(slot))
                event_log_add("ble", 'I', "设备%d 连接名额调整，转为广播感应", slot + 1);
            release_link_locked(link);
        } else {
            --*left;
        }
    }
}

static bool save_marks_locked(const char *key, const ble_mac_record_t *record)
{
    return have_nvs && nvs_set_blob(ble_nvs, key, record, sizeof(*record)) == ESP_OK &&
           nvs_commit(ble_nvs) == ESP_OK;
}

static void remove_mark(ble_mac_record_t *record, unsigned i)
{
    --record->count;
    if (i < record->count)
        memmove(record->macs[i], record->macs[i + 1], (record->count - i) * sizeof(record->macs[0]));
    memset(record->macs[record->count], 0, sizeof(record->macs[0]));
}

static bool load_marks(const char *key, ble_mac_record_t *dst)
{
    ble_mac_record_t rec;
    size_t size = sizeof(rec);
    esp_err_t err = nvs_get_blob(ble_nvs, key, &rec, &size);
    if (err == ESP_ERR_NVS_NOT_FOUND) return true;
    if (err != ESP_OK || size != sizeof(rec) || rec.magic != dst->magic ||
        rec.version != 1 || rec.count > BLE_MAX_BOUND_DEVICES) return false;
    for (unsigned i = 0; i < rec.count; ++i) {
        char *mac = rec.macs[i];
        if (mac[BLE_ADDR_STR_LEN] || !ble_normalize_address(mac, mac) || !mac[0]) return false;
        int slot = ble_device_find(&state.devices, mac, NULL);
        if (slot >= 0 && (dst != &state.irk_only || state.devices.slots[slot].has_irk) &&
            mark_index(dst, mac) < 0)
            memcpy(dst->macs[dst->count++], mac, sizeof(rec.macs[i]));
    }
    return true;
}

static void mirror_first_locked(void)
{
    const ble_binding_t *d = &state.devices.slots[0];
    memcpy(state.config.address, d->mac, sizeof(d->mac));
    memcpy(state.config.name, d->name, sizeof(d->name));
    memcpy(state.config.irk, d->irk, sizeof(d->irk));
    state.config.has_irk = d->has_irk;
    if (!has_phone_locked(true)) state.config.micro_enabled = false;
    if (!has_phone_locked(false)) state.config.auto_unlock = state.config.auto_unlock_ac = false;
    if (!state.devices.count) state.config.auto_unlock = state.config.auto_lock = state.config.auto_unlock_ac = false;
}

static bool persist_list_locked(const ble_devices_t *next)
{
    if (!have_nvs || state.devices_invalid ||
        nvs_set_blob(ble_nvs, "devices_v1", next, sizeof(*next)) != ESP_OK ||
        nvs_commit(ble_nvs) != ESP_OK) return false;
    // The list is authoritative even if power fails before updating the v5 mirror.
    state.devices = *next;
    state.adv_mask = UINT8_MAX; // Slot indices may have moved.
    mirror_first_locked();
    return true;
}

// Bluetooth Assigned Numbers, Appearance characteristic (0x2A01).
// This hint never changes the HID reports, pairing policy or device address.
static bool supported_appearance(int value)
{
    switch (value) {
    case BLE_APPEARANCE_GENERIC_HID:
    case 0x03C1: // Keyboard
    case 0x03C2: // Mouse
    case 0x0180: // Remote control
    case 0x0240: // Keyring
    case 0x03C4: // Gamepad
        return true;
    default:
        return false;
    }
}

static void load_config_nvs(void)
{
    uint16_t appearance;
    state.appearance = have_nvs && nvs_get_u16(ble_nvs, BLE_APPEARANCE_KEY, &appearance) == ESP_OK &&
                       supported_appearance(appearance) ? appearance : BLE_APPEARANCE_GENERIC_HID;
#if CONFIG_IDF_TARGET_ESP32S3
    // Store both channels in one entry. Zero on either channel means disabled.
    uint16_t levels;
    if (!have_nvs || nvs_get_u16(ble_nvs, LED_BRIGHTNESS_KEY, &levels) != ESP_OK ||
        (levels >> 8) > 100 || (levels & 0xff) > 100) {
        levels = (10u << 8) | 25u;
    }
    state.tx_brightness = levels >> 8;
    state.rgb_brightness = levels & 0xff;
#endif
    uint16_t minutes;
    state.stay_minutes = have_nvs && nvs_get_u16(ble_nvs, BLE_STAY_NVS_KEY, &minutes) == ESP_OK &&
                         minutes >= 1 && minutes <= BLE_STAY_MAX_MINUTES ? minutes : BLE_STAY_DEFAULT_MINUTES;
    load_legacy_config();
    state.devices = (ble_devices_t){.magic = DEVICES_MAGIC, .version = 1};
    state.devices_invalid = false;
    state.cars = (ble_mac_record_t){.magic = BLE_CAR_MAGIC, .version = 1};
    state.irk_only = (ble_mac_record_t){.magic = BLE_IRK_ONLY_MAGIC, .version = 1};
    if (!have_nvs) return;
    ble_devices_t list = {0};
    size_t size = sizeof(list);
    esp_err_t err = nvs_get_blob(ble_nvs, "devices_v1", &list, &size);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        if (state.config.address[0]) {
            ble_device_put(&state.devices, state.config.address, state.config.name,
                           state.config.has_irk ? state.config.irk : NULL);
            if (!persist_list_locked(&state.devices)) {
                state.config_saved = false;
                ESP_LOGW(TAG, "BLE migration deferred, using v5 binding");
            }
        }
        return;
    }
    bool valid = err == ESP_OK && size == sizeof(list) && list.magic == DEVICES_MAGIC &&
                 list.version == 1 && list.count <= BLE_MAX_BOUND_DEVICES;
    for (unsigned i = 0; valid && i < list.count; ++i) {
        ble_binding_t *d = &list.slots[i];
        valid = d->mac[0] && !d->mac[BLE_ADDR_STR_LEN] && !d->name[BLE_NAME_MAX_LEN] &&
                d->has_irk <= 1 && ble_normalize_address(d->mac, d->mac);
    }
    if (valid) {
        memset(&list.slots[list.count], 0, (BLE_MAX_BOUND_DEVICES - list.count) * sizeof(list.slots[0]));
        state.devices = list;
        // Never reinterpret an unreadable role list as a set of authorized phones.
        if (!load_marks(BLE_CAR_NVS_KEY, &state.cars) || !load_marks(BLE_IRK_ONLY_KEY, &state.irk_only)) {
            state.devices_invalid = true;
            state.config_saved = false;
            state.devices.count = 0;
            memset(state.devices.slots, 0, sizeof(state.devices.slots));
            event_log_add("ble", 'E', "设备角色或感应模式读取失败，已暂停自动控车，请检查绑定");
        }
    } else {
        state.devices_invalid = true;
        state.config_saved = false;
        ESP_LOGW(TAG, "Invalid BLE list, automation disabled");
    }
    mirror_first_locked();
}

static esp_err_t add_device_locked(const char *mac, const char *name, const uint8_t *irk, int *slot)
{
    ble_devices_t list = state.devices;
    int i = ble_device_put(&list, mac, name, irk);
    if (i < 0) return ESP_ERR_NO_MEM;
    for (int j = 0; j < list.count; ++j) {
        const ble_binding_t *other = &list.slots[j];
        if (i != j && (!strcmp(mac, other->mac) ||
                (irk && other->has_irk && !memcmp(irk, other->irk, BLE_IRK_LEN)))) return ESP_FAIL;
    }
    // An IRK can identify a re-paired phone under a new identity address.
    // Retire that phone's old bond only after the replacement is durable.
    char previous[BLE_ADDR_STR_LEN + 1] = {0};
    if (i < state.devices.count && strcmp(state.devices.slots[i].mac, mac)) {
        // A changed identity must not silently get the default phone role.
        if (slot_is_car(i) || state.remove_count == BLE_MAX_BOUND_DEVICES) return ESP_FAIL;
        memcpy(previous, state.devices.slots[i].mac, sizeof(previous));
    }
    // During an explicit re-pair, keep both identities covered until the new
    // binding is durable. On reboot load_marks ignores the superseded address.
    bool migrate_mode = previous[0] && slot_irk_only(i);
    ble_mac_record_t modes = state.irk_only;
    if (migrate_mode) {
        if (modes.count >= BLE_MAX_BOUND_DEVICES) return ESP_FAIL;
        memcpy(modes.macs[modes.count++], mac, sizeof(previous));
        if (!save_marks_locked(BLE_IRK_ONLY_KEY, &modes)) return ESP_FAIL;
    }
    if (!persist_list_locked(&list)) return ESP_FAIL;
    if (migrate_mode) {
        remove_mark(&modes, mark_index(&modes, previous));
        state.irk_only = modes;
        save_marks_locked(BLE_IRK_ONLY_KEY, &modes);
    }
    if (previous[0]) memcpy(state.remove_bonds[state.remove_count++], previous, sizeof(previous));
    rebalance_links_locked();
    save_config_nvs_locked();
    if (slot) *slot = i;
    return ESP_OK;
}

static void reset_session_locked(void)
{
    state.micro_hold = state.micro_lock_hint = state.micro_consumed_near = false;
    state.reverse_guard_until_ms = 0;
    if (++state.config_session == 0) ++state.config_session;
    ble_proximity_init(&state.logic, state.config.near, state.config.far,
                       state.config.cooldown_seconds,
                       state.config.auto_unlock, state.config.auto_lock,
                       state.config.near_samples);
    state.pending_trigger = BLE_CROSSING_NONE;
    state.retry_at_ms = 0;
    state.loss_lock_waiting = false;
    state.lock_armed = state.far_waiting = state.unlock_waiting = false;
    for (unsigned i = 0; i < state.devices.count; ++i) {
        ble_presence_t *p = &state.phones[i];
        memset(p, 0, sizeof(*p));
        ble_proximity_init(&p->logic, state.config.near, state.config.far, 0, false, false,
                           state.config.near_samples);
    }
    if (state.has_rssi) byd_legacy_phone_lost();
    state.has_rssi = false;
    state.bound_rssi = 0;
    state.bound_seen_ms = 0;
    state.bound_sample_ms = 0;
    state.signal_source = "";
    state.resolved_rpa[0] = '\0';
    ble_scan_recovery_reset(&state.recovery);
}

static const char *source_label(const char *source)
{
    if (!source) return "蓝牙";
    if (strcmp(source, "connected") == 0) return "已连接";
    if (strcmp(source, "irk_rpa") == 0) return "IRK解析";
    if (strcmp(source, "irk_hw") == 0) return "IRK硬件解析";
    if (strcmp(source, "direct") == 0) return "固定MAC";
    return source;
}

static void cancel_retry_locked(const char *reason)
{
    if (!state.retry_at_ms) return;
    state.retry_at_ms = 0;
    state.last_event.state = "not_sent";
    state.last_event.reason = reason;
}

// Keep physical presence and the existing cooldown. Never turn a settings
// change or the end of a diagnostic into a new arrival.
static void discard_triggers_locked(const char *reason)
{
    if (++state.config_session == 0) ++state.config_session;
    state.pending_trigger = BLE_CROSSING_NONE;
    state.loss_lock_waiting = state.far_waiting = state.unlock_waiting = false;
    state.watch_unlock_signal = false;
    cancel_retry_locked(reason);
}

void ble_monitor_on_key_change(void)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    state.micro_lock_hint = false;
    discard_triggers_locked("config_changed");
    xSemaphoreGive(ble_mutex);
}

void ble_monitor_manual_unlocked(void)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    state.micro_hold = state.micro_lock_hint = state.micro_consumed_near = false;
    xSemaphoreGive(ble_mutex);
}

// The press can precede the last configured approach sample. Do not manufacture
// NEAR observations or arm a departure on the strength of a single packet.
static bool phone_in_visit_locked(void)
{
    for (unsigned i = 0; i < state.devices.count; ++i) {
        const ble_presence_t *p = &state.phones[i];
        if (!slot_is_car(i) && !p->awaiting_phone_sample && p->visible &&
            (p->logic.stable == BLE_CROSSING_NEAR || p->logic.candidate == BLE_CROSSING_NEAR ||
             p->rssi >= state.config.near)) return true;
    }
    return false;
}

static void end_micro_visit_if_away_locked(void)
{
    if ((state.micro_hold || state.micro_consumed_near) && !phone_in_visit_locked())
        state.micro_hold = state.micro_consumed_near = false;
}

void ble_monitor_finish_micro(bool lock, bool verified, bool submitted)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (lock && (verified || submitted)) {
        // An uncertain write may already have locked the doors. Also protect
        // it from reversal, but do not count it as a verified lock.
        state.micro_hold = phone_in_visit_locked();
        state.micro_lock_hint = verified;
        if (state.micro_hold && state.config.auto_unlock)
            event_log_add("auto", 'I', "微动锁车后暂停本次靠近解锁，离开再靠近后恢复");
    } else if (!lock && verified) {
        state.micro_hold = state.micro_lock_hint = false;
    }
    state.unlock_waiting = false;
    // A departure during verification still belongs to the independent
    // walk-away policy. Do not consume its one-shot loss/away lock here.
    if (!state.config.micro_enabled) discard_triggers_locked("config_changed");
    vehicle_operation_release(VEHICLE_OP_MICRO);
    xSemaphoreGive(ble_mutex);
}

// Keep stable physical presence, but never replay a pending arrival, retry or
// departure observed before/during a diagnostic when automation resumes.
static void reset_automation_locked(const char *reason)
{
    discard_triggers_locked(reason);
    state.lock_armed = false;
    for (unsigned i = 0; i < state.devices.count; ++i)
        ble_proximity_reset_candidate(&state.phones[i].logic);
}

void ble_monitor_diag_boundary(bool finishing)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    reset_automation_locked("config_changed");
    if (finishing) vehicle_operation_release(VEHICLE_OP_MICRO_DIAG);
    xSemaphoreGive(ble_mutex);
}

static void set_stay_locked(int64_t until_ms)
{
    state.stay_until_ms = until_ms;
    reset_automation_locked("stay_mode");
}

#if CONFIG_IDF_TARGET_ESP32S3
esp_err_t ble_monitor_set_brightness(int tx, int rgb)
{
    if (tx < 0 || tx > 100 || rgb < 0 || rgb > 100) return ESP_ERR_INVALID_ARG;
    if (!ble_mutex || !have_nvs) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (state.tx_brightness != tx || state.rgb_brightness != rgb) {
        err = nvs_set_u16(ble_nvs, LED_BRIGHTNESS_KEY, (uint16_t)((tx << 8) | rgb));
        if (err == ESP_OK) err = nvs_commit(ble_nvs);
        if (err == ESP_OK) {
            state.tx_brightness = tx;
            state.rgb_brightness = rgb;
        }
    }
    xSemaphoreGive(ble_mutex);
    return err;
}
#endif

esp_err_t ble_monitor_set_appearance(int appearance)
{
    if (!supported_appearance(appearance)) return ESP_ERR_INVALID_ARG;
    if (!ble_mutex || !have_nvs) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    bool changed = state.appearance != appearance;
    esp_err_t err = ESP_OK;
    if (changed) {
        err = nvs_set_u16(ble_nvs, BLE_APPEARANCE_KEY, (uint16_t)appearance);
        if (err == ESP_OK) err = nvs_commit(ble_nvs);
        if (err == ESP_OK) state.appearance = (uint16_t)appearance;
    }
    xSemaphoreGive(ble_mutex);
    if (changed && err == ESP_OK) notify_worker();
    return err;
}

esp_err_t ble_monitor_set_stay_minutes(int minutes)
{
    if (minutes < 1 || minutes > BLE_STAY_MAX_MINUTES) return ESP_ERR_INVALID_ARG;
    if (!have_nvs) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (state.stay_minutes != minutes) {
        err = nvs_set_u16(ble_nvs, BLE_STAY_NVS_KEY, (uint16_t)minutes);
        if (err == ESP_OK) err = nvs_commit(ble_nvs);
        // Never shorten an ongoing stay or restart its timer on a settings save.
        if (err == ESP_OK) state.stay_minutes = (uint16_t)minutes;
    }
    xSemaphoreGive(ble_mutex);
    return err;
}

void ble_monitor_toggle_stay(const char *gesture)
{
    if (!ble_mutex) return;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    bool entering = !state.stay_until_ms;
    int minutes = state.stay_minutes;
    set_stay_locked(entering ? now_mono_ms() + minutes * INT64_C(60000) : 0);
    xSemaphoreGive(ble_mutex);
    if (entering) event_log_add("auto", 'I', "%s，临时驻留 %d 分钟，暂停自动控车", gesture, minutes);
    else event_log_add("auto", 'I', "%s，已退出临时驻留，等待新的感应事件", gesture);
    notify_worker();
}

// Both a physical button and a proximity crossing take one immutable snapshot
// of the execution policy. Only a crossing changes the measured near/far state.
static ble_auto_request_t door_request_locked(bool lock, int slot, int rssi, bool signal_loss)
{
    bool power = lock && state.config.auto_lock_power_off;
    bool windows = lock && state.config.auto_lock_close_windows;
    return (ble_auto_request_t){
        .config_session = state.config_session,
        .presence_session = state.presence_session,
        .signal_loss = signal_loss,
        .lock = lock,
        .verify_before_lock = lock && state.micro_lock_hint,
        .device = slot,
        .trigger_rssi = rssi,
        .dk_auto_preconnect = state.config.dk_auto_preconnect,
        .auto_unlock_ac = !lock && !signal_loss && state.config.auto_unlock && state.config.auto_unlock_ac,
        .approach_generation = state.approach_generation,
        .power_cmd = power ? state.config.power_off_cmd : 0,
        .window_cmd = windows ? state.config.close_window_cmd : 0,
        .lock_step_ms = state.config.lock_step_ms,
        // Budget each extra connection separately. Session/config guards still run before TX.
        .deadline_us = esp_timer_get_time() + BLE_AUTO_COMMAND_US +
                       (power + windows) * INT64_C(16000000),
    };
}

static void prepare_trigger_locked(ble_crossing_t crossing, int rssi, bool signal_loss)
{
    bool lock = crossing == BLE_CROSSING_FAR;
    state.watch_unlock_signal = false;
    state.pending_trigger = crossing;
    state.pending_trigger_rssi = rssi;
    state.pending_trigger_request = door_request_locked(lock, lock ? state.departure_slot : state.last_slot,
                                                       rssi, signal_loss);
    // Carry the hint through this departure's own retries only.
    if (lock) state.micro_lock_hint = false;
}

static bool any_near_locked(void)
{
    return ble_any_near(state.phones, state.devices.count);
}

// Only a departure of the last confirmed NEAR peer can arm a lock.
// The physical state changes immediately, even during command cooldown.
static void departed_locked(int slot, bool lost)
{
    if (!any_phone_near_locked()) {
        state.unlock_waiting = false;
        if (!slot_is_car(slot) && car_present_locked() && state.lock_armed)
            event_log_add("auto", 'I', "车机仍在场，暂不自动锁车");
    }
    if (any_near_locked()) {
        if (!slot_is_car(slot) && any_phone_near_locked())
            event_log_add("auto", 'I', "设备%d%s，其他手机或手表仍在车旁，暂不锁车",
                          slot + 1, lost ? "失联" : "远离");
        return;
    }
    state.logic.previous = BLE_CROSSING_NEAR;
    state.logic.stable = lost ? BLE_CROSSING_NONE : BLE_CROSSING_FAR;
    state.unlock_waiting = false;
    if (lost && !state.retry_request.lock) cancel_retry_locked("signal_changed");
    state.departure_slot = slot;
    state.loss_lock_waiting = lost && state.config.auto_lock && state.lock_armed;
    state.far_waiting = !lost && state.config.auto_lock && state.lock_armed;
}

// A head unit is a lock inhibitor, never a sample for the phone, AC or preconnect.
static void observe_car_locked(int slot, int rssi, bool linked, int64_t now)
{
    ble_presence_t *p = &state.phones[slot];
    if (!p->visible) {
        // A car-only loss lock is still an automatic request, never manual (session 0).
        if (!state.presence_session) state.presence_session = 1;
        ble_proximity_init(&p->logic, state.config.near, state.config.far, 0, false, false,
                           state.config.near_samples);
        if (!linked) event_log_add("auto", 'I', "检测到车机广播，暂不自动锁车");
    }
    if (!p->visible || rssi != 127) p->rssi = rssi;
    p->visible = true;
    p->awaiting_phone_sample = false;
    p->connected_sample = linked;
    p->irk_sample = false;
    p->last_seen_ms = now;
    p->timeout_base_ms = scan_suspended_locked() ? state.radio_paused_ms : now;
    p->logic.stable = BLE_CROSSING_NEAR;
    ble_proximity_reset_candidate(&p->logic);
    state.loss_lock_waiting = state.far_waiting = false;
    if (!state.stay_until_ms && state.config.auto_lock) state.lock_armed = true;
}

// Diagnostic windows are per binding. Never reset proximity, command cooldown,
// eligibility or the previous valid signal just to start a new measurement.
static void restart_irk_window_locked(int slot)
{
    ble_signal_stats_t *s = &state.stats[slot];
    s->irk_hits = 0;
    s->last_irk_ms = 0;
    s->max_irk_gap_ms = 0;
    s->logged_source = NULL; // Show the first sample even on a quick reconnect.
}

static void attach_peer_locked(ble_peer_link_t *link, int slot)
{
    // Only reached after admission, never on a duplicate encryption event.
    restart_irk_window_locked(slot);
    link->phase = LINK_ACTIVE;
    link->pairing = false;
    link->started_ms = now_mono_ms();
    memcpy(link->mac, state.devices.slots[slot].mac, sizeof(link->mac));
    if (slot_is_car(slot)) {
        observe_car_locked(slot, 127, true, link->started_ms);
    } else if (state.phones[slot].connected_sample) {
        // A new connection must earn a sample of its own, even in the same millisecond.
        state.phones[slot].connected_sample = false;
    }
}

static void select_latest_phone_locked(void)
{
    int latest = -1;
    for (int i = 0; i < state.devices.count; ++i) {
        if (slot_is_car(i) || !state.phones[i].visible || state.phones[i].awaiting_phone_sample) continue;
        if (latest < 0 || state.phones[i].last_seen_ms > state.phones[latest].last_seen_ms) latest = i;
    }
    state.signal_source = "";
    state.resolved_rpa[0] = 0;
    if (latest < 0) {
        if (state.has_rssi) byd_legacy_phone_lost();
        state.has_rssi = false;
        ble_scan_recovery_reset(&state.recovery);
        return;
    }
    state.signal_source = state.stats[latest].source ? state.stats[latest].source : "";
    state.last_slot = latest;
    state.has_rssi = true;
    state.bound_rssi = state.phones[latest].rssi;
    state.bound_seen_ms = state.phones[latest].timeout_base_ms;
    state.bound_sample_ms = state.phones[latest].last_seen_ms;
    state.recovery.seen_at_ms = state.bound_seen_ms;
}

static bool is_default_device_name(const char *name)
{
    return !name || !name[0] ||
           strcmp(name, "已配对手机") == 0 ||
           strcmp(name, "未命名设备") == 0;
}

esp_err_t ble_monitor_rename(const char *mac, const char *name, const char **error_message)
{
    char normalized[BLE_ADDR_STR_LEN + 1];
    if (!mac || !ble_normalize_address(mac, normalized) || !normalized[0]) {
        if (error_message) *error_message = "蓝牙地址无效";
        return ESP_ERR_INVALID_ARG;
    }
    char clean[BLE_NAME_MAX_LEN + 1] = {0};
    ble_sanitize_name(name ? name : "", clean, false);
    if (!clean[0]) {
        if (error_message) *error_message = "请输入有效的设备名称";
        return ESP_ERR_INVALID_ARG;
    }
    if (!ble_mutex) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    int slot = ble_device_find(&state.devices, normalized, NULL);
    if (slot < 0) {
        xSemaphoreGive(ble_mutex);
        if (error_message) *error_message = "找不到已绑定设备";
        return ESP_ERR_INVALID_ARG;
    }
    if (!strcmp(state.devices.slots[slot].name, clean)) {
        xSemaphoreGive(ble_mutex);
        return ESP_OK;
    }
    ble_devices_t next = state.devices;
    memcpy(next.slots[slot].name, clean, sizeof(next.slots[slot].name));
    if (!persist_list_locked(&next)) {
        xSemaphoreGive(ble_mutex);
        if (error_message) *error_message = "设备名称保存失败，已保留原名称";
        return ESP_FAIL;
    }
    save_config_nvs_locked();
    xSemaphoreGive(ble_mutex);
    event_log_add("ble", 'I', "设备%d 已更名为：%s", slot + 1, clean);
    return ESP_OK;
}

esp_err_t ble_monitor_set_car_role(const char *mac, bool car, const char **error_message)
{
    char normalized[BLE_ADDR_STR_LEN + 1];
    if (!mac || !ble_normalize_address(mac, normalized) || !normalized[0]) {
        if (error_message) *error_message = "蓝牙地址无效";
        return ESP_ERR_INVALID_ARG;
    }
    if (!ble_mutex) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    int slot = ble_device_find(&state.devices, normalized, NULL);
    if (slot < 0) {
        xSemaphoreGive(ble_mutex);
        if (error_message) *error_message = "请先绑定设备";
        return ESP_ERR_INVALID_ARG;
    }
    int idx = car_index_locked(normalized);
    if (car == (idx >= 0)) {
        xSemaphoreGive(ble_mutex);
        return ESP_OK;
    }
    ble_mac_record_t next = state.cars;
    next.magic = BLE_CAR_MAGIC;
    next.version = 1;
    if (car) {
        if (next.count >= BLE_MAX_BOUND_DEVICES) {
            xSemaphoreGive(ble_mutex);
            return ESP_ERR_NO_MEM;
        }
        memcpy(next.macs[next.count++], normalized, sizeof(normalized));
    } else {
        remove_mark(&next, idx);
    }
    if (!save_marks_locked(BLE_CAR_NVS_KEY, &next)) {
        xSemaphoreGive(ble_mutex);
        if (error_message) *error_message = "车机标记保存失败，已保留原设置";
        return ESP_FAIL;
    }
    state.cars = next;
    state.adv_mask = UINT8_MAX;
    discard_triggers_locked("config_changed");
    mirror_first_locked();
    state.logic.auto_unlock = state.config.auto_unlock;
    ble_presence_t *p = &state.phones[slot];
    // Changing a head unit back to a phone requires a new authenticated link.
    ble_peer_link_t *link = slot_link_locked(slot);
    if (!car && link) release_link_locked(link);
    rebalance_links_locked();
    // Preserve the current zone when reverting. A settings edit is not an arrival.
    if (car && (p->visible || car_connected_locked(slot)))
        observe_car_locked(slot, p->visible ? p->rssi : 127, car_connected_locked(slot), now_mono_ms());
    if (!car) {
        p->connected_sample = false;
        p->awaiting_phone_sample = p->visible;
    }
    select_latest_phone_locked();
    state.logic.stable = any_phone_near_locked() ? BLE_CROSSING_NEAR : BLE_CROSSING_NONE;
    xSemaphoreGive(ble_mutex);
    event_log_add("ble", 'I', "绑定设备 %d 已设为%s", slot + 1, car ? "车机（只阻止自动锁车）" : "手机");
    notify_worker();
    return ESP_OK;
}

esp_err_t ble_monitor_set_irk_only(const char *mac, bool irk_only, const char **error_message)
{
    char normalized[BLE_ADDR_STR_LEN + 1];
    if (!mac || !ble_normalize_address(mac, normalized) || !normalized[0]) {
        if (error_message) *error_message = "蓝牙地址无效";
        return ESP_ERR_INVALID_ARG;
    }
    if (!ble_mutex) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    int slot = ble_device_find(&state.devices, normalized, NULL);
    if (slot < 0 || (irk_only && !state.devices.slots[slot].has_irk)) {
        xSemaphoreGive(ble_mutex);
        if (error_message) *error_message = slot < 0 ? "找不到已绑定设备" : "设备没有 IRK，请先通过配对模式绑定";
        return ESP_ERR_INVALID_ARG;
    }
    ble_mac_record_t next = state.irk_only;
    next.magic = BLE_IRK_ONLY_MAGIC;
    next.version = 1;
    int index = mark_index(&next, normalized);
    if (irk_only == (index >= 0)) {
        xSemaphoreGive(ble_mutex);
        return ESP_OK;
    }
    if (irk_only) {
        if (next.count >= BLE_MAX_BOUND_DEVICES) {
            xSemaphoreGive(ble_mutex);
            return ESP_ERR_NO_MEM;
        }
        memcpy(next.macs[next.count++], normalized, sizeof(normalized));
    } else {
        remove_mark(&next, index);
    }
    if (!save_marks_locked(BLE_IRK_ONLY_KEY, &next)) {
        xSemaphoreGive(ble_mutex);
        if (error_message) *error_message = "感应模式保存失败，已保留原设置";
        return ESP_FAIL;
    }
    state.irk_only = next;
    state.stats[slot].wait_since_ms = 0;
    restart_irk_window_locked(slot);
    state.adv_mask = UINT8_MAX;
    discard_triggers_locked("config_changed");
    ble_presence_t *p = &state.phones[slot];
    ble_proximity_reset_candidate(&p->logic);
    if (irk_only && !slot_is_car(slot) && p->visible && !p->irk_sample) {
        // Wait for a real advertisement. Do not replay the old connected
        // reading as an IRK sample or synthesize an arrival/departure.
        p->awaiting_phone_sample = true;
        p->connected_sample = false;
        state.stats[slot].source = NULL;
        select_latest_phone_locked();
    }
    rebalance_links_locked();
    unsigned reserved = car_limit_locked();
    xSemaphoreGive(ble_mutex);
    event_log_add("ble", 'I', "设备%d 已切换为%s，手机名额%u，车机名额%u，控车预留1",
                  slot + 1, irk_only ? "纯IRK" : "自动混合", BLE_PEER_LINKS - reserved, reserved);
    notify_worker();
    return ESP_OK;
}

// A device can be silent from startup, so the normal visible->lost path
// alone cannot explain why B was never seen. Report once per mode selection.
// This is diagnostic state only. A silent device must not generate a departure.
static void log_waiting_peers_locked(int64_t now)
{
    if (!state.synced || scan_suspended_locked()) return;
    for (int i = 0; i < state.devices.count; ++i) {
        ble_signal_stats_t *stats = &state.stats[i];
        if (stats->wait_since_ms < 0 || !state.devices.slots[i].has_irk) continue;
        if (state.phones[i].visible && !state.phones[i].awaiting_phone_sample) {
            stats->wait_since_ms = -1;
            continue;
        }
        if (!stats->wait_since_ms) stats->wait_since_ms = now;
        if (now - stats->wait_since_ms < signal_timeout_ms_locked()) continue;
        stats->wait_since_ms = -1;
        const char *hint = slot_irk_only(i) ? "纯IRK，未收到可解析广播" :
                           slot_link_locked(i) ? "已连接，尚无有效信号强度" :
                           !room_for_locked(i) ? "本类连接名额已满，仍在监听广播" :
                           "自动混合，未回连且未收到可解析广播";
        event_log_add("ble", 'I', "设备%d 监测%ds仍无信号，%s",
                      i + 1, state.config.signal_timeout_seconds, hint);
    }
}

static bool sample_expired_locked(const ble_presence_t *p, int64_t now_ms)
{
    return now_ms - p->timeout_base_ms >= signal_timeout_ms_locked();
}

static bool expire_signal_locked(int64_t now_ms)
{
    if (scan_suspended_locked() || loss_guard_locked(now_ms)) return false;
    bool visible = false;
    for (int i = 0; i < state.devices.count; ++i) {
        ble_presence_t *p = &state.phones[i];
        if (!p->visible || car_connected_locked(i)) continue;
        bool car = slot_is_car(i);
        if (!sample_expired_locked(p, now_ms)) {
            if (!car && !p->awaiting_phone_sample) visible = true;
            continue;
        }
        bool near = p->logic.stable == BLE_CROSSING_NEAR;
        p->visible = false;
        state.stats[i].logged_source = NULL;
        ble_proximity_signal_lost(&p->logic);
        if (!car) end_micro_visit_if_away_locked();
        if (p->awaiting_phone_sample) {
            p->awaiting_phone_sample = false;
            continue;
        }
        if (car) event_log_add("auto", 'I', "车机信号已超时，按其他设备在场情况判断锁车");
        else event_log_add("ble", 'I', "设备%d 信号超时 %ds，末次%s %d dBm，本轮IRK %lu次", i + 1,
                           state.config.signal_timeout_seconds, source_label(state.stats[i].source),
                           p->rssi, (unsigned long)state.stats[i].irk_hits);
        if (near || (state.far_waiting && i == state.departure_slot)) departed_locked(i, true);
    }
    if (visible && state.has_rssi && !state.phones[state.last_slot].visible) select_latest_phone_locked();
    if (visible || !state.has_rssi) return false;
    state.has_rssi = false;
    state.logic.stable = BLE_CROSSING_NONE;
    state.signal_source = "";
    state.resolved_rpa[0] = '\0';
    byd_legacy_phone_lost();
    return true;
}

static void check_loss_lock_locked(int64_t now_ms)
{
    if (state.stay_until_ms || (!state.loss_lock_waiting && !state.far_waiting) || any_near_locked() ||
            state.auto_pending || state.retry_at_ms || state.pending_trigger != BLE_CROSSING_NONE ||
            scan_suspended_locked() || loss_guard_locked(now_ms) ||
            ble_proximity_cooldown_seconds(&state.logic, now_ms) ||
            vehicle_operation_current() == VEHICLE_OP_MICRO ||
            vehicle_operation_current() == VEHICLE_OP_MICRO_DIAG) return;
    const ble_presence_t *p = &state.phones[state.departure_slot];
    if (state.far_waiting && p->rssi > state.config.far) return;
    prepare_trigger_locked(BLE_CROSSING_FAR, p->rssi, state.loss_lock_waiting);
    state.lock_armed = state.loss_lock_waiting = state.far_waiting = false;
    state.logic.next_command_ms = now_ms + state.logic.cooldown_ms;
}

// A large later gain from the same phone can explain a receipt long before arrival.
// These thresholds control one log line only, never the proximity state machine.
static void log_later_signal_locked(int slot, int rssi, int64_t now)
{
    if (!state.watch_unlock_signal || slot != state.auto_request.device) return;
    int64_t elapsed = now - state.last_event_mono_ms;
    if (elapsed > 120000 || state.auto_request.config_session != state.config_session ||
            state.auto_request.approach_generation != state.approach_generation ||
            state.phones[slot].logic.stable != BLE_CROSSING_NEAR) {
        state.watch_unlock_signal = false;
    } else if (elapsed >= 5000 && rssi >= state.last_event.rssi + 12) {
        state.watch_unlock_signal = false;
        event_log_add("auto", 'I', "回执后%lld秒 手机从触发时%d升至%d dBm，同次靠近不补发",
                      (long long)(elapsed / 1000), state.last_event.rssi, rssi);
    }
}

// Count only resolved advertisements, even while connected RSSI is preferred.
// Gaps are measured between two advertisements in the same window.
static void record_irk_locked(int slot, int64_t now_ms)
{
    ble_signal_stats_t *stats = &state.stats[slot];
    if (stats->irk_hits && now_ms > stats->last_irk_ms) {
        int64_t gap = now_ms - stats->last_irk_ms;
        if (gap > stats->max_irk_gap_ms)
            stats->max_irk_gap_ms = gap > UINT32_MAX ? UINT32_MAX : (uint32_t)gap;
    }
    if (stats->irk_hits != UINT32_MAX) ++stats->irk_hits;
    stats->last_irk_ms = now_ms;
}

static bool observe_bound_rssi_locked(int slot, int rssi, const char *source, const char *rpa, int64_t now_ms)
{
    if (scan_suspended_locked()) return false; // late advertisement after scan cancellation
    if (slot < 0 || slot >= state.devices.count) return false;
    bool irk = !strcmp(source, "irk_hw") || !strcmp(source, "irk_rpa");
    if (slot_irk_only(slot) && !irk) return false;
    // Finalize the old visit before counting a packet that arrived ahead
    // of the expiry timer. Keep the last window available while out of range.
    bool car = slot_is_car(slot);
    bool linked_car = car && car_connected_locked(slot);
    if (!car) expire_signal_locked(now_ms);
    ble_presence_t *p = &state.phones[slot];
    if (!p->visible || (car && !linked_car && !loss_guard_locked(now_ms) && sample_expired_locked(p, now_ms)))
        restart_irk_window_locked(slot);
    ble_signal_stats_t *stats = &state.stats[slot];
    stats->wait_since_ms = -1;
    if (irk) record_irk_locked(slot, now_ms);
    if (car) {
        stats->source = source;
        observe_car_locked(slot, rssi, linked_car, now_ms);
        return false;
    }
    // Count the advertisement, but never count two transports as two
    // confirmations while a recent connected sample is available.
    if (irk && p->visible && p->connected_sample && slot_link_locked(slot) &&
        now_ms - p->last_seen_ms <= 1500) return false;
    bool was_near = p->logic.stable == BLE_CROSSING_NEAR;
    // Only a phone can unlock. A car slot still counts as presence elsewhere,
    // so it keeps suppressing the automatic lock while it stays in the cabin.
    bool occupied = any_phone_near_locked() || (was_near && p->awaiting_phone_sample);
    // Waiting for cooldown is not a trigger. Once prepared, a door request
    // retains its direction through queueing, authentication and bounded retries.
    bool waiting = ((state.loss_lock_waiting || state.far_waiting) && !state.micro_lock_hint) ||
                   state.pending_trigger != BLE_CROSSING_NONE || state.auto_pending || state.retry_at_ms;
    if (rssi >= state.config.near) {
        state.loss_lock_waiting = state.far_waiting = false;
    }
    if ((!p->visible || p->awaiting_phone_sample) && ++state.preconnect_session == 0) ++state.preconnect_session;
    p->awaiting_phone_sample = false;
    if (!state.has_rssi) state.presence_session = state.preconnect_session;
    state.last_slot = slot;
    ble_presence_observe(p, &state.config, rssi, now_ms);
    p->connected_sample = !strcmp(source, "connected");
    p->irk_sample = irk;
    stats->source = source;
    log_later_signal_locked(slot, rssi, now_ms);
    bool near = p->logic.stable == BLE_CROSSING_NEAR;
    if (p->logic.stable == BLE_CROSSING_FAR && rssi <= state.config.far)
        end_micro_visit_if_away_locked();
    // Do not rearm a one-shot loss lock while it is still in flight.
    if (!state.stay_until_ms && state.config.auto_lock && near && rssi >= state.config.near &&
            !(state.devices.count == 1 && state.auto_pending && state.auto_request.signal_loss))
        state.lock_armed = true;
    if (near && !occupied) {
        state.logic.previous = state.logic.stable;
        state.logic.stable = BLE_CROSSING_NEAR;
        ++state.approach_generation;
        state.unlock_waiting = !state.stay_until_ms && state.config.auto_unlock && !waiting &&
                               !state.micro_hold && !state.micro_consumed_near &&
                               vehicle_operation_current() != VEHICLE_OP_MICRO;
        state.micro_consumed_near = false;
    } else if (near && !was_near && occupied) {
        event_log_add("auto", 'I', "设备%d 已到车旁，已有设备在场，不重复解锁", slot + 1);
    } else if (was_near && !near) {
        departed_locked(slot, false);
    } else if (!occupied && p->logic.stable == BLE_CROSSING_FAR && !state.loss_lock_waiting) {
        state.logic.stable = BLE_CROSSING_FAR;
    }
    ble_scan_recovery_seen(&state.recovery, now_ms);
    state.has_rssi = true;
    state.bound_rssi = rssi;
    state.bound_seen_ms = now_ms;
    state.bound_sample_ms = now_ms;
    byd_legacy_phone_seen(state.preconnect_session);
    // A bonded connection can arrive well after the first advertisement.
    if (state.config.micro_enabled && p->connected_sample && !state.config.dry_run)
        byd_legacy_preconnect_wake();
    state.signal_source = source;
    if (rpa && rpa[0]) {
        strlcpy(state.resolved_rpa, rpa, sizeof(state.resolved_rpa));
    } else {
        state.resolved_rpa[0] = '\0';
    }
    int delta = rssi - stats->logged_rssi;
    if (delta < 0) delta = -delta;
    if (!stats->logged_source || (now_ms - stats->log_ms >= 3000 &&
            (strcmp(stats->logged_source, source) || delta >= 6)) || now_ms - stats->log_ms >= 30000) {
        stats->logged_rssi = rssi;
        stats->log_ms = now_ms;
        stats->logged_source = source;
        event_log_add("ble", 'I', "设备%d %s %d dBm（%s）近%d/远%d，本轮IRK %lu次",
                      slot + 1, near ? "车旁" : p->logic.stable == BLE_CROSSING_FAR ? "远离" : "确认中",
                      rssi, source_label(source), state.config.near, state.config.far, (unsigned long)stats->irk_hits);
    }
    check_loss_lock_locked(now_ms);
    if (!state.stay_until_ms && near && rssi >= state.config.near && state.unlock_waiting && !state.auto_pending &&
            !state.retry_at_ms && state.pending_trigger == BLE_CROSSING_NONE && now_ms >= state.logic.next_command_ms &&
            vehicle_operation_current() != VEHICLE_OP_MICRO &&
            vehicle_operation_current() != VEHICLE_OP_MICRO_DIAG) {
        state.unlock_waiting = false;
        state.logic.next_command_ms = now_ms + state.logic.cooldown_ms;
        prepare_trigger_locked(BLE_CROSSING_NEAR, rssi, false);
    }
    return state.pending_trigger != BLE_CROSSING_NONE;
}

static void record_nearby_locked(const char address[BLE_ADDR_STR_LEN + 1],
                                 const char name[BLE_NAME_MAX_LEN + 1],
                                 const char *addr_type, int rssi, int64_t now_ms)
{
    for (size_t i = 0; i < state.nearby_count; ++i) {
        if (strcmp(state.nearby[i].address, address) == 0) {
            state.nearby[i].rssi = rssi;
            state.nearby[i].seen_ms = now_ms;
            state.nearby[i].addr_type = addr_type;
            if (name[0] != '\0' && (name != apple_discovery_name || state.nearby[i].name[0] == '\0')) {
                strlcpy(state.nearby[i].name, name, sizeof(state.nearby[i].name));
            }
            return;
        }
    }
    if (state.nearby_count < BLE_NEARBY_MAX) {
        nearby_entry_t *slot = &state.nearby[state.nearby_count++];
        strlcpy(slot->address, address, sizeof(slot->address));
        strlcpy(slot->name, name, sizeof(slot->name));
        slot->addr_type = addr_type;
        slot->rssi = rssi;
        slot->seen_ms = now_ms;
        return;
    }
    size_t victim = 0;
    for (size_t i = 1; i < state.nearby_count; ++i) {
        if (state.nearby[i].rssi < state.nearby[victim].rssi) {
            victim = i;
        }
    }
    if (rssi > state.nearby[victim].rssi || (name[0] != '\0' && state.nearby[victim].name[0] == '\0' &&
                                             rssi >= state.nearby[victim].rssi - 6)) {
        nearby_entry_t *slot = &state.nearby[victim];
        strlcpy(slot->address, address, sizeof(slot->address));
        strlcpy(slot->name, name, sizeof(slot->name));
        slot->addr_type = addr_type;
        slot->rssi = rssi;
        slot->seen_ms = now_ms;
    }
}

static const uint8_t hid_report_map[] = {
    0x05, 0x0C,       // Usage Page (Consumer)
    0x09, 0x01,       // Usage (Consumer Control)
    0xA1, 0x01,       // Collection (Application)
    0x85, 0x01,       // Report ID (1)
    0x15, 0x00,       // Logical Minimum (0)
    0x26, 0xFF, 0x00, // Logical Maximum (255)
    0x19, 0x00,       // Usage Minimum (0, no control)
    0x2A, 0xFF, 0x00, // Usage Maximum (255, includes common media controls)
    0x75, 0x08,       // Report Size (8 bits)
    0x95, 0x01,       // Report Count (1)
    0x81, 0x00,       // Input (Data, Array, Absolute)
    0xC0,             // End Collection
};
_Static_assert(sizeof(hid_report_map) == 25, "Unexpected HID report map length");

static int gatt_hid_access(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr_handle;
    (void)arg;
    static const uint8_t manufacturer[] = "QCBY";
    static const uint8_t pnp_id[] = {0x02, 0xE5, 0x02, 0x01, 0x00, 0x01, 0x00};
    static const uint8_t battery_level[] = {100};
    static const uint8_t hid_information[] = {0x11, 0x01, 0x00, 0x03}; // HID 1.11, RemoteWake | NormallyConnectable
    static const uint8_t report_protocol[] = {0x01};
    static const uint8_t input_report[] = {0x00};
    static const uint8_t report_reference[] = {0x01, 0x01};

    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_DSC) return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    bool descriptor = ctxt->op == BLE_GATT_ACCESS_OP_READ_DSC;
    uint16_t uuid = ble_uuid_u16(descriptor ? ctxt->dsc->uuid : ctxt->chr->uuid);
    if (descriptor || (ctxt->chr->flags & BLE_GATT_CHR_F_READ_ENC) ||
            uuid == 0x2A4C || uuid == 0x2A4E) {
        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        const ble_peer_link_t *link = link_by_handle_locked(conn_handle);
        bool authorized = link && link_slot_locked(link) >= 0;
        xSemaphoreGive(ble_mutex);
        if (!authorized) return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint8_t value;
        uint16_t copied = 0;
        if (OS_MBUF_PKTLEN(ctxt->om) != sizeof(value) ||
                ble_hs_mbuf_to_flat(ctxt->om, &value, sizeof(value), &copied) != 0 || copied != sizeof(value)) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        // Suspend and Exit Suspend both leave the idle input report unchanged.
        if (uuid == 0x2A4C) return value <= 1 ? 0 : BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        // This device only implements Report Protocol.
        if (uuid == 0x2A4E) return value == report_protocol[0] ? 0 : BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    }

    const uint8_t *value;
    size_t length;
    if (descriptor && uuid == 0x2908) {
        value = report_reference;
        length = sizeof(report_reference);
    } else if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        switch (uuid) {
        case 0x2A29: value = manufacturer;    length = sizeof(manufacturer) - 1; break;
        case 0x2A50: value = pnp_id;          length = sizeof(pnp_id);          break;
        case 0x2A19: value = battery_level;   length = sizeof(battery_level);   break;
        case 0x2A4A: value = hid_information; length = sizeof(hid_information); break;
        case 0x2A4B: value = hid_report_map;  length = sizeof(hid_report_map);  break;
        case 0x2A4E: value = report_protocol; length = sizeof(report_protocol); break;
        case 0x2A4D: value = input_report;    length = sizeof(input_report);    break;
        default: return BLE_ATT_ERR_READ_NOT_PERMITTED;
        }
    } else {
        return BLE_ATT_ERR_UNLIKELY;
    }
    return os_mbuf_append(ctxt->om, value, length) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static const struct ble_gatt_svc_def gatt_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x180A), // Device Information
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(0x2A29), // Manufacturer Name String
                .access_cb = gatt_hid_access,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(0x2A50), // PnP ID
                .access_cb = gatt_hid_access,
                .flags = BLE_GATT_CHR_F_READ,
            },
            { 0 },
        },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x180F), // Battery
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(0x2A19), // Battery Level
                .access_cb = gatt_hid_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC,
            },
            { 0 },
        },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(BLE_UUID_HID_SVC),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(0x2A4A), // HID Information
                .access_cb = gatt_hid_access,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(0x2A4B), // Report Map
                .access_cb = gatt_hid_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC,
            },
            {
                .uuid = BLE_UUID16_DECLARE(0x2A4C), // HID Control Point
                .access_cb = gatt_hid_access,
                .flags = BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = BLE_UUID16_DECLARE(0x2A4E), // Protocol Mode
                .access_cb = gatt_hid_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = BLE_UUID16_DECLARE(0x2A4D), // Input Report
                .access_cb = gatt_hid_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_NOTIFY |
                         BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC,
                .val_handle = &hid_report_handle,
                .descriptors = (struct ble_gatt_dsc_def[]) {
                    {
                        .uuid = BLE_UUID16_DECLARE(0x2908), // Report Reference
                        .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
                        .access_cb = gatt_hid_access,
                    },
                    { 0 },
                },
            },
            { 0 },
        },
    },
    { 0 },
};

// A plain copy of an IRK-backed identity is not a resolved advertisement.
// Accept controller-resolved identity types or verify the rotating RPA in software.
static int match_advertisement_locked(const char *address, uint8_t type, const uint8_t val[6],
                                      const char **source)
{
    if (type == BLE_ADDR_RANDOM && (val[5] & 0xc0) == 0x40) {
        for (int i = 0; i < state.devices.count; ++i) {
            const ble_binding_t *d = &state.devices.slots[i];
            if (d->has_irk && ble_rpa_matches_irk(val, d->irk)) {
                *source = "irk_rpa";
                return i;
            }
        }
    }
    int i = ble_device_find(&state.devices, address, NULL);
    if (i < 0) return -1;
    bool resolved = type == BLE_ADDR_PUBLIC_ID || type == BLE_ADDR_RANDOM_ID;
    if (state.devices.slots[i].has_irk && !resolved) return -1;
    *source = resolved ? "irk_hw" : "direct";
    return i;
}

static int peer_name_read_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                             struct ble_gatt_attr *attr, void *arg)
{
    (void)arg;
    if (!error || error->status != 0 || !attr || !attr->om) return 0;
    uint16_t len = OS_MBUF_PKTLEN(attr->om);
    if (len == 0) return 0;
    if (len > BLE_NAME_MAX_LEN) len = BLE_NAME_MAX_LEN;
    char raw[BLE_NAME_MAX_LEN + 1] = {0};
    if (ble_hs_mbuf_to_flat(attr->om, raw, len, NULL) != 0) return 0;
    raw[len] = '\0';
    char clean[BLE_NAME_MAX_LEN + 1] = {0};
    ble_sanitize_name(raw, clean, false);
    if (!clean[0]) return 0;
    int updated_slot = -1;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    ble_peer_link_t *link = link_by_handle_locked(conn_handle);
    int slot = (link && link->phase == LINK_ACTIVE) ? link_slot_locked(link) : -1;
    if (slot >= 0 && is_default_device_name(state.devices.slots[slot].name)) {
        ble_devices_t next = state.devices;
        memcpy(next.slots[slot].name, clean, sizeof(next.slots[slot].name));
        if (persist_list_locked(&next)) {
            save_config_nvs_locked();
            updated_slot = slot;
        }
    }
    xSemaphoreGive(ble_mutex);
    if (updated_slot >= 0) {
        event_log_add("ble", 'I', "设备%d 已自动识别名称：%s", updated_slot + 1, clean);
    }
    return 0;
}

static int ble_gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_DISC: {
        int rssi = event->disc.rssi;
        if (rssi == 127 || rssi > 20 || rssi < -127) {
            byd_ble_dk_advertisement(&event->disc, NULL);
            byd_legacy_ble_advertisement(&event->disc);
            return 0;
        }
        char address[BLE_ADDR_STR_LEN + 1];
        format_ble_addr(event->disc.addr.val, address);
        const char *addr_kind = ble_classify_address(event->disc.addr.type, event->disc.addr.val);

        char name[BLE_NAME_MAX_LEN + 1] = "";
        struct ble_hs_adv_fields fields = {0};
        bool parsed = ble_hs_adv_parse_fields(&fields, event->disc.data, event->disc.length_data) == 0;
        byd_ble_dk_advertisement(&event->disc, parsed ? &fields : NULL);
        if (parsed && fields.name != NULL && fields.name_len > 0) {
            char raw[BLE_NAME_MAX_LEN + 1];
            size_t copy = fields.name_len < BLE_NAME_MAX_LEN ? fields.name_len : BLE_NAME_MAX_LEN;
            memcpy(raw, fields.name, copy);
            raw[copy] = '\0';
            ble_sanitize_name(raw, name, false);
        }

        int64_t now_ms = now_mono_ms();
        bool wake = false;
        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        const char *src = "";
        int slot = match_advertisement_locked(address, event->disc.addr.type, event->disc.addr.val, &src);
        bool irk_match = slot >= 0 && !strcmp(src, "irk_rpa");
        if (state.discovery_active) {
            const char *display_name = name;
            if (name[0] == '\0') {
                if (slot >= 0) {
                    display_name = state.devices.slots[slot].name;
                } else if (parsed && fields.mfg_data != NULL && fields.mfg_data_len >= 2 &&
                           fields.mfg_data[0] == 0x4C && fields.mfg_data[1] == 0x00) {
                    display_name = apple_discovery_name;
                }
            }
            record_nearby_locked(address, display_name, irk_match ? "resolved" : addr_kind, rssi, now_ms);
        }
        int named_slot = -1;
        if (slot >= 0) {
            if (name[0] != '\0' && is_default_device_name(state.devices.slots[slot].name)) {
                ble_devices_t next = state.devices;
                memcpy(next.slots[slot].name, name, sizeof(next.slots[slot].name));
                if (persist_list_locked(&next)) {
                    save_config_nvs_locked();
                    named_slot = slot;
                }
            }
            wake = observe_bound_rssi_locked(slot, rssi, src, irk_match ? address : NULL, now_ms);
        }
        xSemaphoreGive(ble_mutex);
        if (named_slot >= 0) event_log_add("ble", 'I', "设备%d 已从广播识别名称：%s", named_slot + 1, name);
        if (wake) notify_worker();
        byd_legacy_ble_advertisement(&event->disc);
        return 0;
    }

    case BLE_GAP_EVENT_DISC_COMPLETE:
        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        state.active_scan_mode = SCAN_MODE_OFF;
        xSemaphoreGive(ble_mutex);
        notify_worker();
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        state.active_adv_mode = ADV_MODE_OFF;
        xSemaphoreGive(ble_mutex);
        notify_worker();
        return 0;

    case BLE_GAP_EVENT_CONNECT: {
        if (event->connect.status != 0) {
            xSemaphoreTake(ble_mutex, portMAX_DELAY);
            state.active_adv_mode = ADV_MODE_OFF;
            xSemaphoreGive(ble_mutex);
            notify_worker();
            return 0;
        }
        uint16_t handle = event->connect.conn_handle;
        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        state.active_adv_mode = ADV_MODE_OFF;
        ble_peer_link_t *link = available_link_locked();
        bool allowed = state.synced && link && !link_by_handle_locked(handle) &&
                       (state.pairing_active || reconnect_mask_locked());
        if (allowed) {
            *link = (ble_peer_link_t){ .phase = LINK_SECURING, .handle = handle,
                .started_ms = now_mono_ms(), .pairing = state.pairing_active };
        }
        xSemaphoreGive(ble_mutex);
        if (!allowed) {
            ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
            notify_worker();
            return 0;
        }
        int rc = ble_gap_security_initiate(handle);
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            event_log_add("ble", 'W', "蓝牙连接加密启动失败（码%d），释放待认证名额", rc);
            xSemaphoreTake(ble_mutex, portMAX_DELAY);
            if (link->phase == LINK_SECURING && link->handle == handle) release_link_locked(link);
            xSemaphoreGive(ble_mutex);
        }
        notify_worker();
        return 0;
    }

    case BLE_GAP_EVENT_ENC_CHANGE: {
        uint16_t handle = event->enc_change.conn_handle;
        struct ble_gap_conn_desc desc;
        bool secure = !event->enc_change.status && !ble_gap_conn_find(handle, &desc) &&
                      desc.sec_state.encrypted && desc.sec_state.bonded;
        char id_addr[BLE_ADDR_STR_LEN + 1] = {0};
        struct ble_store_value_sec sec = {0};
        bool has_irk = false;
        if (secure) {
            format_ble_addr(desc.peer_id_addr.val, id_addr);
            struct ble_store_key_sec key = { .peer_addr = desc.peer_id_addr };
            has_irk = !ble_store_read_peer_sec(&key, &sec) && sec.irk_present;
        }
        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        ble_peer_link_t *link = link_by_handle_locked(handle);
        if (!link || link->phase == LINK_CLOSING) {
            xSemaphoreGive(ble_mutex);
            memset(&sec, 0, sizeof(sec));
            return 0;
        }
        const uint8_t *irk = has_irk ? sec.irk : NULL;
        int slot = secure ? ble_device_find(&state.devices, id_addr, irk) : -1;
        const ble_binding_t *known = slot >= 0 ? &state.devices.slots[slot] : NULL;
        bool reconnect = known && !strcmp(known->mac, id_addr) && known->has_irk && has_irk &&
                         !memcmp(known->irk, irk, BLE_IRK_LEN);
        bool active = link->phase == LINK_ACTIVE;
        bool pairing = link->pairing && state.pairing_active && now_mono_ms() < state.pairing_deadline_ms;
        bool just_paired = false, discard_unbound = false, read_peer_name = false;
        const char *reject = NULL;
        if (!secure) {
            reject = "链路未加密或未绑定";
        } else if (state.clear_bonds_requested || state.remove_count) {
            reject = "绑定列表正在更新";
        } else if (active) {
            if (link_slot_locked(link) != slot || !known || strcmp(known->mac, id_addr) ||
                (known->has_irk && !reconnect)) reject = "连接身份已变化";
        } else if (pairing) {
            if (reconnect && !link->repeat_pairing) {
                // A previously paired phone must not consume the pairing window.
                reject = "已绑定，等待新设备配对";
            } else {
                esp_err_t err = add_device_locked(id_addr, NULL, irk, &slot);
                just_paired = err == ESP_OK;
                end_pairing_locked(just_paired ? "paired" : err == ESP_ERR_NO_MEM ? "full" : "save_failed");
                release_nearby_locked();
                if (!just_paired) {
                    reject = err == ESP_ERR_NO_MEM ? "绑定已满" : "配对保存失败，保留原绑定";
                    discard_unbound = !known;
                } else {
                    event_log_add("ble", 'I', "设备%d 配对成功，IRK%s", slot + 1, has_irk ? "已保存" : "不可用");
                }
            }
        } else if (link->pairing || state.pairing_active) {
            reject = "配对窗口已变化";
        } else if (!reconnect) {
            // Never rewrite a phone identity on an ordinary reconnect.
            reject = "设备未绑定或身份不匹配";
            discard_unbound = !known;
        }
        if (!reject && !active) {
            if (slot_irk_only(slot)) reject = "纯IRK模式，仅接收广播";
            else if (!room_for_locked(slot)) reject = "已连接或本类名额已满，保留广播感应";
        }
        if (reject) {
            release_link_locked(link);
            int64_t now = now_mono_ms();
            if (slot < 0) {
                event_log_add("ble", 'W', "蓝牙连接未保留，%s（码%d）", reject, event->enc_change.status);
            } else if (!state.stats[slot].reject_ms || now - state.stats[slot].reject_ms >= 30000) {
                state.stats[slot].reject_ms = now;
                event_log_add("ble", 'I', "设备%d 连接未保留，%s", slot + 1, reject);
            }
        } else if (!active) {
            attach_peer_locked(link, slot);
            read_peer_name = is_default_device_name(state.devices.slots[slot].name);
            bool car = slot_is_car(slot);
            unsigned capacity = car_limit_locked();
            event_log_add("ble", 'I', "设备%d %s已连接（%u/%u）%s", slot + 1,
                          car ? "车机" : "手机或手表", connected_count_locked(car),
                          car ? capacity : BLE_PEER_LINKS - capacity,
                          car ? "，仅阻止自动锁车" : "，继续扫描其他设备");
        }
        xSemaphoreGive(ble_mutex);
        memset(&sec, 0, sizeof(sec));
        if (reject && (!discard_unbound || ble_gap_unpair(&desc.peer_id_addr) != 0))
            ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        if (read_peer_name) {
            static const ble_uuid16_t gap_name_uuid = BLE_UUID16_INIT(0x2A00);
            int name_rc = ble_gattc_read_by_uuid(handle, 1, 0xFFFF, &gap_name_uuid.u, peer_name_read_cb, NULL);
            if (name_rc != 0) ESP_LOGD(TAG, "peer GAP name read skipped rc=%d", name_rc);
        }
        if (just_paired) byd_legacy_preconnect_wake();
        notify_worker();
        return 0;
    }

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        uint16_t handle = event->repeat_pairing.conn_handle;
        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        ble_peer_link_t *link = link_by_handle_locked(handle);
        bool allow = link && link->phase == LINK_SECURING && link->pairing &&
                     state.pairing_active && now_mono_ms() < state.pairing_deadline_ms;
        xSemaphoreGive(ble_mutex);
        if (!allow) return BLE_GAP_REPEAT_PAIRING_IGNORE;
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(handle, &desc) != 0) {
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
        int rc = ble_store_util_delete_peer(&desc.peer_id_addr);
        if (rc != 0) {
            ESP_LOGW(TAG, "BLE_REPEAT_PAIRING_DELETE_FAILED rc=%d", rc);
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        if (link->phase == LINK_SECURING && link->handle == handle) link->repeat_pairing = true;
        xSemaphoreGive(ble_mutex);
        ESP_LOGI(TAG, "BLE_REPEAT_PAIRING_RETRY");
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    case BLE_GAP_EVENT_SUBSCRIBE:
    case BLE_GAP_EVENT_MTU:
        // NimBLE manages the report CCCD and ATT MTU for this idle HID device.
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        {
            ble_peer_link_t *link = link_by_handle_locked(event->disconnect.conn.conn_handle);
            if (link) {
                int slot = link_slot_locked(link);
                if (slot >= 0) {
                    event_log_add("ble", 'I', "设备%d %s断开（原因%d），%s", slot + 1,
                                  slot_is_car(slot) ? "车机" : "手机或手表", event->disconnect.reason,
                                  slot_is_car(slot) ? "等待信号超时后判断锁车" : "继续监听广播");
                    release_link_locked(link);
                }
                *link = (ble_peer_link_t){0};
            }
        }
        xSemaphoreGive(ble_mutex);
        notify_worker();
        return 0;

    default:
        return 0;
    }
}

static void ble_on_reset(int reason)
{
    ESP_LOGW(TAG, "BLE_RESET reason=%d", reason);
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    state.synced = false;
    for (unsigned i = 0; i < BLE_PEER_LINKS; ++i)
        if (state.links[i].phase == LINK_ACTIVE) release_link_locked(&state.links[i]);
    memset(state.links, 0, sizeof(state.links));
    state.adv_mask = 0;
    state.gap_appearance = 0;
    set_scan_pause_locked(&state.host_suspended, true);
    state.active_scan_mode = SCAN_MODE_OFF;
    state.active_adv_mode = ADV_MODE_OFF;
    xSemaphoreGive(ble_mutex);
    byd_legacy_ble_host_reset();
}

static void ble_on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "BLE address setup failed rc=%d", rc);
        return;
    }
    uint8_t own_addr_type = BLE_OWN_ADDR_PUBLIC;
    rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "BLE address infer failed rc=%d", rc);
        return;
    }
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    state.own_addr_type = own_addr_type;
    state.synced = true;
    set_scan_pause_locked(&state.host_suspended, false);
    xSemaphoreGive(ble_mutex);
    ESP_LOGI(TAG, "BLE_READY key=%s", state.key_name);
    event_log_add("ble", 'I', "蓝牙就绪 (%s)", state.key_name);
    byd_legacy_preconnect_wake();
    notify_worker();
}

static void nimble_host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void apply_scan_mode(scan_mode_t desired, uint8_t own_addr_type)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    bool wifi_enabled = state.wifi_active;
    bool suspended = scan_suspended_locked();
    if (suspended) desired = SCAN_MODE_OFF;
    xSemaphoreGive(ble_mutex);
    if (ble_gap_disc_active()) {
        int rc = ble_gap_disc_cancel();
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            ESP_LOGW(TAG, "ble_gap_disc_cancel rc=%d", rc);
            return;
        }
    }
    if (desired == SCAN_MODE_OFF) {
        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        state.active_scan_mode = SCAN_MODE_OFF;
        xSemaphoreGive(ble_mutex);
        ESP_LOGI(TAG, "BLE_SCAN_POLICY %s", suspended ? "paused" : "off");
        return;
    }

    struct ble_gap_disc_params params = {0};
    params.filter_duplicates = 0;
    params.filter_policy = BLE_HCI_SCAN_FILT_NO_WL;
    params.limited = 0;
    if (desired == SCAN_MODE_DISCOVERY) {
        params.passive = 0;
        params.itvl = 128;   // 80 ms
        params.window = wifi_enabled ? 51 : 80;  // 40% or 62.5%
    } else if (desired == SCAN_MODE_MONITOR_HIGH) {
        // 95% passive scan duty cycle when Wi-Fi is off,
        // maximizing first-packet capture of sparse smartphone RPA bursts at range.
        params.passive = 1;
        params.itvl = 160;   // 100 ms
        params.window = 152; // 95 ms
    } else {
        // 40% passive scan duty cycle while Wi-Fi is enabled.
        params.passive = 1;
        params.itvl = 160;  // 100 ms
        params.window = 64; // 40 ms
    }

    int rc = ble_gap_disc(own_addr_type, BLE_HS_FOREVER, &params, ble_gap_event_cb, NULL);
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (rc == 0) {
        state.active_scan_mode = desired;
        ble_scan_recovery_started(&state.recovery, now_mono_ms());
        ESP_LOGI(TAG, "BLE_SCAN_POLICY %s", wifi_enabled ? "wifi_40pct" :
                 desired == SCAN_MODE_DISCOVERY ? "discovery_62pct" : "bt_95pct");
    } else {
        state.active_scan_mode = SCAN_MODE_OFF;
        if (desired == SCAN_MODE_DISCOVERY) {
            state.discovery_active = false;
            state.scan_state = "failed";
        }
        ESP_LOGW(TAG, "ble_gap_disc mode=%d failed rc=%d", (int)desired, rc);
    }
    xSemaphoreGive(ble_mutex);
}

static void refresh_scan_on_host(struct ble_npl_event *event)
{
    (void)event;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    bool available = state.synced && !state.scan_paused;
    uint8_t own_addr_type = state.own_addr_type;
    scan_mode_t active = state.active_scan_mode;
    scan_mode_t desired = SCAN_MODE_OFF;
    if (state.discovery_active) desired = SCAN_MODE_DISCOVERY;
    else if (state.config.address[0] || state.car_scan) {
        desired = state.wifi_active ? SCAN_MODE_MONITOR_BALANCED : SCAN_MODE_MONITOR_HIGH;
    }
    xSemaphoreGive(ble_mutex);
    if (available && (desired != active || (desired != SCAN_MODE_OFF && !ble_gap_disc_active()))) {
        apply_scan_mode(desired, own_addr_type);
    }
}

bool ble_monitor_car_scan(bool search)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    bool available = state.synced && !scan_suspended_locked();
    state.car_scan = search && available;
    xSemaphoreGive(ble_mutex);
    refresh_scan_on_host(NULL);
    return !search || (available && ble_gap_disc_active());
}

int ble_monitor_pause_scan(uint8_t *own_addr_type)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    bool available = state.synced && !scan_suspended_locked();
    if (available) {
        set_scan_pause_locked(&state.scan_paused, true);
        *own_addr_type = state.own_addr_type;
    }
    xSemaphoreGive(ble_mutex);
    if (!available) return BLE_HS_EBUSY;

    int rc = ble_gap_disc_cancel();
    if (rc && rc != BLE_HS_EALREADY) {
        ble_monitor_release_scan();
        return rc;
    }
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    state.active_scan_mode = SCAN_MODE_OFF;
    state.car_scan = false;
    xSemaphoreGive(ble_mutex);
    return 0;
}

void ble_monitor_release_scan(void)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    set_scan_pause_locked(&state.scan_paused, false);
    xSemaphoreGive(ble_mutex);
    refresh_scan_on_host(NULL);
    notify_worker();
}

uint32_t ble_monitor_preconnect_session(uint32_t *pause_generation, bool *allow_dk)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (pause_generation) *pause_generation = state.preconnect_pause_generation;
    if (allow_dk) *allow_dk = !state.config.auto_unlock || state.config.dk_auto_preconnect;
    int64_t now_ms = now_mono_ms();
    bool eligible = state.synced && !state.stay_until_ms && !scan_suspended_locked() &&
                    !state.config.dry_run && (state.config.auto_unlock || state.config.auto_lock) && state.has_rssi &&
                    now_ms - state.bound_sample_ms < signal_timeout_ms_locked();
    uint32_t session = eligible ? state.preconnect_session : 0;
    xSemaphoreGive(ble_mutex);
    return session;
}

bool ble_monitor_pairing(void)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    bool pairing = state.pairing_active;
    xSemaphoreGive(ble_mutex);
    return pairing;
}

// Called at startup and then exclusively on the NimBLE host task. A failed
// update leaves the old value intact and is retried by the next host poll.
static void apply_gap_appearance(uint16_t appearance)
{
    if (ble_svc_gap_device_appearance_set(appearance) != 0) return;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    state.gap_appearance = appearance;
    bool synced = state.synced;
    xSemaphoreGive(ble_mutex);
    if (synced) notify_worker();
}

// Apply the controller accept list to incoming connection requests only.
// Scanning must continue to receive advertisements from every binding.
static uint8_t filter_mask_locked(void)
{
    uint8_t mask = reconnect_mask_locked();
    for (int i = 0; i < state.devices.count; ++i)
        if (state.devices.slots[i].has_irk && !slot_link_locked(i) && !(mask & (1u << i))) return mask;
    return 0;
}

static bool configure_peer_filter(uint8_t mask)
{
    ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
    int count = 0, used = 0;
    int rc = ble_store_util_bonded_peers(peers, &count, CONFIG_BT_NIMBLE_MAX_BONDS);
    uint8_t missing = mask;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    for (int i = 0; !rc && i < count; ++i) {
        char mac[BLE_ADDR_STR_LEN + 1];
        format_ble_addr(peers[i].val, mac);
        int slot = ble_device_find(&state.devices, mac, NULL);
        if (slot < 0 || !(missing & (1u << slot))) continue;
        missing &= ~(1u << slot);
        peers[used] = peers[i];
        if (peers[used].type == BLE_ADDR_PUBLIC_ID) peers[used].type = BLE_ADDR_PUBLIC;
        if (peers[used].type == BLE_ADDR_RANDOM_ID) peers[used].type = BLE_ADDR_RANDOM;
        ++used;
    }
    xSemaphoreGive(ble_mutex);
    bool enabled = !rc && !missing && used && !ble_gap_wl_set(peers, used);
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (!enabled && !state.filter_failed)
        event_log_add("ble", 'W', "连接过滤暂不可用，改为逐台校验身份和感应模式");
    state.filter_failed = !enabled;
    xSemaphoreGive(ble_mutex);
    return enabled;
}

static void apply_adv_mode(adv_mode_t desired, uint8_t own_addr_type, uint16_t appearance)
{
    if (ble_gap_adv_active()) {
        int rc = ble_gap_adv_stop();
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            ESP_LOGW(TAG, "ble_gap_adv_stop rc=%d", rc);
        }
    }
    if (desired == ADV_MODE_OFF) {
        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        state.active_adv_mode = ADV_MODE_OFF;
        xSemaphoreGive(ble_mutex);
        return;
    }

    struct ble_hs_adv_fields fields = {0};
    ble_uuid16_t uuids[] = { BLE_UUID16_INIT(BLE_UUID_HID_SVC) };
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids16 = uuids;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;
    fields.appearance = appearance;
    fields.appearance_is_present = 1;
    fields.name = (uint8_t *)state.key_name;
    fields.name_len = strlen(state.key_name);
    fields.name_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gap_adv_set_fields rc=%d", rc);
        return;
    }

    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    uint8_t mask = desired == ADV_MODE_RECONNECT ? filter_mask_locked() : 0;
    xSemaphoreGive(ble_mutex);
    struct ble_gap_adv_params adv_params = {0};
    if (mask && configure_peer_filter(mask)) adv_params.filter_policy = BLE_HCI_ADV_FILT_CONN;
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    if (desired == ADV_MODE_PAIRING) {
        adv_params.itvl_min = 96;   // 60 ms
        adv_params.itvl_max = 160;  // 100 ms
    } else {
        // Fast HOGP background reconnect interval (152.5-211.25 ms) catches narrow
        // Android/HyperOS and iOS screen-off scan windows while using <1% airtime.
        adv_params.itvl_min = 244;  // 152.5 ms
        adv_params.itvl_max = 338;  // 211.25 ms
    }

    rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &adv_params, ble_gap_event_cb, NULL);
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (rc == 0) {
        state.active_adv_mode = desired;
        state.adv_mask = mask;
        state.adv_appearance = appearance;
    } else {
        state.active_adv_mode = ADV_MODE_OFF;
        if (desired == ADV_MODE_PAIRING && rc != BLE_HS_EBUSY && rc != BLE_HS_EALREADY &&
                rc != BLE_HS_ENOMEM) {
            end_pairing_locked("failed");
        }
        ESP_LOGW(TAG, "ble_gap_adv_start mode=%d rc=%d", (int)desired, rc);
    }
    xSemaphoreGive(ble_mutex);
}

// This sample belongs to one binding. An authenticated phone may switch
// between connected RSSI and resolved advertisements without changing slots.
static const char *boot_source_issue_locked(int slot, int64_t now)
{
    if (!state.synced || scan_suspended_locked() || state.resume_needs_sample ||
        state.clear_bonds_requested) return "手机监测暂停";
    if (slot < 0 || slot >= state.devices.count || slot_is_car(slot) ||
        !state.devices.slots[slot].has_irk) return "需要已配对手机";
    const ble_presence_t *p = &state.phones[slot];
    if (!p->visible || p->awaiting_phone_sample || p->last_seen_ms < state.last_resume_ms ||
        now < p->last_seen_ms) return "未收到新信号";
    if (p->connected_sample) {
        const ble_peer_link_t *link = slot_link_locked(slot);
        if (!link || slot_irk_only(slot) || p->last_seen_ms < link->started_ms) return "连接样本已失效";
    } else if (!p->irk_sample) return "未识别到配对广播";
    return NULL;
}

static const char *boot_phone_issue_locked(int slot, int64_t now)
{
    const char *issue = boot_source_issue_locked(slot, now);
    if (issue) return issue;
    const ble_presence_t *p = &state.phones[slot];
    if (now - p->last_seen_ms > (p->connected_sample ? BLE_BOOT_CONNECTED_MS : BLE_BOOT_ADVERT_MS))
        return "信号已过期";
    if (p->rssi < state.config.near) return "低于靠近阈值";
    if (p->logic.stable != BLE_CROSSING_NEAR) return "靠近确认包不足";
    return NULL;
}

static bool trigger_current_locked(const ble_auto_request_t *request, int64_t now, bool ac)
{
    if (state.stay_until_ms || request->config_session != state.config_session ||
            request->device >= state.devices.count) return false;
    if (request->lock ? car_present_locked() : slot_is_car(request->device)) return false;
    if (request->boot) {
        // The button selects a direction without fabricating an arrival or a
        // departure. Never transfer its authority to another phone or visit.
        return state.config_saved && !request->signal_loss && request->presence_session && state.has_rssi &&
               request->presence_session == state.presence_session &&
               request->approach_generation == state.approach_generation &&
               request->boot_visit == state.phones[request->device].near_visit &&
               !(ac ? boot_source_issue_locked(request->device, now) : boot_phone_issue_locked(request->device, now));
    }
    if (request->lock ? !state.config.auto_lock : (!state.config.auto_unlock || state.micro_hold)) return false;
    if (request->signal_loss) return request->lock;
    if (!state.has_rssi || request->presence_session != state.presence_session) return false;
    const ble_presence_t *p = &state.phones[request->device];
    return (p->visible && !p->awaiting_phone_sample) || (!request->lock && any_phone_near_locked());
}

// These failures identify a pre-transmission problem. Rejections, missing
// credentials, expired commands and indeterminate delivery are terminal.
static bool transient_before_tx(const char *reason)
{
    static const char *const retryable[] = {
        "control_busy", "maintenance_busy", "vehicle_busy", "device_offline",
        "ble_radio_busy", "ble_connect", "ble_connect_timeout", "dk_connect_failed",
        "ble_link_unavailable", "ble_disc_svc", "ble_disc_chr", "ble_disc_dsc",
        "ble_cccd", "dk_subscription_failed", "ble_wake_ver_timeout", "ble_ka_timeout",
        "signal_changed",
    };
    for (size_t i = 0; reason && i < sizeof(retryable) / sizeof(*retryable); ++i)
        if (strcmp(retryable[i], reason) == 0) return true;
    return false;
}

// Only a not-yet-sent FAR request can become a loss request.
static bool refresh_unsent_locked(ble_auto_request_t *r)
{
    if (!r->boot && r->lock && !r->signal_loss && r->device < state.devices.count &&
            !state.phones[r->device].visible) r->signal_loss = true;
    return trigger_current_locked(r, now_mono_ms(), false);
}

static bool schedule_retry_locked(ble_auto_request_t r, const char *reason, int64_t now, bool was_queued)
{
    if (r.boot && !was_queued) return false; // Never defer a button press behind an unrelated owner.
    // Only the first unsent Legacy approach may recover from an auth timeout.
    // Let the monitor revalidate presence; a preconnection alone is not a trigger.
    bool auth_timeout = was_queued && !r.lock && !r.retries && reason && !strcmp(reason, "ble_auth_timeout");
    if ((!auth_timeout && !transient_before_tx(reason)) || r.retries >= 2 || !refresh_unsent_locked(&r)) return false;
    int64_t due = now + (r.retries ? 2000 : 1000);
    if (due * 1000 >= r.deadline_us) return false;
    // The primary lock can be unsent after the optional shutdown already ran.
    // Never replay an ancillary command on an executor-level retry.
    if (was_queued) r.power_cmd = 0;
    ++r.retries;
    state.retry_request = r;
    state.retry_at_ms = due;
    state.last_event.state = "retrying";
    return true;
}

// Proximity requests may use another independently near phone for unlocking.
// BOOT must keep the original paired phone nearby in either direction.
static int matching_phone_locked(const ble_auto_request_t *r, int64_t now, int64_t not_before)
{
    if (r->boot)
        return !boot_phone_issue_locked(r->device, now) &&
               state.phones[r->device].last_seen_ms >= not_before ? r->device : -1;
    for (unsigned i = 0; i < state.devices.count; ++i) {
        const ble_presence_t *p = &state.phones[i];
        if (slot_is_car(i) || p->awaiting_phone_sample || !p->visible || p->last_seen_ms < state.last_resume_ms || p->last_seen_ms < not_before ||
                now - p->last_seen_ms >= signal_timeout_ms_locked()) continue;
        bool near = p->logic.stable == BLE_CROSSING_NEAR;
        if (i != r->device && (r->lock || !near)) continue;
        return i;
    }
    return -1;
}

static void collect_retry_locked(int64_t now)
{
    if (!state.retry_at_ms) return;
    ble_auto_request_t *r = &state.retry_request;
    if (now * 1000 >= r->deadline_us) {
        cancel_retry_locked("queue_expired");
        return;
    }
    if (state.pending_trigger != BLE_CROSSING_NONE || !refresh_unsent_locked(r)) {
        cancel_retry_locked("signal_changed");
        return;
    }
    if (now < state.retry_at_ms || scan_suspended_locked() || state.auto_pending ||
            vehicle_operation_current() != VEHICLE_OP_IDLE) return;
    if (!r->signal_loss) {
        // Rechecking an old sample on a timer cannot authorize another unlock.
        bool fresh = !r->lock || r->boot;
        int64_t earliest = fresh ? state.retry_at_ms : 0;
        if (fresh && earliest < now - BLE_RETRY_SAMPLE_FRESH_MS)
            earliest = now - BLE_RETRY_SAMPLE_FRESH_MS;
        int device = matching_phone_locked(r, now, earliest);
        if (device < 0) return;
        r->device = device;
    }
    state.pending_trigger = r->lock ? BLE_CROSSING_FAR : BLE_CROSSING_NEAR;
    state.pending_trigger_request = *r;
    state.pending_trigger_rssi = state.phones[r->device].rssi;
    state.retry_at_ms = 0;
}

// The monitor holds ble_mutex through queue admission and publication. The
// executor acquires the same mutex before routing, even on the second S3 core.
static const char *submit_trigger_locked(const ble_auto_request_t *automatic, int rssi, int64_t mono_ms)
{
    const char *action = automatic->lock ? "lock" : "unlock";
    const char *reason = NULL;
    bool dry_run = state.config.dry_run;
    bool accepted = !dry_run && local_admin_submit_auto_control(action, automatic, &reason);
    state.last_event.action = action;
    state.last_event.boot = automatic->boot;
    state.last_event.mode = dry_run ? "dry_run" : "live";
    state.last_event.rssi = rssi;
    state.last_event.at_ms = now_epoch_ms();
    state.last_event_mono_ms = mono_ms;
    if (dry_run) {
        state.last_event.state = "simulated";
        state.last_event.reason = "dry_run_recorded";
    } else if (accepted) {
        state.auto_pending = true;
        state.auto_request = *automatic;
        state.logic.next_command_ms = mono_ms + state.logic.cooldown_ms;
        state.last_event.state = "queued";
        state.last_event.reason = "";
    } else {
        if (!reason) reason = "control_busy";
        state.last_event.state = "not_sent";
        state.last_event.reason = reason;
        schedule_retry_locked(*automatic, reason, mono_ms, false);
        return reason;
    }
    return NULL;
}

static const char *boot_blocked_locked(bool lock, int64_t now)
{
    if (state.stay_until_ms) return "临时驻留中";
    if (vehicle_operation_current() == VEHICLE_OP_MICRO_DIAG) return "微动只读诊断中";
    if (state.config.micro_enabled && ble_micro_press_pending(now)) return "微动按键优先";
    if (state.auto_pending || vehicle_operation_current() != VEHICLE_OP_IDLE) return "设备忙，请稍后再按";
    if (lock && car_present_locked()) return "车机蓝牙在场";
    if (!state.synced || scan_suspended_locked()) return "手机监测暂停";
    if (!has_phone_locked(true)) return "请先配对手机";
    if (!state.config_saved && !state.config.dry_run) return "请先保存蓝牙自动化设置";
    if (!state.has_rssi || !state.presence_session) return "未收到手机信号";
    return NULL;
}

void ble_monitor_submit_boot(bool lock, const char *gesture)
{
    if (!ble_mutex) return;
    const char *label = lock ? "上锁" : "解锁";
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    int64_t now = now_mono_ms();
    const char *why = boot_blocked_locked(lock, now);
    int slot = -1, latest = -1;
    if (!why) {
        for (int i = 0; i < state.devices.count; ++i) {
            const ble_presence_t *p = &state.phones[i];
            if (slot_is_car(i) || !state.devices.slots[i].has_irk || !p->visible) continue;
            if (latest < 0 || p->last_seen_ms > state.phones[latest].last_seen_ms) latest = i;
            if (!boot_phone_issue_locked(i, now) && (slot < 0 || p->last_seen_ms > state.phones[slot].last_seen_ms))
                slot = i;
        }
        if (slot < 0) why = latest < 0 ? "未收到配对手机信号" : boot_phone_issue_locked(latest, now);
    }
    if (slot < 0 && latest < 0) {
        xSemaphoreGive(ble_mutex);
        event_log_add("ctrl", 'W', "%s，%s未发送，%s", gesture, label, why);
        return;
    }
    const ble_presence_t *p = &state.phones[slot < 0 ? latest : slot];
    int rssi = p->rssi, near = state.config.near;
    int64_t age = now - p->last_seen_ms;
    const char *source = p->connected_sample ? "连接" : "广播";
    bool dry = state.config.dry_run;
    if (slot >= 0) {
        ble_auto_request_t command = door_request_locked(lock, slot, rssi, false);
        command.boot = true;
        command.boot_visit = p->near_visit;
        // A validated press supersedes unissued work for this visit. Even if
        // admission fails, do not replay an older potentially opposite action.
        state.pending_trigger = BLE_CROSSING_NONE;
        state.retry_at_ms = 0;
        state.unlock_waiting = state.far_waiting = state.loss_lock_waiting = false;
        state.watch_unlock_signal = false;
        why = submit_trigger_locked(&command, rssi, now);
    }
    xSemaphoreGive(ble_mutex);
    if (why && slot >= 0) {
        event_log_add("ctrl", 'W', "%s，%s未入队 (%s)", gesture, label, why);
        return;
    }
    event_log_add("ctrl", why ? 'W' : 'I', "%s %s%s%s · %s%d dBm，近%d，样本%lldms",
                  gesture, label, why ? "未发送，" : dry ? "演练，未发送" : "已入队",
                  why ? why : "", source, rssi, near, (long long)age);
}

static void handle_pending_trigger(void)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (state.stay_until_ms) {
        bool expired = now_mono_ms() >= state.stay_until_ms;
        if (expired) set_stay_locked(0);
        xSemaphoreGive(ble_mutex);
        if (expired) event_log_add("auto", 'I', "临时驻留到期，等待新的感应事件");
        return;
    }
    if (vehicle_operation_current() == VEHICLE_OP_MICRO ||
        vehicle_operation_current() == VEHICLE_OP_MICRO_DIAG) {
        xSemaphoreGive(ble_mutex);
        return;
    }
    int64_t mono_ms = now_mono_ms();
    if (state.config.micro_enabled && ble_micro_press_pending(mono_ms)) {
        xSemaphoreGive(ble_mutex);
        return;
    }
    collect_retry_locked(mono_ms);
    if (state.pending_trigger == BLE_CROSSING_NONE || scan_suspended_locked() ||
            (state.pending_trigger == BLE_CROSSING_FAR && loss_guard_locked(mono_ms))) {
        xSemaphoreGive(ble_mutex);
        return;
    }
    ble_crossing_t event = state.pending_trigger;
    int rssi = state.pending_trigger_rssi;
    ble_auto_request_t automatic = state.pending_trigger_request;
    bool dry_run = state.config.dry_run;
    int near = state.config.near;
    int far = state.config.far;
    int samples = state.config.near_samples;
    int cooldown = state.config.cooldown_seconds;
    int timeout = state.config.signal_timeout_seconds;
    if (!refresh_unsent_locked(&automatic) || esp_timer_get_time() >= automatic.deadline_us) {
        state.pending_trigger = BLE_CROSSING_NONE;
        xSemaphoreGive(ble_mutex);
        return;
    }
    if (!automatic.signal_loss && matching_phone_locked(&automatic, mono_ms, 0) < 0) {
        xSemaphoreGive(ble_mutex);
        return;
    }
    state.pending_trigger = BLE_CROSSING_NONE;
    const char *action = automatic.lock ? "lock" : "unlock";
    const char *reject_reason = submit_trigger_locked(&automatic, rssi, mono_ms);
    bool deferred = state.retry_at_ms != 0;
    xSemaphoreGive(ble_mutex);

    ESP_LOGI(TAG, "BLE_PROXIMITY_TRIGGER action=%s mode=%s rssi=%d near=%d far=%d cooldown=%d",
             action, dry_run ? "dry_run" : "live", rssi, near, far, cooldown);
    if (dry_run) {
        ESP_LOGI(TAG, "BLE_DRY_RUN_EVENT action=%s rssi=%d", action, rssi);
        if (event == BLE_CROSSING_FAR) {
            event_log_add_critical("auto", 'I', "模拟执行 %s自动锁车序列: %s锁车(07)%s",
                                   automatic.signal_loss ? "信号丢失" : "",
                                   !automatic.power_cmd ? "" : automatic.power_cmd == BYD_CMD_POWER_OFF_ALT ?
                                   "熄火(09) → " : "熄火(08) → ",
                                   !automatic.window_cmd ? "" : automatic.window_cmd == 0x0b ?
                                   " → 关车窗(0B)" : " → 关车窗(0C)");
            return;
        }
        event_log_add_critical("auto", 'I', "演练拟触发 %s (rssi=%d dBm, 阈值 %d/%d)",
                               automatic.auto_unlock_ac ? "靠近解锁 → 开空调" : "靠近解锁", rssi, near, far);
        return;
    }

    if (automatic.boot) {
        event_log_add_critical("ctrl", reject_reason ? 'W' : 'I', "BOOT %s第 %u 次重试%s%s",
                               automatic.lock ? "上锁" : "解锁", (unsigned)automatic.retries,
                               reject_reason ? "未入队 " : "已入队", reject_reason ? reject_reason : "");
    } else if (reject_reason) {
        event_log_add_critical("auto", 'W', "%s%s未入队 (%s, %s)",
                               automatic.signal_loss ? "失联" : "",
                               automatic.lock ? "锁车" : "解锁", reject_reason,
                               deferred ? "等待重试" : "停止重试");
    } else if (!automatic.lock && automatic.retries) {
        event_log_add_critical("auto", 'I', "自动解锁第 %u 次重试已入队 (手机 %d dBm)",
                               (unsigned)automatic.retries, rssi);
    } else if (automatic.signal_loss) {
        event_log_add_critical("auto", 'I', "信号丢失(%ds) 触发实控 自动锁车", timeout);
    } else {
        ESP_LOGI(TAG, "BLE_AUTO_QUEUED action=%s rssi=%d", action, rssi);
        event_log_add_critical("auto", 'I', "触发实控 %s (设备%d %d dBm, 近%d/远%d, 靠近%d包, 已入队)",
                               event == BLE_CROSSING_NEAR ? "靠近解锁" : "远离锁车",
                               (int)automatic.device + 1, rssi, near, far, samples);
    }
}

// Run phone GAP operations on the host. Never hold ble_mutex during
// NimBLE calls. Recheck the handle and its current binding after each poll.
static void poll_peer_on_host(ble_peer_link_t *link)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    uint16_t handle = link->handle;
    link_phase_t phase = link->phase;
    xSemaphoreGive(ble_mutex);
    if (phase == LINK_FREE) return;
    struct ble_gap_conn_desc desc;
    bool found = ble_gap_conn_find(handle, &desc) == 0;
    bool live = found && desc.sec_state.encrypted && desc.sec_state.bonded;
    int8_t rssi = 127;
    if (phase == LINK_ACTIVE && live &&
        (ble_gap_conn_rssi(handle, &rssi) != 0 || rssi < -127 || rssi > 20)) rssi = 127;
    bool terminate = false, wake = false;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (link->phase != LINK_FREE && link->handle == handle) {
        int64_t now = now_mono_ms();
        int slot = link_slot_locked(link);
        if (!found) {
            if (slot >= 0) {
                event_log_add("ble", 'I', "设备%d 连接已失效，继续扫描广播", slot + 1);
                release_link_locked(link);
            }
            *link = (ble_peer_link_t){0};
            wake = true;
        } else if (link->phase == LINK_SECURING) {
            int64_t limit = link->pairing ? 45000 : 12000;
            if (now - link->started_ms > limit || link->pairing != state.pairing_active ||
                state.clear_bonds_requested || state.remove_count) {
                if (now - link->started_ms > limit)
                    event_log_add("ble", 'W', "蓝牙设备认证超时（%lld秒），释放连接名额", (long long)limit / 1000);
                release_link_locked(link);
            }
        } else if (link->phase == LINK_ACTIVE) {
            if (!live || slot < 0 || slot_irk_only(slot)) {
                release_link_locked(link);
            } else if (slot_is_car(slot)) {
                if (rssi != 127) state.stats[slot].source = "connected";
                observe_car_locked(slot, rssi, true, now);
            } else if (rssi != 127 && !scan_suspended_locked()) {
                wake = observe_bound_rssi_locked(slot, rssi, "connected", NULL, now);
            }
        }
        terminate = link->phase == LINK_CLOSING;
    }
    xSemaphoreGive(ble_mutex);
    if (terminate) ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
    if (wake) notify_worker();
}

static void poll_phone_on_host(struct ble_npl_event *event)
{
    (void)event;
    char removed[BLE_MAX_BOUND_DEVICES][BLE_ADDR_STR_LEN + 1];
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (!state.synced) {
        xSemaphoreGive(ble_mutex);
        return;
    }
    uint16_t appearance = state.appearance;
    bool update_appearance = appearance != state.gap_appearance;
    unsigned remove_count = state.remove_count;
    memcpy(removed, state.remove_bonds, sizeof(removed));
    state.remove_count = 0;
    bool do_clear = state.clear_bonds_requested;
    state.clear_bonds_requested = false;
    xSemaphoreGive(ble_mutex);
    for (unsigned i = 0; i < BLE_PEER_LINKS; ++i) poll_peer_on_host(&state.links[i]);
    if (update_appearance) apply_gap_appearance(appearance);
    if (do_clear || remove_count) {
        ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
        int count = 0;
        int rc = ble_store_util_bonded_peers(peers, &count, CONFIG_BT_NIMBLE_MAX_BONDS);
        if (rc) ESP_LOGW(TAG, "BLE list bonds rc=%d", rc);
        for (int i = 0; !rc && i < count; ++i) {
            char mac[BLE_ADDR_STR_LEN + 1];
            format_ble_addr(peers[i].val, mac);
            bool remove = do_clear;
            for (unsigned j = 0; j < remove_count; ++j)
                if (!strcmp(removed[j], mac)) remove = true;
            if (remove && ble_gap_unpair(&peers[i]) != 0)
                ESP_LOGW(TAG, "BLE unpair failed %s", mac);
        }
        notify_worker();
    }
}

static void refresh_radio_scan_on_host(struct ble_npl_event *event)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    bool suspended = scan_suspended_locked();
    bool available = state.synced && !state.scan_paused;
    bool reconfigure_discovery = state.discovery_params_changed &&
                                 state.active_scan_mode == SCAN_MODE_DISCOVERY;
    state.discovery_params_changed = false;
    uint8_t own_addr_type = state.own_addr_type;
    xSemaphoreGive(ble_mutex);

    if (available && (reconfigure_discovery || (suspended && ble_gap_disc_active()))) {
        apply_scan_mode(SCAN_MODE_OFF, own_addr_type);
    }
    if (!suspended) refresh_scan_on_host(event);

    if (!ble_gap_disc_active()) {
        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        if (state.ota_scan_waiter) {
            xTaskNotifyGive(state.ota_scan_waiter);
            state.ota_scan_waiter = NULL;
        }
        xSemaphoreGive(ble_mutex);
    }
}

static adv_mode_t desired_advertising_locked(void)
{
    if (!available_link_locked()) return ADV_MODE_OFF;
    if (state.pairing_active) return ADV_MODE_PAIRING;
    if (reconnect_mask_locked()) return ADV_MODE_RECONNECT;
    return ADV_MODE_OFF;
}

static void ble_monitor_worker(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));

        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        bool synced = state.synced;
        xSemaphoreGive(ble_mutex);
        if (synced) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &poll_phone_event);

        int64_t now_ms = now_mono_ms();
        bool refresh_scan = false;
        bool need_adv = false;
        adv_mode_t desired_adv = ADV_MODE_OFF;
        uint16_t appearance = 0;
        uint8_t own_addr_type = BLE_OWN_ADDR_PUBLIC;
        bool log_scan_done = false;
        size_t done_count = 0;
        bool log_pair_timeout = false;
        bool log_signal_lost = false;

        int lost_timeout_sec = BLE_DEFAULT_SIGNAL_TIMEOUT_SEC;

        bool adv_running = ble_gap_adv_active();
        xSemaphoreTake(ble_mutex, portMAX_DELAY);
        if (state.discovery_active && now_ms >= state.discovery_deadline_ms) {
            state.discovery_active = false;
            state.scan_state = "done";
            log_scan_done = true;
            done_count = state.nearby_count;
        }
        if (state.nearby && now_ms >= state.nearby_expires_ms) release_nearby_locked();
        if (state.pairing_active && now_ms >= state.pairing_deadline_ms) {
            end_pairing_locked("timeout");
            log_pair_timeout = true;
        }
        if (expire_signal_locked(now_ms)) {
            lost_timeout_sec = state.config.signal_timeout_seconds;
            log_signal_lost = !state.loss_lock_waiting;
        }
        check_loss_lock_locked(now_ms);
        log_waiting_peers_locked(now_ms);
        if (state.synced) {
            refresh_scan = !state.scan_paused;
            own_addr_type = state.own_addr_type;
            desired_adv = desired_advertising_locked();
            // On changes, publish only the value already applied by the host.
            appearance = state.gap_appearance;
            need_adv = desired_adv == ADV_MODE_OFF ? state.active_adv_mode != ADV_MODE_OFF :
                       appearance == state.appearance &&
                       (desired_adv != state.active_adv_mode || !adv_running || state.adv_appearance != appearance ||
                        (desired_adv == ADV_MODE_RECONNECT && state.adv_mask != filter_mask_locked()));
        }
        xSemaphoreGive(ble_mutex);

        handle_pending_trigger();
        if (log_scan_done) {
            ESP_LOGI(TAG, "BLE_SCAN_DONE count=%u", (unsigned)done_count);
            event_log_add("ble", 'I', "附近扫描结束，发现 %u 个设备", (unsigned)done_count);
        }
        if (log_pair_timeout) {
            ESP_LOGI(TAG, "BLE_PAIR_TIMEOUT");
            event_log_add("ble", 'W', "手机配对窗口超时关闭");
            byd_legacy_preconnect_wake();
        }
        if (log_signal_lost) {
            ESP_LOGI(TAG, "BLE_SIGNAL_LOST timeout=%ds", lost_timeout_sec);
            event_log_add("ble", 'W', "蓝牙信号丢失（%ds 未收到），已重置近远状态", lost_timeout_sec);
        }
        if (refresh_scan) {
            ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &refresh_scan_event);
        }
        if (need_adv) {
            apply_adv_mode(desired_adv, own_addr_type, appearance);
        }
    }
}

void ble_monitor_start(void)
{
    ble_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(ble_mutex ? ESP_OK : ESP_ERR_NO_MEM);

    uint8_t mac[6] = {0};
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_BT));
    snprintf(state.key_name, sizeof(state.key_name), BLE_KEY_NAME_PREFIX "%02X%02X%02X", mac[3], mac[4], mac[5]);

    esp_err_t nvs_err = nvs_flash_init();
    have_nvs = (nvs_err == ESP_OK) && (nvs_open("qcby_ble", NVS_READWRITE, &ble_nvs) == ESP_OK);
    if (!have_nvs) {
        ESP_LOGW(TAG, "BLE settings will be retained in RAM");
    }

    load_config_nvs();
    event_log_add("ble", 'I', "加载绑定 %u 台 (近%d/远%d, 确认%d包, 失联%ds, %s)",
                  (unsigned)state.devices.count, state.config.near, state.config.far,
                  state.config.near_samples, state.config.signal_timeout_seconds,
                  state.config.dry_run ? "演练" : "实控");
    reset_session_locked();
    unsigned cars = car_limit_locked();
    event_log_add("ble", 'I', "纯IRK %u台，连接名额 手机%u 车机%u 控车1，后台扫描已配置",
                  (unsigned)state.irk_only.count, BLE_PEER_LINKS - cars, cars);

    ESP_ERROR_CHECK(xTaskCreate(ble_monitor_worker, "ble_mon", 4096, NULL, 4, &monitor_task) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(err));
        return;
    }
    ble_hs_cfg.reset_cb = ble_on_reset;
    ble_hs_cfg.sync_cb = ble_on_sync;
    // Never let store overflow evict an earlier family bond.
    ble_hs_cfg.store_status_cb = NULL;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_ERROR_CHECK(ble_gatts_count_cfg(gatt_services) == 0 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(ble_gatts_add_svcs(gatt_services) == 0 ? ESP_OK : ESP_FAIL);
    ble_svc_gap_device_name_set(state.key_name);
    apply_gap_appearance(state.appearance);
    ble_store_config_init();
    ble_npl_event_init(&refresh_scan_event, refresh_radio_scan_on_host, NULL);
    ble_npl_event_init(&poll_phone_event, poll_phone_on_host, NULL);
    byd_legacy_ble_host_ready();

    nimble_port_freertos_init(nimble_host_task);
}

void ble_monitor_get_status(ble_monitor_status_t *out)
{
    memset(out, 0, sizeof(*out));
    int64_t now_ms = now_mono_ms();
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    out->ready = state.synced;
    out->scanning = state.discovery_active;
    out->scan_state = state.scan_state;
    out->scan_count = state.nearby_count;
    out->pairing = state.pairing_active;
    out->pair_state = state.pair_state;
    if (state.pairing_active && state.pairing_deadline_ms > now_ms) {
        out->pair_remaining_sec = (state.pairing_deadline_ms - now_ms + 999) / 1000;
    }
    strlcpy(out->key_name, state.key_name, sizeof(out->key_name));
    out->appearance = state.appearance;
    out->phone_links = connected_count_locked(false);
    out->car_links = connected_count_locked(true);
    out->car_limit = car_limit_locked();
    out->phone_limit = BLE_PEER_LINKS - out->car_limit;
    out->connected = out->phone_links != 0;
    out->signal_source = state.signal_source ? state.signal_source : "";
    strlcpy(out->resolved_rpa, state.resolved_rpa, sizeof(out->resolved_rpa));

    out->bound_count = state.devices.count;
    for (unsigned i = 0; i < out->bound_count; ++i) {
        const ble_binding_t *d = &state.devices.slots[i];
        const ble_presence_t *p = &state.phones[i];
        ble_device_status_t *dst = &out->devices[i];
        memcpy(dst->mac, d->mac, sizeof(dst->mac));
        memcpy(dst->name, d->name, sizeof(dst->name));
        dst->has_irk = d->has_irk;
        dst->state = p->logic.stable;
        dst->car = slot_is_car((int)i);
        dst->car_connected = car_connected_locked(i);
        dst->connected = slot_link_locked(i) != NULL;
        dst->irk_only = slot_irk_only(i);
        const ble_signal_stats_t *stats = &state.stats[i];
        dst->signal_source = stats->source ? stats->source : "";
        dst->irk_hits = stats->irk_hits;
        dst->max_irk_gap_ms = stats->max_irk_gap_ms;
        dst->last_irk_age_ms = stats->irk_hits ? (now_ms > stats->last_irk_ms ? now_ms - stats->last_irk_ms : 0) : -1;
        dst->sample_age_ms = stats->source ? (now_ms > p->last_seen_ms ? now_ms - p->last_seen_ms : 0) : -1;
        dst->visible = p->visible && !p->awaiting_phone_sample;
        dst->rssi = p->rssi;
        dst->last_seen_ms = dst->visible ? p->last_seen_ms : 0;
    }
    out->config = state.config;
    out->stay_minutes = state.stay_minutes;
#if CONFIG_IDF_TARGET_ESP32S3
    out->tx_brightness = state.tx_brightness;
    out->rgb_brightness = state.rgb_brightness;
#endif
    if (state.has_rssi) {
        const ble_binding_t *d = &state.devices.slots[state.last_slot];
        memcpy(out->config.address, d->mac, sizeof(d->mac));
        memcpy(out->config.name, d->name, sizeof(d->name));
        out->config.has_irk = d->has_irk;
    }
    // Never copy raw IRK bytes out to status consumers.
    memset(out->config.irk, 0, sizeof(out->config.irk));
    out->saved = state.config_saved;
    out->auto_pending = state.auto_pending;
    out->last_event = state.last_event;
    if (state.last_event_mono_ms > 0) {
        out->last_event.age_ms = now_ms - state.last_event_mono_ms;
    }

    int64_t signal_now = scan_suspended_locked() ? state.radio_paused_ms : now_ms;
    bool fresh_rssi = state.has_rssi && !ble_scan_recovery_missing(&state.recovery, signal_now, signal_timeout_ms_locked());
    out->has_rssi = fresh_rssi;
    if (fresh_rssi) {
        out->rssi = state.bound_rssi;
        out->rssi_age_ms = signal_now - state.bound_seen_ms;
    }

    if (state.stay_until_ms) {
        int64_t left = state.stay_until_ms - now_ms;
        out->stay_remaining_sec = left > 0 ? (int)((left + 999) / 1000) : 1;
        out->detail = "stay_mode";
    } else if (!state.synced) {
        out->detail = "ble_unavailable";
    } else if (state.config.address[0] == '\0') {
        out->detail = "unbound";
    } else if (!ble_automation_enabled(&state.config)) {
        out->detail = fresh_rssi ? "monitoring_only" : "auto_disabled";
    } else if (state.config.micro_enabled && !state.config.auto_unlock && !state.config.auto_lock) {
        out->detail = "micro_enabled";
    } else if (state.auto_pending) {
        out->detail = "auto_busy";
    } else if (state.retry_at_ms) {
        out->detail = "retrying";
    } else if (scan_suspended_locked()) {
        out->detail = "monitor_paused";
    } else if (!fresh_rssi) {
        out->detail = "searching";
    } else if (state.config.micro_enabled && !state.config.dry_run && now_ms < state.reverse_guard_until_ms) {
        out->detail = "micro_reverse_guard";
    } else if (state.micro_hold && state.config.auto_unlock) {
        out->detail = "micro_hold";
    } else {
        out->cooldown_remaining = ble_proximity_cooldown_seconds(&state.logic, now_ms);
        out->detail = ble_proximity_signal_detail(&state.logic, state.bound_rssi, now_ms);
    }
    xSemaphoreGive(ble_mutex);
}

static int compare_nearby_desc(const void *a, const void *b)
{
    const ble_nearby_device_t *da = a;
    const ble_nearby_device_t *db = b;
    if (da->rssi != db->rssi) return db->rssi - da->rssi;
    return strcmp(da->address, db->address);
}

size_t ble_monitor_get_devices(ble_nearby_device_t *out, size_t max_count,
                               bool *scanning, const char **scan_state)
{
    int64_t now_ms = now_mono_ms();
    size_t count = 0;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (scanning) *scanning = state.discovery_active;
    if (scan_state) *scan_state = state.scan_state;
    count = state.nearby_count < max_count ? state.nearby_count : max_count;
    for (size_t i = 0; i < count; ++i) {
        strlcpy(out[i].address, state.nearby[i].address, sizeof(out[i].address));
        ble_sanitize_name(state.nearby[i].name, out[i].name, true);
        out[i].addr_type = state.nearby[i].addr_type ? state.nearby[i].addr_type : "public";
        out[i].rssi = state.nearby[i].rssi;
        out[i].age_ms = now_ms - state.nearby[i].seen_ms;
    }
    xSemaphoreGive(ble_mutex);
    if (count > 1) {
        qsort(out, count, sizeof(out[0]), compare_nearby_desc);
    }
    return count;
}

esp_err_t ble_monitor_scan_start(void)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (state.synced) {
        if (!state.nearby) state.nearby = calloc(BLE_NEARBY_MAX, sizeof(*state.nearby));
        err = state.nearby ? ESP_OK : ESP_ERR_NO_MEM;
        if (err == ESP_OK) {
            state.nearby_count = 0;
            state.discovery_active = true;
            state.discovery_deadline_ms = now_mono_ms() + BLE_DISCOVERY_DURATION_MS;
            state.nearby_expires_ms = state.discovery_deadline_ms + BLE_DISCOVERY_RESULTS_MS;
            state.scan_state = "scanning";
        }
    }
    xSemaphoreGive(ble_mutex);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "BLE_SCAN_START");
        notify_worker();
    }
    return err;
}

void ble_monitor_scan_stop(void)
{
    bool was_scanning = false;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (state.discovery_active) {
        state.discovery_active = false;
        state.scan_state = "done";
        state.nearby_expires_ms = now_mono_ms() + BLE_DISCOVERY_RESULTS_MS;
        was_scanning = true;
    }
    xSemaphoreGive(ble_mutex);
    if (was_scanning) {
        ESP_LOGI(TAG, "BLE_SCAN_STOP");
        notify_worker();
    }
}

esp_err_t ble_monitor_pair_start(void)
{
    bool ok = false;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (state.devices.count == BLE_MAX_BOUND_DEVICES) {
        state.pair_state = "full";
        xSemaphoreGive(ble_mutex);
        event_log_add("ble", 'W', "已达 4 台设备上限，请先移除一台再配对");
        return ESP_ERR_NO_MEM;
    }
    if (state.pairing_active) {
        xSemaphoreGive(ble_mutex);
        return ESP_OK;
    }
    if (state.synced) {
        if (vehicle_operation_try_acquire(VEHICLE_OP_PAIRING) != VEHICLE_OP_IDLE) {
            xSemaphoreGive(ble_mutex);
            return ESP_ERR_TIMEOUT;
        }
        set_scan_pause_locked(&state.pairing_active, true);
        byd_legacy_disconnect();
        state.pairing_deadline_ms = now_mono_ms() + BLE_PAIRING_DURATION_MS;
        state.pair_state = "pairing";
        // Keep existing peers unless a full set needs to make room. Release
        // one phone, never the last head-unit guard, to permit a fourth bond.
        for (unsigned i = 0; i < BLE_PEER_LINKS; ++i)
            if (state.links[i].phase == LINK_SECURING) release_link_locked(&state.links[i]);
        if (connected_count_locked(false) + connected_count_locked(true) == BLE_PEER_LINKS) {
            for (int i = BLE_PEER_LINKS - 1; i >= 0; --i) {
                int slot = link_slot_locked(&state.links[i]);
                if (slot >= 0 && !slot_is_car(slot)) {
                    release_link_locked(&state.links[i]);
                    event_log_add("ble", 'I', "设备%d 暂时让出配对名额，保留原绑定", slot + 1);
                    break;
                }
            }
        }
        ok = true;
    }
    xSemaphoreGive(ble_mutex);
    if (ok) {
        ESP_LOGI(TAG, "BLE_PAIR_START name=%s", state.key_name);
        notify_worker();
    }
    return ok ? ESP_OK : ESP_ERR_INVALID_STATE;
}

void ble_monitor_pair_stop(void)
{
    bool was_pairing = false;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (state.pairing_active) {
        end_pairing_locked("idle");
        was_pairing = true;
    }
    xSemaphoreGive(ble_mutex);
    if (was_pairing) {
        ESP_LOGI(TAG, "BLE_PAIR_STOP");
        byd_legacy_preconnect_wake();
        notify_worker();
    }
}

esp_err_t ble_monitor_unbind(const char *mac)
{
    char normalized[BLE_ADDR_STR_LEN + 1];
    if (mac && (!ble_normalize_address(mac, normalized) || !normalized[0])) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    ble_devices_t list = state.devices;
    int slot = mac ? ble_device_find(&list, normalized, NULL) : -1;
    if (mac && (slot < 0 || state.remove_count == BLE_MAX_BOUND_DEVICES)) {
        xSemaphoreGive(ble_mutex);
        return slot < 0 ? ESP_ERR_INVALID_ARG : ESP_ERR_INVALID_STATE;
    }
    if (mac) {
        --list.count;
        memmove(&list.slots[slot], &list.slots[slot + 1], (list.count - slot) * sizeof(list.slots[0]));
        memset(&list.slots[list.count], 0, sizeof(list.slots[0]));
    } else {
        list.count = 0;
        memset(list.slots, 0, sizeof(list.slots));
    }
    if (!persist_list_locked(&list)) {
        xSemaphoreGive(ble_mutex);
        return ESP_FAIL;
    }
    // The binding list is authoritative. A power cut before cleanup is safe:
    // load_car_record ignores addresses absent from devices_v1.
    int ci = mac ? car_index_locked(normalized) : -1;
    if (ci >= 0 || (!mac && state.cars.count)) {
        if (mac) remove_mark(&state.cars, ci);
        else state.cars = (ble_mac_record_t){.magic = BLE_CAR_MAGIC, .version = 1};
        if (!save_marks_locked(BLE_CAR_NVS_KEY, &state.cars))
            event_log_add("ble", 'W', "解绑已保存，旧车机标记将在加载时忽略");
    }
    int mi = mac ? mark_index(&state.irk_only, normalized) : -1;
    if (mi >= 0 || (!mac && state.irk_only.count)) {
        if (mac) remove_mark(&state.irk_only, mi);
        else state.irk_only = (ble_mac_record_t){.magic = BLE_IRK_ONLY_MAGIC, .version = 1};
        if (!save_marks_locked(BLE_IRK_ONLY_KEY, &state.irk_only))
            event_log_add("ble", 'W', "已移除设备，旧感应模式将在加载时忽略");
    }
    save_config_nvs_locked();
    end_pairing_locked("idle");
    if (mac) {
        memcpy(state.remove_bonds[state.remove_count++], normalized, sizeof(normalized));
        memmove(&state.phones[slot], &state.phones[slot + 1], (list.count - slot) * sizeof(state.phones[0]));
        memset(&state.phones[list.count], 0, sizeof(state.phones[0]));
        memmove(&state.stats[slot], &state.stats[slot + 1], (list.count - slot) * sizeof(state.stats[0]));
        memset(&state.stats[list.count], 0, sizeof(state.stats[0]));
    } else {
        state.clear_bonds_requested = true;
        memset(state.phones, 0, sizeof(state.phones));
        memset(state.stats, 0, sizeof(state.stats));
    }
    for (unsigned i = 0; i < BLE_PEER_LINKS; ++i)
        if (state.links[i].phase == LINK_SECURING) release_link_locked(&state.links[i]);
    rebalance_links_locked();
    // A list edit invalidates queued indices and must never simulate departure.
    discard_triggers_locked("config_changed");
    state.lock_armed = any_near_locked();
    state.logic.stable = any_phone_near_locked() ? BLE_CROSSING_NEAR : BLE_CROSSING_NONE;
    select_latest_phone_locked();
    if (!state.has_rssi && !car_present_locked()) reset_session_locked();
    xSemaphoreGive(ble_mutex);
    event_log_add("ble", 'I', "已移除蓝牙设备 %s", mac ? normalized : "全部");
    notify_worker();
    return ESP_OK;
}

esp_err_t ble_monitor_bind(const char *address, const char *name)
{
    char mac[BLE_ADDR_STR_LEN + 1];
    if (!ble_normalize_address(address, mac)) return ESP_ERR_INVALID_ARG;
    if (!mac[0]) return ble_monitor_unbind(NULL); // Legacy /bind clear
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    esp_err_t err = add_device_locked(mac, name, NULL, NULL);
    if (err == ESP_OK) {
        release_nearby_locked();
        if (state.devices.count == BLE_MAX_BOUND_DEVICES) {
            end_pairing_locked("full");
        }
    }
    xSemaphoreGive(ble_mutex);
    if (err == ESP_OK) event_log_add("ble", 'I', "绑定设备 %s", mac);
    notify_worker();
    return err;
}

esp_err_t ble_monitor_update_config(bool auto_unlock, bool auto_lock, bool dry_run,
                               int near, int far, int cooldown_seconds,
                               int signal_timeout_seconds, int near_samples, bool dk_auto_preconnect, bool unlock_ac, bool micro_enabled,
                               bool micro_compat28, bool power_off, uint8_t power_cmd, bool close_windows, uint8_t window_cmd,
                               int lock_step_ms, const char **error_message)
{
    if (lock_step_ms < 0 || lock_step_ms > BLE_LOCK_STEP_MAX_MS || lock_step_ms % BLE_LOCK_STEP_UNIT_MS) {
        if (error_message) *error_message = "联动指令间隔须为 0～3000 毫秒，按 100 毫秒递增";
        return ESP_ERR_INVALID_ARG;
    }
    if (!byd_power_command(power_cmd) || (window_cmd != 0x0c && window_cmd != 0x0b) ||
            !ble_validate_thresholds(near, far, cooldown_seconds, signal_timeout_seconds, near_samples)) {
        if (error_message) *error_message = "Invalid thresholds, cooldown, timeout or near samples";
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (auto_unlock && state.devices.count && !has_phone_locked(false)) {
        xSemaphoreGive(ble_mutex);
        if (error_message) *error_message = "只有车机时无法靠近解锁，请先绑定手机";
        return ESP_ERR_INVALID_ARG;
    }
    if (micro_enabled && !has_phone_locked(true)) {
        xSemaphoreGive(ble_mutex);
        if (error_message) *error_message = "请先配对手机，车机和固定地址绑定不能启用微动开关";
        return ESP_ERR_INVALID_ARG;
    }
    if ((micro_enabled || auto_unlock || auto_lock) && state.config.address[0] == '\0') {
        xSemaphoreGive(ble_mutex);
        if (error_message) *error_message = "Bind a Bluetooth device first";
        return ESP_ERR_INVALID_ARG;
    }
    unlock_ac = auto_unlock && unlock_ac;
    const ble_automation_config_t *old = &state.config;
    // Do not change the interpretation of a press while its action is pending.
    if (old->micro_compat28 != micro_compat28 && vehicle_operation_current() == VEHICLE_OP_MICRO) {
        xSemaphoreGive(ble_mutex);
        if (error_message) *error_message = "正在处理微动按键，请稍后切换兼容模式";
        return ESP_ERR_INVALID_ARG;
    }
    bool new_lock_policy = old->auto_lock != auto_lock || old->dry_run != dry_run;
    bool thresholds_changed = old->near != near || old->far != far || old->near_samples != near_samples;
    bool policy_changed = thresholds_changed || old->micro_enabled != micro_enabled ||
                          old->micro_compat28 != micro_compat28 ||
                          old->auto_unlock != auto_unlock ||
                          old->auto_lock != auto_lock || old->dry_run != dry_run ||
                          old->signal_timeout_seconds != signal_timeout_seconds ||
                          old->cooldown_seconds != cooldown_seconds;
    if (state.config_saved && !policy_changed && old->auto_lock_power_off == power_off &&
            old->dk_auto_preconnect == dk_auto_preconnect && old->auto_unlock_ac == unlock_ac &&
            old->power_off_cmd == power_cmd && old->auto_lock_close_windows == close_windows &&
            old->close_window_cmd == window_cmd && old->lock_step_ms == lock_step_ms) {
        xSemaphoreGive(ble_mutex);
        return ESP_OK;
    }
    state.config.dk_auto_preconnect = dk_auto_preconnect;
    state.config.auto_unlock_ac = unlock_ac;
    state.config.micro_enabled = micro_enabled;
    state.config.micro_compat28 = micro_compat28;
    state.config.auto_lock_power_off = power_off;
    state.config.power_off_cmd = power_cmd;
    state.config.auto_lock_close_windows = close_windows;
    state.config.close_window_cmd = window_cmd;
    state.config.lock_step_ms = (uint16_t)lock_step_ms;
    ble_config_update(&state.config, auto_unlock, auto_lock, dry_run, near, far,
                      cooldown_seconds, signal_timeout_seconds, near_samples);
    bool saved = save_config_nvs_locked();
    if (!saved) {
        // A later phone pairing also persists the automation record. Do not
        // let that accidentally turn an unsaved BOOT linkage into a live one.
        state.config.auto_lock_power_off = state.config.auto_lock_close_windows = false;
        state.config.micro_enabled = false;
        state.config.auto_unlock = false;
        state.config.auto_unlock_ac = false;
        state.config.auto_lock = false;
    }
    // Invalidate already prepared commands, never turn a settings save into a
    // new arrival. Keep physical presence and the existing cooldown deadline.
    if (++state.config_session == 0) ++state.config_session;
    state.pending_trigger = BLE_CROSSING_NONE;
    cancel_retry_locked("config_changed");
    if (!saved || policy_changed) {
        state.loss_lock_waiting = state.far_waiting = state.unlock_waiting = false;
    }
    if (!state.config.auto_lock || new_lock_policy) state.lock_armed = false;
    state.logic.auto_unlock = state.config.auto_unlock;
    state.logic.auto_lock = state.config.auto_lock;
    state.logic.cooldown_ms = (int64_t)cooldown_seconds * 1000;
    if (thresholds_changed) {
        for (unsigned i = 0; i <= state.devices.count; ++i) {
            ble_proximity_logic_t *logic = i ? &state.phones[i - 1].logic : &state.logic;
            logic->near = near;
            logic->far = far;
            logic->near_samples = near_samples;
            ble_proximity_reset_candidate(logic);
        }
    }
    xSemaphoreGive(ble_mutex);
    byd_legacy_preconnect_wake();

    notify_worker();
    if (!saved) {
        if (error_message) *error_message = "蓝牙配置保存失败，实控已在本次运行停用，重启可能恢复上次配置";
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "BLE_CONFIG_UPDATED autoUnlock=%d autoLock=%d dryRun=%d near=%d far=%d cooldown=%d timeout=%d nearSamples=%d",
             auto_unlock, auto_lock, dry_run, near, far, cooldown_seconds, signal_timeout_seconds, near_samples);
    event_log_add("auto", 'I', "配置已保存 解锁=%d 空调=%d 锁车=%d %s 近%d/远%d 确认%d包 冷却%ds 失联%ds",
                  auto_unlock ? 1 : 0, unlock_ac ? 1 : 0, auto_lock ? 1 : 0,
                  dry_run ? "演练" : "实控", near, far, near_samples, cooldown_seconds, signal_timeout_seconds);
    return ESP_OK;
}

// AC inherits the confirmed approach, not the instantaneous entry threshold.
// Select a phone from that visit, preferring the original if its sample is fresh.
// An unconfirmed FAR candidate is still NEAR until the normal departure filter fires.
static const char *ac_signal_locked(const ble_auto_request_t *r, int64_t now, bool writing, int *slot)
{
    if (state.resume_needs_sample || scan_suspended_locked()) return "ac_paused";
    if (!state.has_rssi) return "ac_lost";
    if (!r->presence_session || r->presence_session != state.presence_session ||
        r->approach_generation != state.approach_generation) return "ac_visit_changed";
    // The AC step uses the usual 1 s freshness check and waits for a new
    // sample below. Only the original BOOT phone can authorize this follow-up.
    if (r->lock || !trigger_current_locked(r, now, true)) return "ac_monitor_changed";

    int recent = -1;
    bool departed = false;
    for (unsigned i = 0; i < state.devices.count; ++i) {
        if (r->boot && i != r->device) continue;
        const ble_presence_t *p = &state.phones[i];
        if (slot_is_car(i) || p->awaiting_phone_sample || !p->visible ||
            p->last_seen_ms > now || now - p->last_seen_ms >= signal_timeout_ms_locked()) continue;
        if (p->logic.stable != BLE_CROSSING_NEAR) {
            if (i == r->device && p->logic.stable == BLE_CROSSING_FAR) departed = true;
            continue;
        }
        if (i == r->device && p->last_seen_ms >= state.last_resume_ms &&
            now - p->last_seen_ms <= BLE_AC_SAMPLE_FRESH_MS) {
            recent = i;
            break;
        }
        if (recent < 0 || p->last_seen_ms > state.phones[recent].last_seen_ms) recent = i;
    }
    if (recent < 0) return departed ? "ac_departed" : "ac_lost";
    *slot = recent;
    int64_t seen = state.phones[recent].last_seen_ms;
    if (seen < state.last_resume_ms || (writing && now - seen > BLE_AC_SAMPLE_FRESH_MS))
        return "near_sample_pending";
    return "";
}

// The door handle still requires a live, authenticated phone connection.
// With multi-link support, pick the earliest-connected nearby phone stably
// (or validate a caller-specified session) so another arriving phone never
// churns an active micro-switch listener.
static int64_t find_near_phone_locked(int64_t now, int64_t preferred_phone, int *out_slot)
{
    if (scan_suspended_locked() || !state.synced || state.clear_bonds_requested) return 0;
    int64_t best_phone = 0;
    int best_slot = -1;
    for (unsigned i = 0; i < BLE_PEER_LINKS; ++i) {
        const ble_peer_link_t *link = &state.links[i];
        int slot = link_slot_locked(link);
        if (slot < 0 || slot_is_car(slot) || slot_irk_only(slot) ||
            !state.devices.slots[slot].has_irk || link->started_ms <= 0) continue;
        const ble_presence_t *p = &state.phones[slot];
        if (!p->visible || !p->connected_sample || p->awaiting_phone_sample ||
            p->last_seen_ms < link->started_ms || now < p->last_seen_ms ||
            now - p->last_seen_ms > 1500 || p->rssi < state.config.near) continue;
        if (preferred_phone > 0) {
            if (link->started_ms == preferred_phone) {
                if (out_slot) *out_slot = slot;
                return link->started_ms;
            }
            continue;
        }
        if (!best_phone || link->started_ms < best_phone ||
            (link->started_ms == best_phone && slot < best_slot)) {
            best_phone = link->started_ms;
            best_slot = slot;
        }
    }
    if (best_phone && out_slot) *out_slot = best_slot;
    return best_phone;
}

// A change of direction alone never cancels a triggered automatic door command.
static bool check_auto_signal(const ble_auto_request_t *automatic, const char *action,
                              const char **reason, bool writing, ble_unlock_sample_t *sample)
{
    const char *why = "";
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    int64_t now_us = esp_timer_get_time();
    int64_t now = now_us / 1000;
    int slot = automatic->device;
    bool ac = strcmp(action, "ac_on") == 0;
    bool unlock = ac || strcmp(action, "unlock") == 0;
    if (sample) *sample = (ble_unlock_sample_t){ .near = state.config.near, .far = state.config.far, .age_ms = -1 };
    if (state.stay_until_ms) {
        why = "stay_mode";
    } else if (now_us >= automatic->deadline_us) {
        why = "queue_expired";
    } else if (automatic->config_session != state.config_session || state.config.dry_run ||
               (!automatic->boot && (unlock ? !state.config.auto_unlock : !state.config.auto_lock)) ||
               (ac && (!automatic->auto_unlock_ac || !state.config.auto_unlock_ac || automatic->signal_loss))) {
        why = "config_changed";
    } else if (ac) {
        why = ac_signal_locked(automatic, now, writing, &slot);
    } else if (automatic->lock && !unlock && car_present_locked()) {
        why = "car_present";
    } else if (automatic->boot) {
        if (strcmp(action, automatic->lock ? "lock" : "unlock")) why = "invalid_action";
        else if (!trigger_current_locked(automatic, now, false)) why = "boot_phone_required";
    } else if ((!unlock && strcmp(action, "lock") != 0) || !automatic->presence_session || automatic->lock == unlock ||
               !trigger_current_locked(automatic, now, false)) {
        why = "signal_changed";
    } else if (state.resume_needs_sample || (automatic->lock && loss_guard_locked(now))) {
        why = "signal_changed";
    } else if (!automatic->signal_loss && matching_phone_locked(automatic, now, 0) < 0) {
        why = "signal_changed";
    }
    if (sample && slot < state.devices.count && !slot_is_car(slot) && !state.phones[slot].awaiting_phone_sample &&
            state.phones[slot].visible && state.phones[slot].last_seen_ms <= now) {
        sample->rssi = state.phones[slot].rssi;
        sample->age_ms = now - state.phones[slot].last_seen_ms;
        sample->connected_sample = state.phones[slot].connected_sample;
        sample->other_phone = slot != automatic->device;
    }
    xSemaphoreGive(ble_mutex);
    if (reason) *reason = why;
    return !why[0];
}

bool ble_monitor_can_submit_auto(const ble_auto_request_t *automatic, const char *action, const char **reason)
{
    return check_auto_signal(automatic, action, reason, false, NULL);
}

bool ble_monitor_can_write_auto(const ble_auto_request_t *automatic, const char *action,
                                const char **reason, ble_unlock_sample_t *sample)
{
    return check_auto_signal(automatic, action, reason, true, sample);
}

static int64_t micro_phone_locked(int64_t now, int64_t preferred_phone, int *out_slot)
{
    if (!state.config.micro_enabled || state.config.dry_run || state.stay_until_ms || state.auto_pending) return 0;
    return find_near_phone_locked(now, preferred_phone, out_slot);
}

int64_t ble_monitor_micro_session(bool *compat28)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (compat28) *compat28 = state.config.micro_compat28;
    int64_t now = now_mono_ms();
    int64_t phone = micro_phone_locked(now, 0, NULL);
    // Do not start a new background connection in front of a prepared
    // automatic command. A press on the existing link still gets priority.
    if (phone && state.pending_trigger != BLE_CROSSING_NONE && !ble_micro_press_pending(now))
        phone = 0;
    xSemaphoreGive(ble_mutex);
    return phone;
}

const char *ble_monitor_begin_micro(int64_t phone, bool compat28, bool lock, int64_t pressed_at)
{
    // Serialize with handle_pending_trigger. A dispatched command already
    // owns CONTROL. Leave it alone, including its verification/AC steps.
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    int64_t now = now_mono_ms();
    const char *why = NULL;
    int slot = -1;
    if (!phone || phone != micro_phone_locked(now, phone, &slot) || slot < 0 ||
        compat28 != state.config.micro_compat28)
        why = "手机或微动设置已变化";
    else if (pressed_at <= 0 || now < pressed_at || now - pressed_at >= MICRO_FAST_SAMPLE_MS)
        why = "按键事件已过期";
    else if (lock && pressed_at < state.reverse_guard_until_ms)
        why = "自动解锁后 3 秒内，忽略反向锁车";
    else if (vehicle_operation_try_acquire(VEHICLE_OP_MICRO) != VEHICLE_OP_IDLE)
        why = "控车任务忙";
    else {
        bool pending = state.pending_trigger != BLE_CROSSING_NONE || state.retry_at_ms || state.unlock_waiting;
        state.micro_consumed_near = !any_phone_near_locked();
        // If this approach began in FAR, require a new, complete FAR sequence
        // to end the visit. A single weak packet must not re-arm unlocking.
        ble_proximity_logic_t *zone = &state.phones[slot].logic;
        if (zone->stable == BLE_CROSSING_FAR) zone->stable = BLE_CROSSING_NONE;
        state.pending_trigger = BLE_CROSSING_NONE;
        state.unlock_waiting = state.far_waiting = state.loss_lock_waiting = false;
        state.watch_unlock_signal = false;
        cancel_retry_locked("micro_priority");
        if (pending) event_log_add("auto", 'I', "微动优先，取消尚未执行的自动任务");
    }
    xSemaphoreGive(ble_mutex);
    return why;
}

int64_t ble_monitor_micro_phone(void)
{
    return ble_monitor_micro_session(NULL);
}

// Diagnostic only. Web control does not require a phone signal.
bool ble_monitor_latest_sample(ble_unlock_sample_t *sample)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    int64_t now = now_mono_ms();
    int slot = state.last_slot;
    bool valid = state.has_rssi && !scan_suspended_locked() &&
                 slot >= 0 && slot < state.devices.count && !slot_is_car(slot) && state.phones[slot].visible &&
                 state.phones[slot].last_seen_ms >= state.last_resume_ms &&
                 now - state.phones[slot].last_seen_ms < signal_timeout_ms_locked();
    if (valid) {
        const ble_presence_t *phone = &state.phones[slot];
        *sample = (ble_unlock_sample_t){ .rssi = phone->rssi, .near = state.config.near,
            .age_ms = now - phone->last_seen_ms, .connected_sample = phone->connected_sample };
    }
    xSemaphoreGive(ble_mutex);
    return valid;
}

void ble_monitor_on_control_update(const char *result, const char *reason, bool pending)
{
    int64_t now_ms = now_mono_ms();
    bool retry_auth = false;
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    if (state.auto_pending) {
        state.last_event.state = result ? result : "";
        state.last_event.reason = reason ? reason : "";
        state.last_event_mono_ms = now_ms;
        state.last_event.at_ms = now_epoch_ms();
        if (!pending) {
            state.watch_unlock_signal = !state.auto_request.lock && result && !strcmp(result, "acknowledged") &&
                                        reason && !strcmp(reason, "ble_ack");
            bool success = result && (!strcmp(result, "confirmed") ||
                           (!strcmp(result, "acknowledged") && reason && !strcmp(reason, "ble_ack")));
            if (success && !state.auto_request.lock) {
                state.reverse_guard_until_ms = now_ms + 3000;
                state.micro_lock_hint = false;
                if (state.auto_request.boot && !strcmp(result, "confirmed"))
                    state.micro_hold = state.micro_consumed_near = false;
            }
            if (result && !strcmp(result, "not_sent")) {
                retry_auth = schedule_retry_locked(state.auto_request, reason, now_ms, true) &&
                             reason && !strcmp(reason, "ble_auth_timeout");
            } else if (success && state.auto_request.lock && !state.auto_request.boot && !state.micro_hold &&
                       state.auto_request.approach_generation != state.approach_generation && state.config.auto_unlock &&
                       state.auto_request.config_session == state.config_session && any_phone_near_locked()) {
                // A separate return crossing occurred during this lock. Never replay
                // an unlock receipt. The new crossing still needs fresh RSSI after cooldown.
                state.unlock_waiting = true;
            }
            state.auto_pending = false;
        }
    }
    xSemaphoreGive(ble_mutex);
    if (retry_auth) event_log_add("auto", 'W', "解锁未发送，车机鉴权超时。1 秒后等待手机新信号重试");
}

#if CONFIG_IDF_TARGET_ESP32S3
bool ble_monitor_read_indicators(bool *wifi, bool *stay, uint8_t *tx, uint8_t *rgb)
{
    // Never block the serial console behind pairing, storage or a BLE callback.
    if (!ble_mutex || xSemaphoreTake(ble_mutex, 0) != pdTRUE) return false;
    *wifi = state.wifi_active;
    *stay = state.stay_until_ms != 0;
    *tx = state.tx_brightness;
    *rgb = state.rgb_brightness;
    xSemaphoreGive(ble_mutex);
    return true;
}
#endif

void ble_monitor_set_wifi_state(bool enabled, bool joining)
{
    if (!ble_mutex) {
        state.wifi_active = enabled;
        state.wifi_joining = joining;
        return;
    }
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    bool changed = state.wifi_active != enabled || state.wifi_joining != joining;
    if (state.wifi_active != enabled) state.discovery_params_changed = true;
    state.wifi_active = enabled;
    set_scan_pause_locked(&state.wifi_joining, joining);
    xSemaphoreGive(ble_mutex);
    if (changed) {
        notify_worker();
        if (!joining) byd_legacy_preconnect_wake();
    }
}

bool ble_monitor_set_ota_scan_paused(bool paused)
{
    xSemaphoreTake(ble_mutex, portMAX_DELAY);
    set_scan_pause_locked(&state.ota_scan_paused, paused);
    state.ota_scan_waiter = paused ? xTaskGetCurrentTaskHandle() : NULL;
    xSemaphoreGive(ble_mutex);
    if (!paused) {
        notify_worker();
        byd_legacy_preconnect_wake();
        ESP_LOGI(TAG, "BLE_OTA_SCAN_RESUMED");
        return true;
    }

    // Wait for NimBLE to cancel discovery on its host task before reading the image.
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &refresh_scan_event);
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(3000))) {
        ESP_LOGI(TAG, "BLE_OTA_SCAN_PAUSED");
        return true;
    }
    return false;
}
#endif
