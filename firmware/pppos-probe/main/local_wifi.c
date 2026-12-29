#include "sdkconfig.h"

#if CONFIG_QCBY_VEHICLE_STATUS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bootloader_random.h"
#include "ble_monitor.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "event_log.h"
#include "local_wifi.h"
#include "usb_provision.h"
#include "vehicle_operation.h"
#include "lwip/inet.h"
#include "nvs_flash.h"

#define USB_CONNECT_TIMEOUT_US INT64_C(20000000)
#define USB_SCAN_WAIT_US INT64_C(5000000)
#define STA_JOIN_US INT64_C(30000000)
#define STA_RECONNECT_ASSOC_US INT64_C(5000000)
#define SCAN_RECORD_LIMIT 24

typedef struct {
    local_wifi_settings_t settings;
    bool from_usb;
} wifi_update_t;

static const char *const TAG = "local_wifi";
static SemaphoreHandle_t mutex;
static QueueHandle_t updates;
static esp_netif_t *station;
static nvs_handle_t nvs;
static bool have_storage;
static char lan_code[LAN_ACCESS_CODE_LENGTH + 1];
static char ap_password[LAN_ACCESS_CODE_LENGTH + 1];
static wifi_config_t ap_config;
static local_wifi_status_t view = { .connection = "disabled", .radio_on = true };
static int64_t retry_at;
static unsigned sta_failures;
static unsigned ap_clients;
static bool sta_attempting;
static bool sta_started;
static bool sta_associated;
static bool disconnect_conflict;
static bool sta_connected_once;
static bool desired_radio = true;
static bool applied_radio = false;
static const char *radio_change_source = "boot";
static int64_t usb_deadline;
static bool usb_attempt;
static int64_t scan_deadline;

static bool changing_channel_locked(void)
{
    return sta_attempting && !sta_associated;
}

static bool background_join_locked(void)
{
    return !usb_attempt && (view.saved || sta_failures > 0);
}

static void sync_ble_scan_locked(void)
{
    // Once associated, the STA has chosen its channel. DHCP needs no BLE blackout.
    ble_monitor_set_wifi_state(applied_radio, applied_radio && changing_channel_locked());
}

static int64_t backoff_us(unsigned failures, int reason)
{
    static const unsigned seconds[] = {15, 30, 120, 300};
    if (!sta_connected_once && (reason == WIFI_REASON_NO_AP_FOUND || reason == WIFI_REASON_AUTH_EXPIRE)) {
        if (failures <= 2) return INT64_C(3000000) * failures;
        failures -= 2;
    }
    unsigned index = failures - 1;
    if (index >= sizeof(seconds) / sizeof(seconds[0])) index = sizeof(seconds) / sizeof(seconds[0]) - 1;
    return (int64_t)seconds[index] * 1000000;
}

bool local_wifi_valid(const local_wifi_settings_t *settings)
{
    size_t ssid = strlen(settings->ssid);
    size_t length = strlen(settings->password);
    if (ssid == 0 || ssid > 32 || length < 8 || length > 64) return false;
    if (length == 64) return strspn(settings->password, "0123456789abcdefABCDEF") == 64;
    for (const unsigned char *p = (const unsigned char *)settings->password; *p; ++p) {
        if (*p < 32 || *p > 126) return false;
    }
    return true;
}

const char *local_wifi_lan_code(void)
{
    return lan_code;
}

const char *local_wifi_ap_password(void)
{
    return ap_password;
}

const char *local_wifi_ap_ssid(void)
{
    return (const char *)ap_config.ap.ssid;
}

void local_wifi_status(local_wifi_status_t *status)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    *status = view;
    xSemaphoreGive(mutex);
}

static void finish_usb_locked(const char *failure)
{
    if (!usb_deadline) return;
    if (failure) usb_provision_wifi_fail(failure);
    usb_deadline = 0;
    usb_attempt = false;
}

static void expire_usb_locked(void)
{
    if (usb_deadline && esp_timer_get_time() >= usb_deadline) finish_usb_locked("timeout");
}

void local_wifi_expire_usb(void)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    expire_usb_locked();
    xSemaphoreGive(mutex);
}

static void set_radio_locked(bool enabled, const char *source)
{
    if (desired_radio != enabled) {
        desired_radio = enabled;
        radio_change_source = source ? source : "system";
    }
}

void local_wifi_apply(const local_wifi_settings_t *settings)
{
    const wifi_update_t update = { .settings = *settings };
    xSemaphoreTake(mutex, portMAX_DELAY);
    expire_usb_locked();
    finish_usb_locked("connect_failed");
    xQueueOverwrite(updates, &update);
    xSemaphoreGive(mutex);
}

