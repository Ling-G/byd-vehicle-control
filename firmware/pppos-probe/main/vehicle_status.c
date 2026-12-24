#include "sdkconfig.h"

#if CONFIG_QCBY_VEHICLE_STATUS
#include <inttypes.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ble_monitor.h"
#include "cJSON.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "event_log.h"
#include "freertos/queue.h"
#include "local_admin.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "usb_provision.h"
#include "vehicle_status.h"

#if CONFIG_QCBY_ENABLE_4G_MODEM
static QueueHandle_t console_commands;
static atomic_bool console_shortcuts;
#endif

void vehicle_console_init(void)
{
    usb_serial_jtag_driver_config_t config = {
        .tx_buffer_size = 1024,
        .rx_buffer_size = 256,
    };
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&config));
    usb_serial_jtag_vfs_use_driver();
    usb_provision_init();
#if CONFIG_QCBY_ENABLE_4G_MODEM
    console_commands = xQueueCreate(8, sizeof(char));
    ESP_ERROR_CHECK(console_commands ? ESP_OK : ESP_ERR_NO_MEM);
#endif
}

#if CONFIG_QCBY_ENABLE_4G_MODEM
#define TOKEN_SIZE ADMIN_TOKEN_LENGTH
#define BODY_SIZE 4096
#define MIN_REPORTED_AT_MS INT64_C(946684800000)
#define MAX_STATUS_AGE_MS INT64_C(40000)

static const char *const TAG = "vehicle_status";
#define GATEWAY_BASE_URL CONFIG_QCBY_GATEWAY_URL
static const char *const STATUS_URL = GATEWAY_BASE_URL "/v1/vehicle/status";
static char authorization[sizeof("Bearer ") + TOKEN_SIZE] = "Bearer ";
static int64_t last_good_ms;
static esp_http_client_handle_t gw_client;
static char gw_if_name[IFNAMSIZ];
static const char *gw_last_err = "";

static char gw_body[BODY_SIZE];

typedef struct {
    const char *key;
    const char *unit;
    double maximum;
} metric_t;

static const metric_t metrics[] = {
    { "elecPercent", "%", 100 },
    { "oilPercent", "%", 100 },
    { "evEndurance", "km", INFINITY },
    { "oilEndurance", "km", INFINITY },
    { "totalMileage", "km", INFINITY },
    { "recentlyFiftyAverageEle", "kWh/100 km", INFINITY },
    { "recentlyFiftyAverageFuel", "L/100 km", INFINITY },
    { "chargingPower", "kW", INFINITY },
    { "remainingHours", NULL, INFINITY },
    { "remainingMinutes", NULL, 59 },
};

static void persist_token(const char *token)
{
    nvs_handle_t handle;
    if (nvs_open("qcby_gw", NVS_READWRITE, &handle) != ESP_OK) {
        ESP_LOGW(TAG, "Token kept in RAM only");
        return;
    }
    esp_err_t err;
    if (token[0] != '\0') {
        err = nvs_set_str(handle, "token", token);
        if (err == ESP_OK) err = nvs_commit(handle);
        if (err == ESP_OK) ESP_LOGI(TAG, "TOKEN_SAVED_IN_NVS");
        else ESP_LOGW(TAG, "Token save failed: %s", esp_err_to_name(err));
    } else {
        err = nvs_erase_key(handle, "token");
        if (err == ESP_OK) err = nvs_commit(handle);
        if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) ESP_LOGI(TAG, "TOKEN_CLEARED_FROM_NVS");
        else ESP_LOGW(TAG, "Token erase failed: %s", esp_err_to_name(err));
    }
    nvs_close(handle);
}

static void apply_token(const char *token, bool save_nvs)
{
    vehicle_control_token_changed();
    char *stored = authorization + sizeof("Bearer ") - 1;
    memset(stored, 0, TOKEN_SIZE + 1);
    strlcpy(stored, token, TOKEN_SIZE + 1);
    last_good_ms = 0;
    local_admin_token_applied(stored[0] != '\0');
    if (stored[0]) {
        ESP_LOGI(TAG, "TOKEN_ACCEPTED");
    }
    if (save_nvs) {
        persist_token(stored);
        event_log_add("4g", 'I', stored[0] ? "网关令牌已保存" : "网关令牌已清除");
    } else if (stored[0]) {
        event_log_add("4g", 'I', "已从 NVS 加载网关令牌");
    }
}

