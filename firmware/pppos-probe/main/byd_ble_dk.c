#include "sdkconfig.h"

#if CONFIG_QCBY_VEHICLE_STATUS
#include "byd_ble_dk.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_timer.h"
#include "esp_random.h"
#include "event_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"

static const char *const namespace = "qcby_byd";
static const char *const dk_record = "dk_v1";
static const char *const mode_record = "key_mode_v1";
static SemaphoreHandle_t config_mutex;
static byd_dk_key_t config;
static uint32_t dk_config_revision;
static byd_key_family_t mode;
static _Atomic(const char *) state = "idle";
extern const ble_uuid128_t byd_dk_service;

static bool valid_mac(const uint8_t mac[6])
{
    const uint8_t zeros[6] = {0}, broadcast[6] = {255, 255, 255, 255, 255, 255};
    return memcmp(mac, zeros, 6) && memcmp(mac, broadcast, 6);
}

void byd_ble_dk_init(void)
{
    config_mutex = xSemaphoreCreateMutex();
    configASSERT(config_mutex);
    mode = BYD_KEY_AUTO;
    mbedtls_platform_zeroize(&config, sizeof(config));
    if (!key_store_ready()) return;
    nvs_handle_t nvs;
    if (nvs_open(namespace, NVS_READONLY, &nvs) != ESP_OK) return;
    size_t len = sizeof(config);
    if (nvs_get_blob(nvs, dk_record, &config, &len) != ESP_OK || len != sizeof(config) ||
            config.version != 1 || config.configured != 1 || config.car_addr_type > 1 ||
            !config.dk_len || config.dk_len > BYD_DK_MAX_LEN || !valid_mac(config.car_mac)) {
        mbedtls_platform_zeroize(&config, sizeof(config));
    }
    uint8_t saved;
    if (nvs_get_u8(nvs, mode_record, &saved) == ESP_OK && saved <= BYD_KEY_DK) mode = saved;
    nvs_close(nvs);
}

static bool legacy_configured(const byd_legacy_config_status_t *legacy)
{
    return legacy->car_mac[0] && legacy->has_uid && legacy->has_pwd;
}

byd_key_family_t byd_key_active(const byd_legacy_config_status_t *legacy)
{
    xSemaphoreTake(config_mutex, portMAX_DELAY);
    bool dk = config.configured && key_store_ready();
    byd_key_family_t selected = mode;
    xSemaphoreGive(config_mutex);
    if (!key_store_ready()) return BYD_KEY_AUTO;
    if (dk && selected == BYD_KEY_DK) return BYD_KEY_DK;
    if (legacy_configured(legacy)) return BYD_KEY_LEGACY;
    if (dk && selected == BYD_KEY_AUTO) return BYD_KEY_DK;
    return BYD_KEY_AUTO;
}

// Preserve AUTO on rollback, even when it currently resolves to a configured key.
byd_key_family_t byd_key_selection(void)
{
    xSemaphoreTake(config_mutex, portMAX_DELAY);
    byd_key_family_t selected = mode;
    xSemaphoreGive(config_mutex);
    return selected;
}

const char *byd_key_family_name(byd_key_family_t family)
{
    return family == BYD_KEY_DK ? "dk" : family == BYD_KEY_LEGACY ? "legacy" : "none";
}

byd_legacy_mode_t byd_key_control_mode(byd_key_family_t family, byd_legacy_mode_t legacy_mode)
{
    if (family != BYD_KEY_DK) return legacy_mode;
#if CONFIG_QCBY_ENABLE_4G_MODEM
    return BYD_BLE_FIRST;
#else
    return BYD_BLE_ONLY;
#endif
}

esp_err_t byd_key_select(byd_key_family_t family)
{
    xSemaphoreTake(config_mutex, portMAX_DELAY);
    bool changed = config.configured && mode != family;
    esp_err_t err = family == BYD_KEY_DK && !config.configured ? ESP_ERR_NOT_FOUND :
                    key_store_commit(KEY_SELECT_ONLY, NULL, 0, family, -1);
    if (err == ESP_OK) mode = family;
    xSemaphoreGive(config_mutex);
    if (err == ESP_OK && changed) byd_legacy_disconnect();
    return err;
}

esp_err_t byd_key_commit_legacy(const void *data, size_t len, int preconnect, bool activate)
{
    xSemaphoreTake(config_mutex, portMAX_DELAY);
    bool changed = activate && mode != BYD_KEY_LEGACY;
    esp_err_t err = key_store_commit(KEY_LEGACY_RECORD, data, len,
                                     activate ? BYD_KEY_LEGACY : -1, preconnect);
    if (err == ESP_OK && activate) mode = BYD_KEY_LEGACY;
    xSemaphoreGive(config_mutex);
    if (err == ESP_OK && changed) byd_legacy_disconnect();
    return err;
}