esp_err_t local_wifi_apply_usb(const local_wifi_settings_t *settings)
{
    const wifi_update_t update = { .settings = *settings, .from_usb = true };
    xSemaphoreTake(mutex, portMAX_DELAY);
    esp_err_t error = ESP_ERR_INVALID_STATE;
    if (!usb_deadline) {
        set_radio_locked(true, "usb");
        usb_deadline = esp_timer_get_time() + USB_CONNECT_TIMEOUT_US;
        xQueueOverwrite(updates, &update);
        error = ESP_OK;
    }
    xSemaphoreGive(mutex);
    return error;
}

esp_err_t local_wifi_request_scan(void)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    esp_err_t error = ESP_ERR_INVALID_STATE;
    if (!scan_deadline) {
        set_radio_locked(true, "usb");
        scan_deadline = esp_timer_get_time() + USB_SCAN_WAIT_US;
        error = ESP_OK;
    }
    xSemaphoreGive(mutex);
    return error;
}

void local_wifi_set_radio(bool enabled, const char *source)
{
    if (!mutex) return;
    xSemaphoreTake(mutex, portMAX_DELAY);
    set_radio_locked(enabled, source);
    xSemaphoreGive(mutex);
}

bool local_wifi_toggle_radio(const char *source)
{
    if (!mutex) return false;
    xSemaphoreTake(mutex, portMAX_DELAY);
    desired_radio = !desired_radio;
    bool next = desired_radio;
    radio_change_source = source ? source : "boot_btn";
    xSemaphoreGive(mutex);
    return next;
}

static const char *usb_disconnect_reason(int reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return "not_found";
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return "auth_failed";
    default:
        return "connect_failed";
    }
}

static void interface_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_STOP)) {
        xSemaphoreTake(mutex, portMAX_DELAY);
        sta_started = id == WIFI_EVENT_STA_START;
        xSemaphoreGive(mutex);
        return;
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        xSemaphoreTake(mutex, portMAX_DELAY);
        ap_clients++;
        xSemaphoreGive(mutex);
        return;
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        xSemaphoreTake(mutex, portMAX_DELAY);
        if (ap_clients > 0) ap_clients--;
        xSemaphoreGive(mutex);
        return;
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        const wifi_event_sta_connected_t *event = data;
        xSemaphoreTake(mutex, portMAX_DELAY);
        if (sta_attempting && event->ssid_len == strlen(view.ssid) &&
            memcmp(event->ssid, view.ssid, event->ssid_len) == 0) {
            sta_associated = true;
            if (background_join_locked()) retry_at = esp_timer_get_time() + STA_JOIN_US;
            sync_ble_scan_locked();
        }
        xSemaphoreGive(mutex);
        ESP_LOGI(TAG, "STA_ASSOCIATED channel=%u", (unsigned)event->channel);
        return;
    }
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        if (event->esp_netif != station) return;
        uint32_t common_mask = event->ip_info.netmask.addr & inet_addr("255.255.255.0");
        bool overlap = (event->ip_info.ip.addr & common_mask) == (inet_addr(ADMIN_IP) & common_mask);
        xSemaphoreTake(mutex, portMAX_DELAY);
        if (!applied_radio || !sta_associated) {
            xSemaphoreGive(mutex);
            return;
        }
        view.station = overlap ? (esp_netif_ip_info_t){0} : event->ip_info;
        view.connection = overlap ? "subnet_conflict" : "connected";
        view.reason = 0;
        sta_connected_once = !overlap;
        disconnect_conflict = overlap;
        sta_failures = 0;
        retry_at = 0;
        sta_attempting = false;
        sync_ble_scan_locked();
        expire_usb_locked();
        // Only a live serial provision request owns a LAN result. Background
        // reconnects must not emit access codes or complete a later request.
        if (usb_attempt) {
            if (!overlap) usb_provision_lan_ready(event->ip_info.ip, view.ssid);
            finish_usb_locked(overlap ? "connect_failed" : NULL);
        }
        xSemaphoreGive(mutex);
        if (overlap) {
            ESP_LOGW(TAG, "Router subnet overlaps the management hotspot");
            event_log_add("wifi", 'W', "路由器网段与热点 192.168.4.0/24 冲突");
        } else {
            ESP_LOGI(TAG, "LAN_READY url=http://" IPSTR, IP2STR(&event->ip_info.ip));
            event_log_add("wifi", 'I', "局域网已连接 (" IPSTR ")", IP2STR(&event->ip_info.ip));
        }
        return;
    }
    int reason = -1;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        reason = ((const wifi_event_sta_disconnected_t *)data)->reason;
        ESP_LOGI(TAG, "STA_DISCONNECTED reason=%d", reason);
        // Wi-Fi stop, settings replacement and association timeout update state at the caller.
        if (reason == WIFI_REASON_STA_LEAVING) return;
    }
    xSemaphoreTake(mutex, portMAX_DELAY);
    // A lost-IP event can follow a disconnect whose retry is already scheduled.
    if (reason < 0 && !view.station.ip.addr) {
        xSemaphoreGive(mutex);
        return;
    }
    expire_usb_locked();
    if (usb_attempt && sta_attempting) finish_usb_locked(usb_disconnect_reason(reason));
    memset(&view.station, 0, sizeof(view.station));
    sta_attempting = false;
    if (reason >= 0) sta_associated = false;
    if (!applied_radio) {
        view.connection = "radio_off";
        sta_failures = 0;
        retry_at = 0;
    } else if (view.ssid[0] && strcmp(view.connection, "subnet_conflict") != 0) {
        view.connection = "retrying";
        sta_failures++;
        retry_at = esp_timer_get_time() + backoff_us(sta_failures, reason);
        if (reason >= 0) view.reason = reason;
    }
    sync_ble_scan_locked();
    xSemaphoreGive(mutex);
}