void vehicle_load_saved_token(void)
{
    nvs_handle_t handle;
    if (nvs_open("qcby_gw", NVS_READONLY, &handle) != ESP_OK) {
        return;
    }
    char token[TOKEN_SIZE + 1] = {0};
    size_t length = sizeof(token);
    if (nvs_get_str(handle, "token", token, &length) == ESP_OK &&
            length == TOKEN_SIZE + 1 && local_admin_valid_token(token, TOKEN_SIZE)) {
        apply_token(token, false);
        ESP_LOGI(TAG, "TOKEN_LOADED_FROM_NVS");
    }
    memset(token, 0, sizeof(token));
    nvs_close(handle);
}

void vehicle_clear_token(void)
{
    apply_token("", true);
}

bool vehicle_has_token(void)
{
    return authorization[sizeof("Bearer ") - 1] != '\0';
}

bool vehicle_apply_web_token(void)
{
    char token[TOKEN_SIZE + 1];
    if (!local_admin_take_token(token)) {
        return false;
    }
    apply_token(token, true);
    memset(token, 0, sizeof(token));
    return true;
}

void vehicle_wait_for_token(void)
{
    ESP_LOGI(TAG, "WAIT_TOKEN");
    while (!vehicle_has_token()) {
        if (!vehicle_apply_web_token()) local_admin_wait_work(250);
    }
}

void vehicle_console_handle_legacy(const char *line)
{
    if (line[0] && !line[1] && vehicle_console_handle_shortcut(line[0])) return;
    const char *token = strncmp(line, "TOKEN ", sizeof("TOKEN ") - 1) == 0 ?
                        line + sizeof("TOKEN ") - 1 : line;
    if (local_admin_valid_token(token, strlen(token))) local_admin_queue_token(token);
}

bool vehicle_console_handle_shortcut(char command)
{
    if (!atomic_load(&console_shortcuts) || !command || !strchr("dpqw", command)) return false;
    xQueueSend(console_commands, &command, 0);
    local_admin_wake_work();
    return true;
}

void vehicle_console_set_shortcuts(bool enabled)
{
    if (enabled) xQueueReset(console_commands);
    atomic_store(&console_shortcuts, enabled);
}

int vehicle_console_command(unsigned ticks)
{
    char byte;
    return xQueueReceive(console_commands, &byte, ticks) == pdTRUE ? byte : 0;
}

static bool read_metric(const cJSON *readings, const metric_t *metric, double *value)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(readings, metric->key);
    if (!cJSON_IsString(item)) {
        return false;
    }
    char *end;
    *value = strtod(item->valuestring, &end);
    if (end == item->valuestring || !isfinite(*value) || *value < 0 || *value > metric->maximum) {
        return false;
    }
    while (*end == ' ' || *end == '\t') {
        end++;
    }
    return *end == '\0' || (metric->unit && strcmp(end, metric->unit) == 0);
}

static const char *read_total_consumption(const cJSON *readings)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(readings, "totalConsumption");
    if (!cJSON_IsString(item) || strlen(item->valuestring) > 96) {
        return "unavailable";
    }
    char *end;
    double number = strtod(item->valuestring, &end);
    if (end == item->valuestring || !isfinite(number) || number < 0) {
        return "unavailable";
    }
    for (const unsigned char *p = (const unsigned char *)item->valuestring; *p; p++) {
        if (*p < 32 || *p == 127) {
            return "unavailable";
        }
    }
    return item->valuestring;
}