bool byd_ble_dk_open_key(byd_dk_key_t *out)
{
    xSemaphoreTake(config_mutex, portMAX_DELAY);
    *out = key_store_ready() ? config : (byd_dk_key_t){0};
    xSemaphoreGive(config_mutex);
    return out->configured;
}

static int hex_digit(char digit)
{
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
    return -1;
}

static bool parse_hex(const char *value, uint8_t *dst, size_t count, bool mac)
{
    if (strlen(value) != 2 * count + (mac ? count - 1 : 0)) return false;
    for (size_t i = 0; i < count; ++i) {
        int high = hex_digit(*value++);
        int low = hex_digit(*value++);
        if (high < 0 || low < 0) return false;
        dst[mac ? count - 1 - i : i] = (high << 4) | low;
        if (mac && i + 1 < count && *value++ != ':') return false;
    }
    return true;
}

static bool json_uint(const cJSON *item, double limit, uint64_t *value)
{
    if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) ||
            item->valuedouble < 0 || item->valuedouble > limit) return false;
    *value = (uint64_t)item->valuedouble;
    return (double)*value == item->valuedouble;
}

static bool parse_config(const cJSON *body, byd_dk_key_t *next, bool *activate)
{
    const cJSON *item;
    cJSON_ArrayForEach(item, body) {
        if (!item->string || cJSON_GetObjectItemCaseSensitive(body, item->string) != item) return false;
    }
    const cJSON *mac = cJSON_GetObjectItemCaseSensitive(body, "carMac");
    const cJSON *dk = cJSON_GetObjectItemCaseSensitive(body, "dk");
    const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(body, "activate");
    const cJSON *protocol = cJSON_GetObjectItemCaseSensitive(body, "protocol");
    const cJSON *expiry = cJSON_GetObjectItemCaseSensitive(body, "expireTime");
    uint64_t addr_type, slot, version = next->configured ? next->protocol_ver : 1;
    if (!cJSON_IsObject(body) || !cJSON_IsString(mac) ||
            !parse_hex(mac->valuestring, next->car_mac, 6, true) || !valid_mac(next->car_mac) ||
            !json_uint(cJSON_GetObjectItemCaseSensitive(body, "carAddrType"), 1, &addr_type) ||
            !json_uint(cJSON_GetObjectItemCaseSensitive(body, "keySlot"), 255, &slot) ||
            (dk && !cJSON_IsString(dk)) || (enabled && !cJSON_IsBool(enabled)) ||
            (protocol && !json_uint(protocol, 255, &version))) return false;
    if (expiry) {
        if (cJSON_IsNull(expiry)) next->expire_time_ms = 0;
        else if (!json_uint(expiry, 9007199254740991.0, &next->expire_time_ms)) return false;
    }
    if (dk && *dk->valuestring) {
        size_t len = strlen(dk->valuestring);
        memset(next->dk_bytes, 0, sizeof(next->dk_bytes));
        if (len % 2 || len / 2 > BYD_DK_MAX_LEN || !parse_hex(dk->valuestring, next->dk_bytes, len / 2, false)) {
            return false;
        }
        next->dk_len = len / 2;
    }
    if (!next->dk_len) return false;
    next->version = 1;
    next->configured = 1;
    next->car_addr_type = addr_type;
    next->key_slot = slot;
    next->protocol_ver = version;
    *activate = enabled == NULL || cJSON_IsTrue(enabled);
    return true;
}

static esp_err_t save_dk_settings(const byd_dk_key_t *next, byd_key_family_t selected)
{
    esp_err_t err = key_store_commit(KEY_DK_RECORD, next, next ? sizeof(*next) : 0, selected, -1);
    if (err == ESP_OK) {
        if (next ? memcmp(&config, next, sizeof(config)) != 0 : config.configured) ++dk_config_revision;
        if (next) config = *next;
        else mbedtls_platform_zeroize(&config, sizeof(config));
        mode = selected;
        atomic_store(&state, "idle");
    }
    return err;
}

// This entry point applies a tested address and activates that family atomically.
esp_err_t byd_ble_dk_set_car_addr_type(uint8_t addr_type)
{
    if (addr_type > 1) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(config_mutex, portMAX_DELAY);
    byd_dk_key_t next = config;
    next.car_addr_type = addr_type;
    esp_err_t err = config.configured ? save_dk_settings(&next, BYD_KEY_DK) : ESP_ERR_NOT_FOUND;
    mbedtls_platform_zeroize(&next, sizeof(next));
    xSemaphoreGive(config_mutex);
    if (err == ESP_OK) byd_legacy_disconnect();
    return err;
}

