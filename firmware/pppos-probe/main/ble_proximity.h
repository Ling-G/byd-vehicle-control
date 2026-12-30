#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BLE_ADDR_STR_LEN 17
#define BLE_NAME_MAX_LEN 64
#define BLE_IRK_LEN 16
#define BLE_MAX_BOUND_DEVICES 4

typedef struct {
    char mac[BLE_ADDR_STR_LEN + 1];
    char name[BLE_NAME_MAX_LEN + 1];
    uint8_t irk[BLE_IRK_LEN];
    uint8_t has_irk;
} ble_binding_t;

typedef struct {
    uint32_t magic;
    uint16_t version, count;
    ble_binding_t slots[BLE_MAX_BOUND_DEVICES];
} ble_devices_t;

typedef struct {
    uint32_t config_session;
    uint32_t presence_session;
    uint32_t approach_generation;
    uint32_t boot_visit; // Same phone's visit, even when another phone never leaves.
    bool signal_loss;
    bool lock;
    bool boot; // Physical trigger, same execution policy. Never a loss/away event.
    bool verify_before_lock; // Prior micro lock is only a hint to read again, never proof.
    bool dk_auto_preconnect; // Snapshot for the DK unlock executor. No effect on locking.
    bool auto_unlock_ac; // Opt-in, only for the current approach.
    uint8_t device;
    uint8_t retries; // Only definite pre-transmission failures can consume this budget.
    int trigger_rssi; // Original threshold crossing, including through a queued retry. Diagnostics only.
    int64_t deadline_us;
    uint8_t power_cmd; // Zero skips the pre-lock step.
    uint8_t window_cmd; // Zero skips the post-lock step.
    uint16_t lock_step_ms;
    int64_t lock_retry_after_ms; // Only set on the local copy for a verified 0x41 retry.
} ble_auto_request_t;

// Web commands have a zero-initialized request. A missing phone session on
// a button request must fail the guard, never turn it into a web command.
static inline bool ble_request_has_guard(const ble_auto_request_t *request)
{
    return request && (request->presence_session || request->boot || request->signal_loss);
}

typedef struct {
    int rssi, near, far;
    int64_t age_ms; // -1 when there is no current phone sample.
    bool connected_sample;
    bool other_phone;
} ble_unlock_sample_t;

#define BLE_DEFAULT_NEAR (-85)
#define BLE_DEFAULT_FAR (-90)
#define BLE_DEFAULT_COOLDOWN_SEC 30
#define BLE_LOCK_STEP_DEFAULT_MS 1000
#define BLE_LOCK_STEP_MAX_MS 3000
#define BLE_LOCK_STEP_UNIT_MS 100
#define BLE_DEFAULT_SIGNAL_TIMEOUT_SEC 45
#define BLE_SIGNAL_TIMEOUT_MIN_SEC 8
#define BLE_SIGNAL_TIMEOUT_MAX_SEC 300
#define BLE_DEFAULT_NEAR_SAMPLES 1
#define BLE_NEAR_SAMPLES_MIN 1
#define BLE_NEAR_SAMPLES_MAX 3

#define BLE_PROXIMITY_MIN_SAMPLES 3
#define BLE_PROXIMITY_HOLD_2_MS INT64_C(300)
#define BLE_PROXIMITY_HOLD_MS INT64_C(800)
#define BLE_PROXIMITY_RETRY_MS INT64_C(5000)
#define BLE_SIGNAL_RESUME_GRACE_MS INT64_C(1000) // two connected RSSI poll intervals
#define BLE_RETRY_SAMPLE_FRESH_MS INT64_C(1000)
#define BLE_AC_SAMPLE_FRESH_MS INT64_C(1000)
#define BLE_AC_SAMPLE_WAIT_MS 1000
#define BLE_BOOT_CONNECTED_MS INT64_C(1500)
#define BLE_BOOT_ADVERT_MS INT64_C(4000) // Paired phones can advertise less frequently than the RSSI poll.
#define BLE_SCAN_SIGNAL_TIMEOUT_MS INT64_C(12000)
#define BLE_SCAN_RESTART_AFTER_MS INT64_C(1000)

typedef enum {
    BLE_CROSSING_NONE = 0,
    BLE_CROSSING_NEAR = 1,
    BLE_CROSSING_FAR = 2,
} ble_crossing_t;

