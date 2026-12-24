#include "sdkconfig.h"

#if CONFIG_QCBY_VEHICLE_STATUS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "byd_legacy_table.h"
#include "cJSON.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "local_wifi.h"
#include "mbedtls/base64.h"
#include "mbedtls/platform_util.h"
#include "soc/uart_pins.h"
#include "usb_provision.h"
#if CONFIG_IDF_TARGET_ESP32S3
#include "s3_indicators.h"
#endif
#include "vehicle_status.h"

#define RESPONSE_PREFIX "QCBY_RESP "
#define EVENT_PREFIX "QCBY_EVENT "
#define WIFI_SET_COMMAND "QCBY_WIFI_SET"
#define MAX_SCAN_RESULTS 15
#define MAX_SSID_BYTES 32
#define MAX_PASSWORD_BYTES 63
#define BASE64_LENGTH(bytes) (4 * (((bytes) + 2) / 3))
#define COMMAND_BUFFER_SIZE 160

_Static_assert(COMMAND_BUFFER_SIZE >= sizeof(WIFI_SET_COMMAND) + 2 +
               BASE64_LENGTH(MAX_SSID_BYTES) + BASE64_LENGTH(MAX_PASSWORD_BYTES),
               "The console must hold a complete Wi-Fi credential command");
_Static_assert(sizeof(((local_wifi_settings_t *)0)->ssid) > MAX_SSID_BYTES &&
               sizeof(((local_wifi_settings_t *)0)->password) > MAX_PASSWORD_BYTES,
               "Wi-Fi credential buffers must include terminators");

typedef enum {
    USB_LAN_READY,
    USB_WIFI_FAIL,
    USB_SCAN_DONE,
} usb_event_type_t;

typedef struct {
    usb_event_type_t type;
    union {
        struct {
            esp_ip4_addr_t ip;
            char ssid[33];
        } lan;
        const char *reason;
        struct {
            esp_err_t error;
            wifi_ap_record_t *records;
            uint16_t count;
        } scan;
    };
} usb_event_t;

typedef enum { PORT_NONE, PORT_USB, PORT_UART0 } provision_port_t;

typedef struct {
    char line[COMMAND_BUFFER_SIZE];
    size_t length;
    bool invalid;
} command_input_t;

static QueueHandle_t events;
static QueueHandle_t scan_results;
// Only console_worker touches the owners. Wi-Fi callbacks enqueue one terminal
// result per accepted operation. A concurrent HELLO cannot redirect that result.
static provision_port_t scan_owner;
static provision_port_t join_owner;
static bool uart_ready;

