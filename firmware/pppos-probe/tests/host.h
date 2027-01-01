// Single-threaded host environment. No actual vehicle or radio operations.
#include "ble_monitor.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef int TaskHandle_t;
#define xSemaphoreTake(...)
#define xSemaphoreGive(...)
#define byd_legacy_phone_seen(...)
#define byd_legacy_phone_lost(...)
#define BYD_CMD_POWER_OFF_ALT 9
#define VEHICLE_OP_IDLE 0
#define vehicle_operation_current() VEHICLE_OP_IDLE
#define ble_mutex 1
#define notify_worker() ((void)0)
#undef strlcpy
#define strlcpy(dest, src, size) snprintf(dest, size, "%s", src)
static void discard_log(const char *tag, ...) { (void)tag; }
#define ESP_LOGI(tag, ...) discard_log("", __VA_ARGS__)
#define event_log_add discard_log
#define event_log_add_critical discard_log

static int64_t ms;
static int64_t esp_timer_get_time(void) { return ms * 1000; }
static int64_t now_epoch_ms(void) { return 0; }
static int locks, unlocks;
static bool queue_busy;
static bool local_admin_submit_auto_control(const char *action, const ble_auto_request_t *r,
                                            const char **reason)
{
    if (queue_busy) {
        *reason = "control_busy";
        return false;
    }
    assert(!strcmp(action, r->lock ? "lock" : "unlock"));
    if (r->lock) locks++;
    else unlocks++;
    return true;
}

typedef enum { ESP_RST_POWERON, ESP_RST_SW, ESP_RST_BROWNOUT } esp_reset_reason_t;
#define ESP_OK 0
static struct { bool auto_on_power_up; } view;
static int nvs;
static bool have_storage = true, desired_radio, saved_on, auto_on;
static int nvs_get_u8(int handle, const char *key, uint8_t *saved)
{
    (void)handle;
    *saved = !strcmp(key, "wifi_on") ? saved_on : auto_on;
    return ESP_OK;
}