static bool select_settings_locked(const local_wifi_settings_t *settings, bool saved)
{
    bool disconnect = applied_radio && (sta_attempting || sta_associated);
    sta_attempting = false;
    sta_associated = false;
    disconnect_conflict = false;
    sta_connected_once = false;
    memset(&view.station, 0, sizeof(view.station));
    strlcpy(view.ssid, settings->ssid, sizeof(view.ssid));
    view.saved = saved;
    view.reason = 0;
    sta_failures = 0;
    if (!applied_radio) {
        view.connection = "radio_off";
        retry_at = 0;
    } else {
        view.connection = settings->ssid[0] ? "joining" : "disabled";
        retry_at = settings->ssid[0] ? esp_timer_get_time() : 0;
    }
    sync_ble_scan_locked();
    return disconnect;
}

static void connect_station(const local_wifi_settings_t *settings)
{
    wifi_config_t config = {
        .sta = {
            .scan_method = WIFI_FAST_SCAN,
            .threshold = { .authmode = settings->password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN },
            .pmf_cfg = { .capable = true },
        },
    };
    memcpy(config.sta.ssid, settings->ssid, strlen(settings->ssid));
    memcpy(config.sta.password, settings->password, strlen(settings->password));

    xSemaphoreTake(mutex, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    bool connect = applied_radio && retry_at && retry_at <= now;
    bool timed_out = connect && sta_attempting;
    if (timed_out) {
        sta_attempting = false;
        sta_associated = false;
        view.connection = "retrying";
        retry_at = now + backoff_us(++sta_failures, -1);
        sync_ble_scan_locked();
    } else if (connect) {
        sta_attempting = true;
        sta_associated = false;
        view.connection = "joining";
        view.reason = 0;
        // An out-of-range saved AP must not monopolise the car radio for the
        // full provisioning/DHCP timeout on every background reconnect.
        retry_at = now + (background_join_locked() ? STA_RECONNECT_ASSOC_US : STA_JOIN_US);
        sync_ble_scan_locked();
    }
    xSemaphoreGive(mutex);
    if (timed_out) {
        esp_wifi_disconnect();
        return;
    }
    if (!connect) return;

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    memset(&config, 0, sizeof(config));
    if (err == ESP_OK) err = esp_wifi_connect();
    if (err == ESP_OK) return;
    ESP_LOGW(TAG, "STA connect: %s", esp_err_to_name(err));
    xSemaphoreTake(mutex, portMAX_DELAY);
    expire_usb_locked();
    if (usb_attempt) finish_usb_locked("connect_failed");
    sta_attempting = false;
    view.connection = "retrying";
    retry_at = esp_timer_get_time() + backoff_us(++sta_failures, -1);
    sync_ble_scan_locked();
    xSemaphoreGive(mutex);
}

// The power-up policy is independent of the last successfully applied radio state.
static bool load_radio_settings(esp_reset_reason_t reset)
{
    uint8_t saved = 0;
    view.auto_on_power_up = have_storage && nvs_get_u8(nvs, "wifi_auto_on", &saved) == ESP_OK && saved == 1;
    bool was_on = !have_storage || nvs_get_u8(nvs, "wifi_on", &saved) != ESP_OK || saved != 0;
    desired_radio = was_on || (view.auto_on_power_up && reset == ESP_RST_POWERON);
    return desired_radio && !was_on;
}

esp_err_t local_wifi_set_auto_on_power_up(bool enabled)
{
    if (!mutex || !have_storage) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(mutex, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (view.auto_on_power_up != enabled) {
        err = nvs_set_u8(nvs, "wifi_auto_on", enabled ? 1 : 0);
        if (err == ESP_OK) err = nvs_commit(nvs);
        if (err == ESP_OK) view.auto_on_power_up = enabled;
    }
    xSemaphoreGive(mutex);
    return err;
}

static void persist_radio_state(bool enabled)
{
    if (!have_storage) return;
    esp_err_t err = nvs_set_u8(nvs, "wifi_on", enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi radio state save failed: %s", esp_err_to_name(err));
    }
}

static bool apply_radio(bool enabled, const char *source, bool have_ssid)
{
    esp_err_t err = ESP_OK;
    if (enabled) {
        err = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_AP, &ap_config);
        if (err == ESP_OK) err = esp_wifi_start();
    } else {
        err = esp_wifi_stop();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi radio %s failed: %s", enabled ? "start" : "stop", esp_err_to_name(err));
        return false;
    }
    xSemaphoreTake(mutex, portMAX_DELAY);
    applied_radio = enabled;
    view.radio_on = enabled;
    sta_attempting = false;
    sta_associated = false;
    if (!enabled && !desired_radio) {
        expire_usb_locked();
        finish_usb_locked("connect_failed");
    }
    disconnect_conflict = false;
    memset(&view.station, 0, sizeof(view.station));
    ap_clients = 0;
    sta_failures = 0;
    view.reason = 0;
    view.connection = enabled ? (have_ssid ? "joining" : "disabled") : "radio_off";
    retry_at = enabled && have_ssid ? esp_timer_get_time() : 0;
    sync_ble_scan_locked();
    xSemaphoreGive(mutex);
    persist_radio_state(enabled);
    ESP_LOGI(TAG, "WIFI_RADIO_%s source=%s", enabled ? "ON" : "OFF", source);
    event_log_add_critical("wifi", 'I', "板载 Wi-Fi 已%s (%s)", enabled ? "开启" : "关闭", source);
    return true;
}

static void scan_station(void)
{
    wifi_ap_record_t *records = calloc(SCAN_RECORD_LIMIT, sizeof(*records));
    if (!records) {
        usb_provision_scan_done(ESP_ERR_NO_MEM, NULL, 0);
        return;
    }
    const wifi_scan_config_t config = { .show_hidden = false };
    uint16_t count = SCAN_RECORD_LIMIT;
    esp_err_t error = esp_wifi_scan_start(&config, true);
    if (error == ESP_OK) {
        error = esp_wifi_scan_get_ap_records(&count, records);
        if (error != ESP_OK) esp_wifi_clear_ap_list();
    }
    usb_provision_scan_done(error, records, count);
}

static bool saved_settings_valid(const local_wifi_settings_t *settings)
{
    if (!settings->ssid[0] || settings->ssid[32] || settings->password[64]) return false;
    size_t length = strlen(settings->password);
    return length == 0 || (length >= 8 && length <= 63) || local_wifi_valid(settings);
}

static void station_worker(void *arg)
{
    local_wifi_settings_t active = {0};
    wifi_update_t update;
    size_t size = sizeof(active);
    bool saved = have_storage && nvs_get_blob(nvs, "station", &active, &size) == ESP_OK &&
        size == sizeof(active) && saved_settings_valid(&active);
    if (!saved) memset(&active, 0, sizeof(active));
    xSemaphoreTake(mutex, portMAX_DELAY);
    select_settings_locked(&active, saved);
    xSemaphoreGive(mutex);
    bool pending_save = false;
    bool reserved = false;
    int64_t radio_retry_at = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));
        int64_t now = esp_timer_get_time();
        xSemaphoreTake(mutex, portMAX_DELAY);
        expire_usb_locked();
        if (scan_deadline && now >= scan_deadline) {
            scan_deadline = 0;
            usb_provision_scan_done(ESP_ERR_TIMEOUT, NULL, 0);
        }
        bool want_radio = desired_radio;
        bool change_radio = want_radio != applied_radio && now >= radio_retry_at;
        const char *source = radio_change_source;
        bool disconnect = disconnect_conflict;
        // Let an active attempt reach its deadline even with hotspot clients.
        bool pause_for_ap = ap_clients > 0 && !pending_save && !usb_attempt &&
                            !sta_attempting && !view.station.ip.addr;
        bool connect = applied_radio && active.ssid[0] &&
                       retry_at && retry_at <= now && !pause_for_ap;
        bool save = pending_save && view.station.ip.addr;
        bool scan = scan_deadline && applied_radio && want_radio && sta_started &&
                    (!sta_attempting || sta_associated) && !disconnect;
        bool update_pending = uxQueueMessagesWaiting(updates) != 0;
        xSemaphoreGive(mutex);

        if (!reserved && (change_radio || disconnect || connect || save || update_pending || scan)) {
            reserved = vehicle_operation_try_acquire(VEHICLE_OP_WIFI) == VEHICLE_OP_IDLE;
        }
        if (!reserved) continue;

        if (disconnect) {
            esp_wifi_disconnect();
            xSemaphoreTake(mutex, portMAX_DELAY);
            disconnect_conflict = false;
            xSemaphoreGive(mutex);
        }
        if (change_radio) {
            bool changed = apply_radio(want_radio, source, active.ssid[0]);
            radio_retry_at = changed ? 0 : esp_timer_get_time() + INT64_C(500000);
            if (changed) {
                connect = false;
                save = false;
                scan = false;
            }
        }
        xSemaphoreTake(mutex, portMAX_DELAY);
        bool replace = xQueueReceive(updates, &update, 0) == pdTRUE &&
                       (!update.from_usb || usb_deadline);
        bool disconnect_old = false;
        if (replace) {
            active = update.settings;
            disconnect_old = select_settings_locked(&active, false);
            usb_attempt = update.from_usb;
        }
        if (scan) {
            scan = desired_radio && applied_radio && sta_started && !replace &&
                   (!sta_attempting || sta_associated);
            if (scan) scan_deadline = 0;
        }
        xSemaphoreGive(mutex);
        memset(&update, 0, sizeof(update));
        if (replace) {
            if (disconnect_old) esp_wifi_disconnect();
            pending_save = have_storage && active.ssid[0];
            connect = false;
            save = false;
            if (have_storage && !active.ssid[0]) {
                esp_err_t err = nvs_erase_key(nvs, "station");
                if (err == ESP_OK) err = nvs_commit(nvs);
                if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
                    ESP_LOGW(TAG, "Wi-Fi settings could not be removed: %s", esp_err_to_name(err));
                }
            }
        }
        if (scan) {
            scan_station();
        } else if (connect) {
            connect_station(&active);
        }
        if (save) {
            esp_err_t err = nvs_set_blob(nvs, "station", &active, sizeof(active));
            if (err == ESP_OK) err = nvs_commit(nvs);
            xSemaphoreTake(mutex, portMAX_DELAY);
            view.saved = err == ESP_OK;
            xSemaphoreGive(mutex);
            if (err != ESP_OK) ESP_LOGW(TAG, "Wi-Fi settings kept in RAM: %s", esp_err_to_name(err));
            pending_save = false;
        }

        // Keep OTA away from a potential SoftAP channel change, but don't
        // hold the control reservation while waiting for a DHCP lease.
        xSemaphoreTake(mutex, portMAX_DELAY);
        bool settled = !changing_channel_locked() && !disconnect_conflict &&
                       !(pending_save && view.station.ip.addr);
        xSemaphoreGive(mutex);
        if (settled) {
            vehicle_operation_release(VEHICLE_OP_WIFI);
            reserved = false;
        }
    }
}

