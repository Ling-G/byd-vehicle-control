#pragma once

#include "byd_ble_dk_codec.h"
#include "byd_legacy_table.h"
#include "cJSON.h"

typedef struct {
    uint64_t expire_time_ms;
    uint8_t version, configured, car_mac[6], car_addr_type, dk_len, dk_bytes[64];
    uint8_t key_slot, protocol_ver;
} byd_dk_key_t;

typedef struct {
    const char *stage;
    const char *message;
    int status;
    uint8_t reply_opcode, reply_status; // Zero opcode means no parsed auth reply.
    int64_t elapsed_ms;
} byd_dk_result_t;

void byd_ble_dk_init(void);
byd_key_family_t byd_key_active(const byd_legacy_config_status_t *legacy);
byd_key_family_t byd_key_selection(void);
const char *byd_key_family_name(byd_key_family_t family);
byd_legacy_mode_t byd_key_control_mode(byd_key_family_t family, byd_legacy_mode_t legacy_mode);
esp_err_t byd_key_select(byd_key_family_t family);
bool byd_ble_dk_open_key(byd_dk_key_t *out);
esp_err_t byd_ble_dk_save(const cJSON *body, const key_write_check_t *check);
esp_err_t byd_ble_dk_set_car_addr_type(uint8_t addr_type);
esp_err_t byd_ble_dk_clear(void);
cJSON *byd_ble_dk_status(byd_key_family_t family);
struct ble_hs_adv_fields;
void byd_ble_dk_advertisement(const struct ble_gap_disc_desc *disc, const struct ble_hs_adv_fields *fields);
void byd_ble_dk_stage(const char *stage);
void byd_ble_dk_log(const char *stage, int64_t elapsed_ms, int rc, uint8_t opcode, uint8_t status);
// The shared car transport owns the connection and serializes both key families.
typedef int (*byd_dk_exchange_fn)(const uint8_t *frame, size_t len, uint8_t expect,
                                 uint8_t reply[16], unsigned timeout_ms, int64_t deadline);
byd_ble_result_t byd_ble_dk_authenticate(const byd_dk_key_t *key, byd_dk_session_t *session,
                                        byd_dk_exchange_fn exchange, int64_t deadline, byd_dk_result_t *out,
                                        bool fast_resume);
byd_ble_result_t byd_ble_auto_lock(byd_key_family_t family, const ble_auto_request_t *automatic,
                                    const char **reason, uint8_t *status);
bool byd_ble_dk_test_auth(byd_dk_result_t *result);
byd_ble_result_t byd_ble_dk_execute(uint8_t cmd, const ble_auto_request_t *automatic,
                                   const char *action, const char **reason, uint8_t *reject_code);