static vehicle_poll_result_t decode_status(const char *json, size_t size, int64_t now_ms, bool emit)
{
    cJSON *root = cJSON_ParseWithLengthOpts(json, size, NULL, true);
    const cJSON *time = cJSON_GetObjectItemCaseSensitive(root, "reportedAt");
    const cJSON *fresh = cJSON_GetObjectItemCaseSensitive(root, "fresh");
    const cJSON *readings = cJSON_GetObjectItemCaseSensitive(root, "readings");
    vehicle_poll_result_t result = STATUS_UNAVAILABLE;
    if (!cJSON_IsNumber(time) || !cJSON_IsBool(fresh) || !cJSON_IsObject(readings) ||
            time->valuedouble < MIN_REPORTED_AT_MS || time->valuedouble > now_ms + 5000) {
        if (emit) {
            ESP_LOGW(TAG, "VEHICLE_STATUS_INVALID");
        }
        goto done;
    }
    int64_t reported_ms = (int64_t)time->valuedouble;
    bool stale = !cJSON_IsTrue(fresh) || now_ms - reported_ms > MAX_STATUS_AGE_MS ||
                 (emit && reported_ms < last_good_ms);
    double values[sizeof(metrics) / sizeof(metrics[0])];
    bool present[sizeof(metrics) / sizeof(metrics[0])];
    bool core_nonzero = false;
    for (size_t i = 0; i < sizeof(metrics) / sizeof(metrics[0]); i++) {
        present[i] = read_metric(readings, &metrics[i], &values[i]);
        // Percentages, ranges and odometer distinguish a placeholder from real data.
        core_nonzero |= i < 5 && present[i] && values[i] > 0;
    }
    if (!core_nonzero) {
        if (emit) {
            ESP_LOGW(TAG, "VEHICLE_STATUS_NO_VALID_READINGS lastGood=%" PRId64, last_good_ms);
        }
        goto done;
    }
    if (emit) {
        if (!stale) {
            last_good_ms = reported_ms;
        }
        ESP_LOGI(TAG, "VEHICLE_STATUS_SNAPSHOT freshness=%s reportedAt=%" PRId64 " lastFresh=%" PRId64,
                 stale ? "stale" : "fresh", reported_ms, last_good_ms);
        cJSON *snapshot = cJSON_CreateObject();
        for (size_t i = 0; i < sizeof(metrics) / sizeof(metrics[0]); i++) {
            if (present[i]) {
                ESP_LOGI(TAG, "READING %s=%.2f", metrics[i].key, values[i]);
                if (snapshot) {
                    cJSON_AddNumberToObject(snapshot, metrics[i].key, values[i]);
                }
            } else {
                ESP_LOGI(TAG, "READING %s=unavailable", metrics[i].key);
            }
        }
        const char *total = read_total_consumption(readings);
        ESP_LOGI(TAG, "READING totalConsumption=%s", total);
        if (snapshot) {
            if (strcmp(total, "unavailable") != 0) {
                cJSON_AddStringToObject(snapshot, "totalConsumption", total);
            }
            char *json_snapshot = cJSON_PrintUnformatted(snapshot);
            if (json_snapshot) {
                local_admin_snapshot(json_snapshot, reported_ms, stale);
                cJSON_free(json_snapshot);
            }
            cJSON_Delete(snapshot);
        }
    }
    result = stale ? STATUS_STALE : STATUS_FRESH;
done:
    cJSON_Delete(root);
    return result;
}

void vehicle_parser_self_check(void)
{
    const int64_t now = INT64_C(1796550000000);
    static const char fresh[] = "{\"reportedAt\":1796550000000,\"fresh\":true,"
                                "\"readings\":{\"elecPercent\":\"0\",\"totalMileage\":\"61222\"}}";
    static const char epoch[] = "{\"reportedAt\":0,\"fresh\":true,\"readings\":{\"totalMileage\":\"61222\"}}";
    static const char zeros[] = "{\"reportedAt\":1796550000000,\"fresh\":true,"
                                "\"readings\":{\"elecPercent\":\"0\",\"oilPercent\":\"0\",\"totalMileage\":\"0\"}}";
    bool pass = decode_status(fresh, sizeof(fresh), now, false) == STATUS_FRESH &&
                decode_status(fresh, sizeof(fresh), now + 41000, false) == STATUS_STALE &&
                decode_status(epoch, sizeof(epoch), now, false) == STATUS_UNAVAILABLE &&
                decode_status(zeros, sizeof(zeros), now, false) == STATUS_UNAVAILABLE;
    ESP_ERROR_CHECK(pass ? ESP_OK : ESP_ERR_INVALID_RESPONSE);
    ESP_LOGI(TAG, "STATUS_PARSER_CHECKS_OK");
}

const char *vehicle_gateway_last_error(void)
{
    return (gw_last_err && gw_last_err[0]) ? gw_last_err : "unknown";
}

void vehicle_gateway_reset(void)
{
    if (gw_client) {
        esp_http_client_cleanup(gw_client);
        gw_client = NULL;
    }
    gw_if_name[0] = '\0';
}