#define WIFI_SECRETS_MAGIC UINT32_C(0x51435731)

typedef struct {
    uint32_t magic;
    char ap_password[LAN_ACCESS_CODE_LENGTH + 1];
    char lan_code[LAN_ACCESS_CODE_LENGTH + 1];
} local_wifi_secrets_t;

static bool valid_access_code(const char *code, const char *alphabet)
{
    return strlen(code) == LAN_ACCESS_CODE_LENGTH &&
           strspn(code, alphabet) == LAN_ACCESS_CODE_LENGTH;
}

void local_wifi_start(void)
{
    mutex = xSemaphoreCreateMutex();
    updates = xQueueCreate(1, sizeof(wifi_update_t));
    ESP_ERROR_CHECK(mutex && updates ? ESP_OK : ESP_ERR_NO_MEM);
    esp_err_t nvs_err = nvs_flash_init();
    have_storage = nvs_err == ESP_OK && nvs_open("qcby_lan", NVS_READWRITE, &nvs) == ESP_OK;
    if (!have_storage) ESP_LOGW(TAG, "Wi-Fi settings will be retained in RAM");

    uint8_t mac[6], random[2 * LAN_ACCESS_CODE_LENGTH];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP));
    wifi_config_t config = {
        .ap = {
            .channel = 6,
            .authmode = WIFI_AUTH_WPA2_PSK,
            .max_connection = 2,
            .beacon_interval = 200,
        },
    };
    snprintf((char *)config.ap.ssid, sizeof(config.ap.ssid), "QCBY-%02X%02X%02X", mac[3], mac[4], mac[5]);
    config.ap.ssid_len = strlen((const char *)config.ap.ssid);
    static const char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";

    local_wifi_secrets_t secrets = {0};
    size_t secrets_size = sizeof(secrets);
    bool persisted = have_storage &&
        nvs_get_blob(nvs, "secrets", &secrets, &secrets_size) == ESP_OK &&
        secrets_size == sizeof(secrets) &&
        secrets.magic == WIFI_SECRETS_MAGIC &&
        secrets.ap_password[LAN_ACCESS_CODE_LENGTH] == '\0' &&
        secrets.lan_code[LAN_ACCESS_CODE_LENGTH] == '\0' &&
        valid_access_code(secrets.ap_password, alphabet) &&
        valid_access_code(secrets.lan_code, alphabet);
    if (!persisted) {
        memset(&secrets, 0, sizeof(secrets));
        secrets.magic = WIFI_SECRETS_MAGIC;
        bootloader_random_enable();
        esp_fill_random(random, sizeof(random));
        bootloader_random_disable();
        for (size_t i = 0; i < LAN_ACCESS_CODE_LENGTH; ++i) {
            secrets.ap_password[i] = alphabet[random[i] & 31];
            secrets.lan_code[i] = alphabet[random[i + LAN_ACCESS_CODE_LENGTH] & 31];
        }
        memset(random, 0, sizeof(random));
        if (have_storage && nvs_set_blob(nvs, "secrets", &secrets, sizeof(secrets)) == ESP_OK &&
                nvs_commit(nvs) == ESP_OK) {
            persisted = true;
        }
    }
    memcpy(ap_password, secrets.ap_password, sizeof(ap_password));
    memcpy(config.ap.password, ap_password, sizeof(ap_password));
    memcpy(lan_code, secrets.lan_code, LAN_ACCESS_CODE_LENGTH + 1);
    memset(&secrets, 0, sizeof(secrets));

    esp_netif_t *ap = esp_netif_create_default_wifi_ap();
    station = esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(ap && station ? ESP_OK : ESP_ERR_NO_MEM);
    esp_netif_set_route_prio(station, 5);
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START, interface_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_STOP, interface_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, interface_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, interface_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, interface_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, interface_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, interface_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, interface_event, NULL));

    ap_config = config;
    bool auto_start = load_radio_settings(esp_reset_reason());

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    init.nvs_enable = 0;
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    if (desired_radio) {
        ESP_ERROR_CHECK(esp_wifi_start());
        xSemaphoreTake(mutex, portMAX_DELAY);
        applied_radio = true;
        view.radio_on = true;
        sync_ble_scan_locked();
        xSemaphoreGive(mutex);
        if (auto_start) {
            // An OTA or soft reboot should retain the newly applied state.
            persist_radio_state(true);
            event_log_add("wifi", 'I', "重新上电，已自动开启板载 Wi-Fi");
        }
    } else {
        xSemaphoreTake(mutex, portMAX_DELAY);
        applied_radio = false;
        view.radio_on = false;
        view.connection = "radio_off";
        sync_ble_scan_locked();
        xSemaphoreGive(mutex);
        ESP_LOGI(TAG, "WIFI_RADIO_OFF source=nvs_boot");
        event_log_add("wifi", 'I', "板载 Wi-Fi 处于关闭状态");
    }
    ESP_ERROR_CHECK(xTaskCreate(station_worker, "wifi_sta", 4096, NULL, 4, NULL) == pdPASS ?
                    ESP_OK : ESP_ERR_NO_MEM);
    ESP_LOGI(TAG, "HOTSPOT_READY ssid=%s password=%s", (const char *)config.ap.ssid, (const char *)config.ap.password);
}
#endif