static bool start_uart0(void)
{
    if (uart_is_driver_installed(UART_NUM_0)) return false;
    const uart_config_t config = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    // Use the chip's ROM download pins. UART1 belongs to ML307A on 4G boards.
    if (uart_param_config(UART_NUM_0, &config) != ESP_OK ||
        uart_set_pin(UART_NUM_0, U0TXD_GPIO_NUM, U0RXD_GPIO_NUM,
                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) return false;
    return uart_driver_install(UART_NUM_0, 1024, 512, 0, NULL, 0) == ESP_OK;
}

void usb_provision_init(void)
{
    events = xQueueCreate(1, sizeof(usb_event_t));
    scan_results = xQueueCreate(1, sizeof(usb_event_t));
    ESP_ERROR_CHECK(events && scan_results ? ESP_OK : ESP_ERR_NO_MEM);
}

void usb_provision_lan_ready(esp_ip4_addr_t ip, const char *ssid)
{
    usb_event_t event = { .type = USB_LAN_READY, .lan.ip = ip };
    strlcpy(event.lan.ssid, ssid, sizeof(event.lan.ssid));
    xQueueSend(events, &event, 0);
}

void usb_provision_wifi_fail(const char *reason)
{
    const usb_event_t event = { .type = USB_WIFI_FAIL, .reason = reason };
    xQueueSend(events, &event, 0);
}

void usb_provision_scan_done(esp_err_t error, wifi_ap_record_t *records, uint16_t count)
{
    const usb_event_t event = {
        .type = USB_SCAN_DONE,
        .scan = { .error = error, .records = records, .count = count },
    };
    if (xQueueSend(scan_results, &event, 0) != pdTRUE) free(records);
}

static void send_json(provision_port_t port, const char *prefix, cJSON *json, size_t capacity)
{
    // Write a complete record in one VFS call so ordinary console logs cannot split it.
    size_t prefix_len = strlen(prefix);
    char *line = malloc(capacity);
    if (line && json && cJSON_PrintPreallocated(json, line + prefix_len,
                                              capacity - prefix_len - 1, false)) {
        memcpy(line, prefix, prefix_len);
        size_t len = strlen(line);
        line[len] = '\n';
        if (port == PORT_UART0 && uart_ready
#if CONFIG_IDF_TARGET_ESP32S3
            && s3_indicators_prepare_uart_reply()
#endif
        ) {
            (void)uart_write_bytes(UART_NUM_0, line, len + 1);
        } else if (port == PORT_USB) {
            (void)write(STDOUT_FILENO, line, len + 1);
        }
        mbedtls_platform_zeroize(line, len + 1);
    }
    free(line);
    cJSON_Delete(json);
}

static cJSON *new_response(const char *command)
{
    cJSON *json = cJSON_CreateObject();
    if (!cJSON_AddStringToObject(json, "cmd", command)) {
        cJSON_Delete(json);
        return NULL;
    }
    return json;
}

static void respond_error(provision_port_t port, const char *command, const char *error)
{
    cJSON *json = new_response(command);
    cJSON_AddBoolToObject(json, "ok", false);
    cJSON_AddStringToObject(json, "error", error);
    send_json(port, RESPONSE_PREFIX, json, 192);
}

static void add_ssid(cJSON *json, const char *key, const char *ssid)
{
    // SSIDs are octet strings. Preserve UTF-8 and replace malformed bytes for JSON output.
    char display[3 * MAX_SSID_BYTES + 1];
    char *out = display;
    const unsigned char *in = (const unsigned char *)ssid;
    size_t left = strnlen(ssid, MAX_SSID_BYTES);
    while (left) {
        unsigned char lead = *in;
        size_t length = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
        bool valid = length == 1;
        if (lead >= 0xc2 && lead <= 0xf4 && left >= length) {
            valid = (in[1] & 0xc0) == 0x80 &&
                    (lead != 0xe0 || in[1] >= 0xa0) && (lead != 0xed || in[1] < 0xa0) &&
                    (lead != 0xf0 || in[1] >= 0x90) && (lead != 0xf4 || in[1] < 0x90);
            for (size_t i = 2; valid && i < length; ++i) valid = (in[i] & 0xc0) == 0x80;
        }
        if (valid) {
            memcpy(out, in, length);
            out += length;
        } else {
            memcpy(out, "\xef\xbf\xbd", 3);
            out += 3;
            length = 1;
        }
        in += length;
        left -= length;
    }
    *out = '\0';
    cJSON_AddStringToObject(json, key, display);
}

static void add_lan_address(cJSON *json, esp_ip4_addr_t address)
{
    char ip[16] = "", url[sizeof("http://255.255.255.255/")] = "";
    if (address.addr) {
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&address));
        snprintf(url, sizeof(url), "http://%s/", ip);
    }
    cJSON_AddStringToObject(json, "ip", ip);
    cJSON_AddStringToObject(json, "url", url);
}

static void respond_network(provision_port_t port, bool hello)
{
    cJSON *json = new_response(hello ? "hello" : "net_info");
    if (hello) {
        const esp_partition_t *running = esp_ota_get_running_partition();
        byd_legacy_config_status_t legacy;
        byd_legacy_get_config(&legacy);
        cJSON_AddStringToObject(json, "chip", CONFIG_IDF_TARGET);
        cJSON_AddStringToObject(json, "transport", port == PORT_UART0 ? "uart0" : "usb_serial_jtag");
        cJSON_AddBoolToObject(json, "uart0Ready", uart_ready);
#if CONFIG_QCBY_ENABLE_4G_MODEM
        cJSON_AddBoolToObject(json, "has4g", true);
#else
        cJSON_AddBoolToObject(json, "has4g", false);
#endif
        cJSON_AddStringToObject(json, "partition", running ? running->label : "");
        cJSON_AddBoolToObject(json, "hasSeed", legacy.has_seed);
        cJSON_AddNumberToObject(json, "seedSize", 0);
        cJSON_AddStringToObject(json, "seedMode", "builtin");
    }
    local_wifi_status_t wifi;
    local_wifi_status(&wifi);
    cJSON_AddBoolToObject(json, "wifiOn", wifi.radio_on);
    cJSON_AddBoolToObject(json, "staConnected", wifi.station.ip.addr != 0);
    add_ssid(json, "staSsid", wifi.ssid);
    add_lan_address(json, wifi.station.ip);
    cJSON_AddStringToObject(json, "apSsid", local_wifi_ap_ssid());
    cJSON_AddStringToObject(json, "apPassword", local_wifi_ap_password());
    cJSON_AddStringToObject(json, "apIp", ADMIN_IP);
    cJSON_AddStringToObject(json, "lanCode", local_wifi_lan_code());
    // A 32-byte station SSID can occupy up to 192 bytes after JSON escaping.
    send_json(port, RESPONSE_PREFIX, json, 704);
}