int vehicle_gateway_request(esp_netif_t *ppp, const char *url, const char *payload,
                            int timeout_ms, const vehicle_command_t *command, const char **json)
{
    *json = NULL;
    gw_last_err = "";
    struct ifreq route = {0};
    if (esp_netif_get_netif_impl_name(ppp, route.ifr_name) != ESP_OK) {
        gw_last_err = "ppp_unavailable";
        ESP_LOGW(TAG, "PPP interface unavailable");
        return 0;
    }
    if (gw_client && strcmp(gw_if_name, route.ifr_name) != 0) {
        vehicle_gateway_reset();
    }
    if (!gw_client) {
        const esp_http_client_config_t config = {
            .url = url,
            .method = payload ? HTTP_METHOD_POST : HTTP_METHOD_GET,
            .timeout_ms = timeout_ms,
            .if_name = &route,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .disable_auto_redirect = true,
#if CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
            .save_client_session = true,
#endif
        };
        gw_client = esp_http_client_init(&config);
        if (!gw_client) {
            gw_last_err = "http_init_failed";
            return 0;
        }
        strlcpy(gw_if_name, route.ifr_name, sizeof(gw_if_name));
    }

    esp_err_t err = esp_http_client_set_url(gw_client, url);
    if (err == ESP_OK) err = esp_http_client_set_method(gw_client, payload ? HTTP_METHOD_POST : HTTP_METHOD_GET);
    if (err == ESP_OK) err = esp_http_client_set_timeout_ms(gw_client, timeout_ms);
    if (err == ESP_OK) err = esp_http_client_set_header(gw_client, "Authorization", authorization);
    if (err == ESP_OK && payload) {
        err = esp_http_client_set_header(gw_client, "Content-Type", "application/json");
    }
    int payload_length = payload ? strlen(payload) : 0;
    int64_t t0 = esp_timer_get_time();
    if (err == ESP_OK) err = esp_http_client_open(gw_client, payload_length);
    if (err == ESP_OK && command && ble_request_has_guard(&command->automatic) &&
            !ble_monitor_can_submit_auto(&command->automatic, command->action, &gw_last_err)) {
        // TLS and the request headers are ready, but no command bytes have been sent.
        esp_http_client_close(gw_client);
        return GATEWAY_SUBMIT_CANCELLED;
    }
    if (err == ESP_OK && payload_length &&
            esp_http_client_write(gw_client, payload, payload_length) != payload_length) {
        err = ESP_ERR_HTTP_WRITE_DATA;
    }
    // Fetch headers directly so the SDK cannot negotiate HTTP auth or resend a POST.
    int64_t content_length = err == ESP_OK ? esp_http_client_fetch_headers(gw_client) : -1;
    if (err == ESP_OK && content_length < 0) err = ESP_ERR_HTTP_FETCH_HEADER;
    int status = err == ESP_OK ? esp_http_client_get_status_code(gw_client) : 0;
    if (err == ESP_OK && status != 401 && status != 403 && content_length < (int64_t)sizeof(gw_body)) {
        int length = esp_http_client_read_response(gw_client, gw_body, sizeof(gw_body) - 1);
        if (esp_http_client_is_complete_data_received(gw_client)) {
            if (!memchr(gw_body, '\0', length)) {
                gw_body[length] = '\0';
                *json = gw_body;
            }
        } else if (length < (int)sizeof(gw_body) - 1) {
            err = ESP_ERR_HTTP_INCOMPLETE_DATA;
        }
    }
    int64_t elapsed_ms = (esp_timer_get_time() - t0) / 1000;
    if (err != ESP_OK) {
        gw_last_err = esp_err_to_name(err);
        ESP_LOGW(TAG, "REQUEST_FAILED %s (%" PRId64 "ms)", gw_last_err, elapsed_ms);
        vehicle_gateway_reset();
        return 0;
    }
    // Header parsing may cache body bytes even when the caller skips or truncates the response.
    esp_http_client_clear_response_buffer(gw_client);
    esp_http_client_close(gw_client);
    ESP_LOGI(TAG, "GATEWAY_HTTP status=%d elapsed=%" PRId64 "ms", status, elapsed_ms);
    return status;
}

vehicle_poll_result_t vehicle_poll(esp_netif_t *ppp)
{
    const char *json;
    int64_t t0 = esp_timer_get_time();
    int status = vehicle_gateway_request(ppp, STATUS_URL, NULL, 25000, NULL, &json);
    int64_t elapsed_ms = (esp_timer_get_time() - t0) / 1000;
    if (!status) {
        event_log_add_critical("4g", 'W', "车况查询失败: %s (%" PRId64 "ms)",
                               vehicle_gateway_last_error(), elapsed_ms);
        return STATUS_TRANSPORT_ERROR;
    }
    if (status == 401 || status == 403) {
        ESP_LOGW(TAG, "TOKEN_REJECTED HTTP=%d", status);
        event_log_add_critical("4g", 'E', "网关拒绝令牌 (HTTP %d)", status);
        return STATUS_AUTH_REJECTED;
    }
    if (status != 200 || !json) {
        ESP_LOGW(TAG, "VEHICLE_STATUS_UNAVAILABLE HTTP=%d lastGood=%" PRId64, status, last_good_ms);
        event_log_add("4g", 'W', "车况暂不可用 (HTTP %d, %" PRId64 "ms)", status, elapsed_ms);
        return STATUS_UNAVAILABLE;
    }
    vehicle_poll_result_t res = decode_status(json, strlen(json) + 1, (int64_t)time(NULL) * 1000, true);
    event_log_add("4g", res == STATUS_UNAVAILABLE ? 'W' : 'I', "车况查询完成: %s (%" PRId64 "ms)",
                  res == STATUS_FRESH ? "新鲜车况" : res == STATUS_STALE ? "旧车况快照" : "数据无效",
                  elapsed_ms);
    return res;
}
#endif
#endif