static bool check_dk_write(const cJSON *body, const byd_dk_key_t *next, const key_write_check_t *check)
{
    const cJSON *required = cJSON_GetObjectItemCaseSensitive(body, "verify");
    if (!check || !check->id[0]) return required == NULL;
    if (!cJSON_IsTrue(required)) return false;
    const char *secret = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "dk"));
    if (!secret || !*secret || !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "activate")) ||
            !cJSON_GetObjectItemCaseSensitive(body, "protocol") ||
            !cJSON_GetObjectItemCaseSensitive(body, "expireTime")) return false;
    char args[36];
    snprintf(args, sizeof(args), "%u|%u|%llu", next->key_slot, next->protocol_ver,
             (unsigned long long)next->expire_time_ms);
    return key_write_matches(check, "dk", next->car_mac, next->car_addr_type, args,
                             next->dk_bytes, next->dk_len);
}

esp_err_t byd_ble_dk_save(const cJSON *body, const key_write_check_t *check)
{
    xSemaphoreTake(config_mutex, portMAX_DELAY);
    byd_dk_key_t next = config;
    bool activate;
    bool invalidate = false;
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (parse_config(body, &next, &activate) && check_dk_write(body, &next, check)) {
        byd_key_family_t selected = activate ? BYD_KEY_DK :
                                    (!config.configured && mode == BYD_KEY_AUTO ? BYD_KEY_LEGACY : mode);
        invalidate = selected == BYD_KEY_DK || (config.configured && selected == BYD_KEY_AUTO) ||
                     (config.configured && config.car_addr_type != next.car_addr_type);
        err = save_dk_settings(&next, selected);
    }
    mbedtls_platform_zeroize(&next, sizeof(next));
    xSemaphoreGive(config_mutex);
    if (err == ESP_OK && invalidate) byd_legacy_disconnect();
    return err;
}

esp_err_t byd_ble_dk_clear(void)
{
    xSemaphoreTake(config_mutex, portMAX_DELAY);
    bool invalidate = config.configured && mode != BYD_KEY_LEGACY;
    esp_err_t err = save_dk_settings(NULL, mode == BYD_KEY_DK ? BYD_KEY_AUTO : mode);
    xSemaphoreGive(config_mutex);
    if (err == ESP_OK && invalidate) byd_legacy_disconnect();
    return err;
}

static void format_mac(const uint8_t *mac, char out[18])
{
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", mac[5], mac[4], mac[3], mac[2], mac[1], mac[0]);
}

cJSON *byd_ble_dk_status(byd_key_family_t family)
{
    cJSON *out = cJSON_CreateObject();
    if (!out) return NULL;
    xSemaphoreTake(config_mutex, portMAX_DELAY);
    char mac[18] = "";
    if (config.configured) format_mac(config.car_mac, mac);
    cJSON_AddBoolToObject(out, "configured", config.configured);
    cJSON_AddBoolToObject(out, "ready", config.configured && key_store_ready());
    cJSON_AddNumberToObject(out, "configRevision", dk_config_revision);
    cJSON_AddBoolToObject(out, "active", family == BYD_KEY_DK);
    cJSON_AddStringToObject(out, "carMac", mac);
    cJSON_AddNumberToObject(out, "carAddrType", config.car_addr_type);
    cJSON_AddNumberToObject(out, "keySlot", config.key_slot);
    cJSON_AddNumberToObject(out, "dkLen", config.dk_len);
    cJSON_AddNumberToObject(out, "protocol", config.protocol_ver);
    if (config.expire_time_ms) cJSON_AddNumberToObject(out, "expireTime", (double)config.expire_time_ms);
    else cJSON_AddNullToObject(out, "expireTime");
    xSemaphoreGive(config_mutex);
    cJSON_AddStringToObject(out, "state", atomic_load(&state));
    return out;
}

void byd_ble_dk_advertisement(const struct ble_gap_disc_desc *disc, const struct ble_hs_adv_fields *fields)
{
    bool advertised = false;
    if (fields) {
        for (unsigned i = 0; i < fields->num_uuids128; ++i) {
            if (ble_uuid_cmp(&fields->uuids128[i].u, &byd_dk_service.u) == 0) {
                advertised = true;
                break;
            }
        }
    }
    // Auth tests also require a configured key before starting discovery.
    if (xSemaphoreTake(config_mutex, 0) != pdTRUE) return;
    bool configured = config.configured;
    bool match = configured && !memcmp(disc->addr.val, config.car_mac, 6);
    xSemaphoreGive(config_mutex);
    if (!configured || (!advertised && !match)) return;
    static int64_t last[2][2] = {{-15000, -15000}, {-15000, -15000}};
    bool random = (disc->addr.type & 1) != 0;
    int64_t now = esp_timer_get_time() / 1000;
    if (now - last[match][random] < 15000) return;
    last[match][random] = now;
    char mac[18];
    format_mac(disc->addr.val, mac);
    event_log_add("dk", 'I', "扫描 scan MAC=%s %s service=%d match=%d rssi=%d", mac,
                  random ? "Random" : "Public", advertised, match, disc->rssi);
}

