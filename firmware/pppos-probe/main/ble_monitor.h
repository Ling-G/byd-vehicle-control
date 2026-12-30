#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ble_proximity.h"
#include "esp_err.h"

#define BLE_NEARBY_MAX 32
#define BLE_KEY_NAME_MAX 24
#define BLE_STAY_DEFAULT_MINUTES 30
#define BLE_STAY_MAX_MINUTES 1440

typedef struct {
    char address[BLE_ADDR_STR_LEN + 1];
    char name[BLE_NAME_MAX_LEN + 1];
    const char *addr_type;
    int rssi;
    int64_t age_ms;
} ble_nearby_device_t;

typedef struct {
    const char *action;
    const char *mode;
    bool boot;
    int rssi;
    int64_t at_ms;
    int64_t age_ms;
    const char *state;
    const char *reason;
} ble_last_event_t;

typedef struct {
    char mac[BLE_ADDR_STR_LEN + 1], name[BLE_NAME_MAX_LEN + 1];
    bool has_irk, visible, car, car_connected, connected, irk_only;
    const char *signal_source;
    uint32_t irk_hits, max_irk_gap_ms;
    int64_t last_irk_age_ms, sample_age_ms;
    ble_crossing_t state;
    int rssi;
    int64_t last_seen_ms;
} ble_device_status_t;

typedef struct {
    bool ready;
    unsigned bound_count;
    uint8_t phone_links, car_links, phone_limit, car_limit;
    ble_device_status_t devices[BLE_MAX_BOUND_DEVICES];
    bool scanning;
    const char *scan_state;
    size_t scan_count;
    bool pairing;
    const char *pair_state;
    int64_t pair_remaining_sec;
    char key_name[BLE_KEY_NAME_MAX];
    uint16_t appearance;
    bool connected;
    const char *signal_source;
    char resolved_rpa[BLE_ADDR_STR_LEN + 1];
    ble_automation_config_t config;
    bool saved;
    bool has_rssi;
    int rssi;
    int64_t rssi_age_ms;
    const char *detail;
    int64_t cooldown_remaining;
    int stay_minutes, stay_remaining_sec;
#if CONFIG_IDF_TARGET_ESP32S3
    uint8_t tx_brightness, rgb_brightness;
#endif
    bool auto_pending;
    ble_last_event_t last_event;
} ble_monitor_status_t;

void ble_monitor_start(void);
#if CONFIG_IDF_TARGET_ESP32S3
bool ble_monitor_read_indicators(bool *wifi, bool *stay, uint8_t *tx, uint8_t *rgb);
esp_err_t ble_monitor_set_brightness(int tx, int rgb);
#endif
void ble_monitor_toggle_stay(const char *gesture);
void ble_monitor_submit_boot(bool lock, const char *gesture);
esp_err_t ble_monitor_set_irk_only(const char *mac, bool irk_only, const char **error_message);
esp_err_t ble_monitor_set_car_role(const char *mac, bool car, const char **error_message);
esp_err_t ble_monitor_rename(const char *mac, const char *name, const char **error_message);
esp_err_t ble_monitor_set_appearance(int appearance);
esp_err_t ble_monitor_set_stay_minutes(int minutes);
void ble_monitor_get_status(ble_monitor_status_t *out);
size_t ble_monitor_get_devices(ble_nearby_device_t *out, size_t max_count,
                               bool *scanning, const char **scan_state);
esp_err_t ble_monitor_scan_start(void);
void ble_monitor_scan_stop(void);
esp_err_t ble_monitor_unbind(const char *mac);
esp_err_t ble_monitor_pair_start(void);
void ble_monitor_pair_stop(void);
esp_err_t ble_monitor_bind(const char *address, const char *name);
esp_err_t ble_monitor_update_config(bool auto_unlock, bool auto_lock, bool dry_run,
                               int near, int far, int cooldown_seconds,
                               int signal_timeout_seconds, int near_samples, bool dk_auto_preconnect, bool unlock_ac, bool micro_enabled,
                               bool micro_compat28, bool power_off, uint8_t power_cmd, bool close_windows, uint8_t window_cmd,
                               int lock_step_ms, const char **error_message);
bool ble_monitor_can_submit_auto(const ble_auto_request_t *automatic, const char *action, const char **reason);
bool ble_monitor_can_write_auto(const ble_auto_request_t *automatic, const char *action,
                                const char **reason, ble_unlock_sample_t *sample);
void ble_monitor_on_key_change(void);
// NULL means ownership transferred to the micro worker. Otherwise no action was taken.
const char *ble_monitor_begin_micro(int64_t phone, bool compat28, bool lock, int64_t pressed_at);
void ble_monitor_finish_micro(bool lock, bool verified, bool submitted);
void ble_monitor_manual_unlocked(void);
void ble_monitor_diag_boundary(bool finishing);
void ble_monitor_on_control_update(const char *state, const char *reason, bool pending);
void ble_monitor_set_wifi_state(bool enabled, bool joining);
bool ble_monitor_set_ota_scan_paused(bool paused);
uint32_t ble_monitor_preconnect_session(uint32_t *pause_generation, bool *allow_dk);
bool ble_monitor_latest_sample(ble_unlock_sample_t *sample);
// Positive ID of the current authenticated, nearby phone link, or 0.
int64_t ble_monitor_micro_phone(void);
// Read the phone and the selected channels under the same lock.
int64_t ble_monitor_micro_session(bool *compat28);
bool ble_monitor_pairing(void);
// These scan operations run on the NimBLE host task.
bool ble_monitor_car_scan(bool search);
int ble_monitor_pause_scan(uint8_t *own_addr_type);
void ble_monitor_release_scan(void);
