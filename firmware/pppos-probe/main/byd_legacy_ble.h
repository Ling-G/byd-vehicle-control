#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "ble_proximity.h"

typedef enum {
    BYD_BLE_FIRST,
    BYD_BLE_ONLY,
    BYD_CLOUD_ONLY,
} byd_legacy_mode_t;

typedef enum {
    BYD_KEY_AUTO,
    BYD_KEY_LEGACY,
    BYD_KEY_DK,
} byd_key_family_t;

typedef enum {
    BLE_CTRL_OK,
    BLE_CTRL_FAIL_BEFORE_TX,
    BLE_CTRL_TX_NO_ACK,
    BLE_CTRL_REJECTED,
    BLE_CTRL_AUTH_REJECTED,
    BLE_CTRL_CANCELLED,
} byd_ble_result_t;

typedef enum {
    BYD_CMD_AC_ON = 0x03,
    BYD_CMD_UNLOCK = 0x05,
    BYD_CMD_LOCK = 0x07,
    BYD_CMD_POWER_OFF = 0x08,
    BYD_CMD_POWER_OFF_ALT = 0x09,
    BYD_CMD_CLOSE_WINDOWS_ALT = 0x0b,
    BYD_CMD_CLOSE_WINDOWS = 0x0c,
} byd_command_t;

static inline bool byd_unlock_command(uint8_t cmd)
{
    return cmd == BYD_CMD_UNLOCK;
}

static inline bool byd_power_command(uint8_t cmd)
{
    return cmd == BYD_CMD_POWER_OFF || cmd == BYD_CMD_POWER_OFF_ALT;
}

static inline bool byd_extra_command(uint8_t cmd)
{
    return cmd == BYD_CMD_AC_ON || byd_power_command(cmd) ||
           cmd == BYD_CMD_CLOSE_WINDOWS || cmd == BYD_CMD_CLOSE_WINDOWS_ALT;
}

typedef struct {
    const char *stage;
    const char *last_channel;
    const char *last_error;
    const char *auto_ac_result; // Optional follow-up, separate from the door result.
    int64_t last_ms;
    // Web and BOOT door commands. Both milestones are relative to admission to the queue.
    int64_t control_started_us, sent_ms, ack_ms;
    bool manual_ack;
    bool busy;
    bool connected, authenticated, preconn_hit, cached;
} byd_legacy_progress_t;

static inline bool byd_legacy_may_fallback(byd_legacy_mode_t mode, byd_ble_result_t result)
{
    return mode == BYD_BLE_FIRST && result == BLE_CTRL_FAIL_BEFORE_TX;
}

void byd_legacy_ble_init(void);
bool byd_ble_request_vehicle_read(void);
bool byd_ble_start_diag(unsigned group, unsigned trial);
bool byd_ble_stop_diag(void);
const char *byd_ble_vehicle_read_state(void);
void byd_ble_vehicle_reset(void);
void byd_legacy_ble_host_ready(void);
void byd_legacy_ble_host_reset(void);
struct ble_gap_disc_desc;
void byd_legacy_ble_advertisement(const struct ble_gap_disc_desc *disc);
void byd_legacy_phone_seen(uint32_t session);
void byd_legacy_phone_lost(void);
void byd_legacy_disconnect(void);
bool byd_legacy_pause_preconnect(void);
void byd_legacy_preconnect_wake(void);
bool byd_legacy_begin_settings(void);
void byd_legacy_end_settings(void);
void byd_legacy_get_progress(byd_legacy_progress_t *out);
void byd_legacy_note_channel(const char *channel, int64_t control_started_us);
byd_ble_result_t byd_ble_probe_unlock(byd_key_family_t family, uint8_t car_addr_type,
                                      const char **reason, uint8_t *status);
byd_ble_result_t byd_legacy_execute(uint8_t cmd, const ble_auto_request_t *automatic, const char *action,
                                    const char **reason, uint8_t *reject_code);