void byd_ble_dk_stage(const char *stage)
{
    atomic_store(&state, stage);
}

void byd_ble_dk_log(const char *stage, int64_t elapsed_ms, int rc, uint8_t opcode, uint8_t status)
{
    event_log_add("dk", rc || (opcode && status != 1) ? 'W' : 'I', "%s ms=%lld rc=%d reply=%02X status=%02X",
                  stage, (long long)elapsed_ms, rc, opcode, status);
}

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static bool pause_handshake(unsigned ms, int64_t deadline)
{
    if (now_ms() + ms >= deadline) return false;
    vTaskDelay(pdMS_TO_TICKS(ms) + 1);
    return true;
}

byd_ble_result_t byd_ble_dk_authenticate(const byd_dk_key_t *key, byd_dk_session_t *session,
                                        byd_dk_exchange_fn exchange, int64_t deadline, byd_dk_result_t *out,
                                        bool fast_resume)
{
    uint8_t frame[20], reply[16], key_state = 0, crc_ok = 0, auth = 0;
    int rc;
    byd_ble_result_t result = BLE_CTRL_FAIL_BEFORE_TX;
    memset(session, 0, sizeof(*session));
    esp_fill_random(session->iv + 8, 8);
    out->stage = "D5_wake";
    out->message = "dk_wake_failed";
    byd_ble_dk_stage(out->stage);
    int64_t started = now_ms();
    rc = exchange(byd_dk_wake_frame, sizeof(byd_dk_wake_frame), 0, NULL, 0, deadline);
    byd_ble_dk_log(out->stage, now_ms() - started, rc, 0, 0);
    if (rc) goto done;

    out->stage = "D6_exchange";
    out->message = "dk_exchange_failed";
    byd_ble_dk_stage(out->stage);
    started = now_ms();
    rc = BLE_HS_ETIMEOUT;
    bool nonce_reply = false;
    if (pause_handshake(fast_resume ? 120 : 200, deadline)) {
        byd_dk_exchange_frame(session, key->key_slot, frame);
        rc = exchange(frame, sizeof(frame), 0x2a, reply, 5000, deadline);
        nonce_reply = !rc && byd_dk_parse_exchange(session, reply, sizeof(reply), &key_state, &crc_ok);
        if (!rc && (!nonce_reply || crc_ok != 1)) rc = BLE_HS_EBADDATA;
        if (!rc && key_state != 1) {
            rc = BLE_HS_EAUTHEN;
            result = BLE_CTRL_AUTH_REJECTED;
            out->message = "dk_key_inactive";
        }
    }
    out->reply_opcode = nonce_reply ? 0x2a : 0;
    out->reply_status = key_state;
    byd_ble_dk_log(out->stage, now_ms() - started, rc, out->reply_opcode, out->reply_status);
    if (rc) goto done;

    out->stage = "D8_auth";
    out->message = "dk_auth_failed";
    byd_ble_dk_stage(out->stage);
    started = now_ms();
    rc = BLE_HS_ETIMEOUT;
    bool auth_reply = false;
    if (pause_handshake(fast_resume ? 100 : 180, deadline)) {
        rc = BLE_HS_EAPP;
        if (byd_dk_derive(session, key->dk_bytes, key->dk_len) && byd_dk_auth_frame(session, frame)) {
            rc = exchange(frame, sizeof(frame), 0x2b, reply, 5000, deadline);
            auth_reply = !rc && byd_dk_parse_auth(reply, sizeof(reply), &auth);
            if (!rc && !auth_reply) rc = BLE_HS_EBADDATA;
            if (auth_reply && auth != 1) {
                rc = BLE_HS_EAUTHEN;
                result = BLE_CTRL_AUTH_REJECTED;
                out->message = "dk_auth_rejected";
            }
        }
    }
    out->reply_opcode = auth_reply ? 0x2b : 0;
    out->reply_status = auth;
    byd_ble_dk_log(out->stage, now_ms() - started, rc, out->reply_opcode, out->reply_status);
    if (!rc) {
        out->message = "dk_authenticated";
        result = BLE_CTRL_OK;
    }
done:
    mbedtls_platform_zeroize(frame, sizeof(frame));
    mbedtls_platform_zeroize(reply, sizeof(reply));
    out->status = rc;
    return result;
}
#endif