typedef struct {
    char address[BLE_ADDR_STR_LEN + 1];
    char name[BLE_NAME_MAX_LEN + 1];
    bool has_irk;
    uint8_t irk[BLE_IRK_LEN];
    bool auto_unlock;
    bool auto_lock;
    bool dry_run;
    bool dk_auto_preconnect;
    bool auto_unlock_ac;
    bool micro_enabled; // Opt-in, independent of proximity unlock.
    bool micro_compat28; // Also listen to 0x28, only when explicitly selected.
    bool auto_lock_power_off;
    bool auto_lock_close_windows;
    uint8_t power_off_cmd;
    uint8_t close_window_cmd;
    uint16_t lock_step_ms;
    int near;
    int far;
    int cooldown_seconds;
    int signal_timeout_seconds;
    int near_samples;
} ble_automation_config_t;

typedef struct {
    int near;
    int far;
    int near_samples;
    int64_t cooldown_ms;
    bool auto_unlock;
    bool auto_lock;
    ble_crossing_t stable;
    ble_crossing_t previous;
    ble_crossing_t candidate;
    int samples;
    int64_t since_ms;
    int64_t next_command_ms;
} ble_proximity_logic_t;

typedef struct {
    int64_t started_at_ms;
    int64_t seen_at_ms;
} ble_scan_recovery_t;

typedef struct {
    // Opposite candidates are mutually exclusive. samples/since_ms count
    // consecutive packets and the first packet time for the active zone.
    ble_proximity_logic_t logic;
    bool visible;
    bool awaiting_phone_sample; // Role changed. Preserve the zone but never reuse head-unit measurements.
    bool connected_sample;
    bool irk_sample; // Only an advertisement resolved by the controller or host.
    uint32_t near_visit;
    int rssi;
    int64_t last_seen_ms, timeout_base_ms;
} ble_presence_t;

int ble_device_find(const ble_devices_t *list, const char *mac, const uint8_t *irk);
int ble_device_put(ble_devices_t *list, const char *mac, const char *name, const uint8_t *irk);
void ble_presence_observe(ble_presence_t *p, const ble_automation_config_t *cfg, int rssi, int64_t now);
bool ble_any_near(const ble_presence_t *phones, unsigned count);

void ble_automation_config_defaults(ble_automation_config_t *config);
bool ble_automation_enabled(const ble_automation_config_t *config);
bool ble_normalize_address(const char *input, char output[BLE_ADDR_STR_LEN + 1]);
void ble_sanitize_name(const char *input, char output[BLE_NAME_MAX_LEN + 1], bool fallback_unnamed);
bool ble_validate_thresholds(int near, int far, int cooldown_seconds,
                             int signal_timeout_seconds, int near_samples);
bool ble_config_bind(ble_automation_config_t *config, const char *address, const char *name);
bool ble_config_bind_paired(ble_automation_config_t *config, const char *address,
                            const char *name, const uint8_t irk_le[BLE_IRK_LEN], bool has_irk);
bool ble_config_update(ble_automation_config_t *config, bool auto_unlock, bool auto_lock,
                       bool dry_run, int near, int far, int cooldown_seconds,
                       int signal_timeout_seconds, int near_samples);

const char *ble_classify_address(uint8_t addr_type, const uint8_t val_le[6]);
bool ble_rpa_matches_irk(const uint8_t rpa_le[6], const uint8_t irk_le[BLE_IRK_LEN]);

void ble_proximity_init(ble_proximity_logic_t *logic, int near, int far,
                        int cooldown_seconds, bool auto_unlock, bool auto_lock,
                        int near_samples);
ble_crossing_t ble_proximity_observe(ble_proximity_logic_t *logic, int rssi, int64_t now_ms);
void ble_proximity_retry_before_command(ble_proximity_logic_t *logic, ble_crossing_t event, int64_t now_ms);
int64_t ble_proximity_cooldown_seconds(const ble_proximity_logic_t *logic, int64_t now_ms);
bool ble_proximity_handled(const ble_proximity_logic_t *logic, ble_crossing_t zone);
void ble_proximity_signal_lost(ble_proximity_logic_t *logic);
void ble_proximity_reset_candidate(ble_proximity_logic_t *logic);
const char *ble_proximity_signal_detail(const ble_proximity_logic_t *logic, int rssi, int64_t now_ms);

void ble_scan_recovery_reset(ble_scan_recovery_t *recovery);
void ble_scan_recovery_started(ble_scan_recovery_t *recovery, int64_t now_ms);
void ble_scan_recovery_seen(ble_scan_recovery_t *recovery, int64_t now_ms);
bool ble_scan_recovery_missing(const ble_scan_recovery_t *recovery, int64_t now_ms, int64_t timeout_ms);
bool ble_scan_recovery_restart_due(const ble_scan_recovery_t *recovery, int64_t now_ms);

bool ble_proximity_self_check(void);