static int strongest_first(const void *first, const void *second)
{
    const wifi_ap_record_t *a = first, *b = second;
    return (int)b->rssi - (int)a->rssi;
}

static void respond_scan(provision_port_t port, const usb_event_t *event)
{
    wifi_ap_record_t *records = event->scan.records;
    size_t count = event->scan.count;
    if (event->scan.error != ESP_OK) {
        respond_error(port, "wifi_scan", esp_err_to_name(event->scan.error));
        free(records);
        return;
    }
    if (count > 1) qsort(records, count, sizeof(*records), strongest_first);
    cJSON *json = new_response("wifi_scan");
    cJSON_AddBoolToObject(json, "ok", true);
    cJSON *aps = cJSON_AddArrayToObject(json, "aps");
    size_t accepted = 0;
    for (size_t i = 0; i < count && accepted < MAX_SCAN_RESULTS; ++i) {
        const char *ssid = (const char *)records[i].ssid;
        if (!ssid[0]) continue;
        bool duplicate = false;
        for (size_t j = 0; j < i && !duplicate; ++j) {
            duplicate = strncmp(ssid, (const char *)records[j].ssid, MAX_SSID_BYTES) == 0;
        }
        if (duplicate) continue;
        cJSON *ap = cJSON_CreateObject();
        if (!aps || !ap || !cJSON_AddItemToArray(aps, ap)) {
            cJSON_Delete(ap);
            break;
        }
        add_ssid(ap, "ssid", ssid);
        cJSON_AddNumberToObject(ap, "rssi", records[i].rssi);
        cJSON_AddBoolToObject(ap, "auth", records[i].authmode != WIFI_AUTH_OPEN);
        ++accepted;
    }
    free(records);
    send_json(port, RESPONSE_PREFIX, json, 4096);
}

static void send_event(provision_port_t port, const usb_event_t *event)
{
    cJSON *json = cJSON_CreateObject();
    if (event->type == USB_LAN_READY) {
        cJSON_AddStringToObject(json, "event", "lan_ready");
        add_lan_address(json, event->lan.ip);
        add_ssid(json, "ssid", event->lan.ssid);
        cJSON_AddStringToObject(json, "apSsid", local_wifi_ap_ssid());
        cJSON_AddStringToObject(json, "apPassword", local_wifi_ap_password());
        cJSON_AddStringToObject(json, "lanCode", local_wifi_lan_code());
    } else {
        cJSON_AddStringToObject(json, "event", "wifi_fail");
        cJSON_AddStringToObject(json, "reason", event->reason);
    }
    send_json(port, EVENT_PREFIX, json, 512);
}

static bool decode_credential(const char *base64, char *out, size_t max, size_t *length)
{
    if (!base64 || !base64[0] ||
            mbedtls_base64_decode((unsigned char *)out, max, length,
                                  (const unsigned char *)base64, strlen(base64)) != 0 ||
            memchr(out, '\0', *length)) return false;
    out[*length] = '\0';
    return true;
}

static void set_wifi(provision_port_t port, char *args)
{
    char *state;
    char *ssid = strtok_r(args, " \t", &state);
    char *password = strtok_r(NULL, " \t", &state);
    local_wifi_settings_t settings = {0};
    size_t ssid_len = 0, password_len = 0;
    bool valid = ssid && password && !strtok_r(NULL, " \t", &state) &&
        decode_credential(ssid, settings.ssid, MAX_SSID_BYTES, &ssid_len) && ssid_len > 0 &&
        (strcmp(password, "-") == 0 ||
         (decode_credential(password, settings.password, MAX_PASSWORD_BYTES, &password_len) &&
          (password_len == 0 || password_len >= 8)));
    esp_err_t error = valid ? local_wifi_apply_usb(&settings) : ESP_ERR_INVALID_ARG;
    mbedtls_platform_zeroize(&settings, sizeof(settings));
    if (error != ESP_OK) {
        respond_error(port, "wifi_set", valid ? esp_err_to_name(error) : "invalid_credentials");
        return;
    }
    join_owner = port;
    cJSON *json = new_response("wifi_set");
    cJSON_AddBoolToObject(json, "ok", true);
    cJSON_AddBoolToObject(json, "connecting", true);
    send_json(port, RESPONSE_PREFIX, json, 192);
}

static void handle_line(provision_port_t port, char *line, bool invalid)
{
    const size_t set_len = sizeof(WIFI_SET_COMMAND) - 1;
    bool wifi_set = strncmp(line, WIFI_SET_COMMAND, set_len) == 0 &&
                    (line[set_len] == ' ' || line[set_len] == '\t' || !line[set_len]);
    bool busy = join_owner != PORT_NONE || scan_owner != PORT_NONE;
    if (invalid) {
        if (wifi_set) respond_error(port, "wifi_set", "invalid_credentials");
    } else if (wifi_set) {
        if (busy) respond_error(port, "wifi_set", "busy");
        else set_wifi(port, line + set_len);
    } else if (strcmp(line, "QCBY_HELLO") == 0) {
        respond_network(port, true);
    } else if (strcmp(line, "QCBY_NET_INFO") == 0) {
        respond_network(port, false);
    } else if (strcmp(line, "QCBY_WIFI_SCAN") == 0) {
        if (busy) {
            respond_error(port, "wifi_scan", "busy");
            return;
        }
        esp_err_t error = local_wifi_request_scan();
        if (error == ESP_OK) scan_owner = port;
        else respond_error(port, "wifi_scan", esp_err_to_name(error));
#if CONFIG_QCBY_ENABLE_4G_MODEM
    } else if (port == PORT_USB) {
        vehicle_console_handle_legacy(line);
#endif
    }
}

static void feed_input(provision_port_t port, command_input_t *input, const unsigned char *bytes, int count)
{
#if CONFIG_IDF_TARGET_ESP32S3
    if (count > 0) s3_indicators_serial_activity();
#endif
    for (int i = 0; i < count; ++i) {
        unsigned char byte = bytes[i];
        if (byte == '\r') continue;
        if (byte == '\n') {
            handle_line(port, input->line, input->invalid);
            mbedtls_platform_zeroize(input, sizeof(*input));
        } else if (!byte || input->length == sizeof(input->line) - 1) {
            input->invalid = true;
        } else if (!input->invalid) {
            input->line[input->length++] = (char)byte;
        }
    }
}

static void dispatch_results(void)
{
    usb_event_t event;
    if (xQueueReceive(events, &event, 0) == pdTRUE) {
        if (join_owner != PORT_NONE) send_event(join_owner, &event);
        join_owner = PORT_NONE;
    }
    if (xQueueReceive(scan_results, &event, 0) == pdTRUE) {
        if (scan_owner != PORT_NONE) respond_scan(scan_owner, &event);
        else free(event.scan.records);
        scan_owner = PORT_NONE;
    }
}

static void console_worker(void *arg)
{
    static command_input_t usb, uart;
    unsigned char bytes[COMMAND_BUFFER_SIZE];
    uart_ready = start_uart0();
    if (!uart_ready) ESP_LOGW("provision", "UART0 unavailable, keeping native USB active");
#if CONFIG_IDF_TARGET_ESP32S3
    s3_indicators_init();
#endif
    for (;;) {
        local_wifi_expire_usb();
        dispatch_results();
        // Bounded reads give both transports a turn without a second worker.
        int count = usb_serial_jtag_read_bytes(bytes, sizeof(bytes), pdMS_TO_TICKS(50));
#if CONFIG_QCBY_ENABLE_4G_MODEM
        if (count == 0 && usb.length == 1 && !usb.invalid && vehicle_console_handle_shortcut(usb.line[0])) {
            mbedtls_platform_zeroize(&usb, sizeof(usb));
        }
#endif
        feed_input(PORT_USB, &usb, bytes, count);
        if (uart_ready) {
            count = uart_read_bytes(UART_NUM_0, bytes, sizeof(bytes), 0);
            feed_input(PORT_UART0, &uart, bytes, count);
        }
#if CONFIG_IDF_TARGET_ESP32S3
        s3_indicators_poll(uart_ready, scan_owner != PORT_NONE || join_owner != PORT_NONE);
#endif
        mbedtls_platform_zeroize(bytes, sizeof(bytes));
    }
}

void usb_provision_start(void)
{
    ESP_ERROR_CHECK(xTaskCreate(console_worker, "usb_provision", 4096, NULL, 4, NULL) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);
}
#endif
