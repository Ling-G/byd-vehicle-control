#include "sdkconfig.h"

#if CONFIG_QCBY_VEHICLE_STATUS
#include <inttypes.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ble_monitor.h"
#include "ble_vehicle.h"
#include "boot_button.h"
#include "micro_diag.h"
#include "byd_legacy_table.h"
#include "byd_ble_dk.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "event_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "local_admin.h"
#include "local_http.h"
#include "local_ota.h"
#include "vehicle_operation.h"
#include "lwip/inet.h"
#include "local_wifi.h"
#include "mbedtls/platform_util.h"
#include "vehicle_status.h"

#if CONFIG_QCBY_ENABLE_4G_MODEM
#define REFRESH_REQUESTED BIT0
#define WORK_WAKEUP BIT1
#endif

extern const unsigned char admin_html_start[] asm("_binary_admin_html_start");
extern const unsigned char micro_diag_html_start[] asm("_binary_micro_diag_html_start");

static const char *const TAG = "local_admin";
static SemaphoreHandle_t state_mutex;
#if CONFIG_QCBY_ENABLE_4G_MODEM
static QueueHandle_t token_updates;
static EventGroupHandle_t events;
#endif
static struct {
    const char *network;
    const char *result;
    bool token_configured;
    uint32_t token_revision;
    int64_t reported_ms;
    bool stale;
    char readings[1024];
    vehicle_command_t command;
    const char *command_state;
    const char *command_reason;
    const char *command_channel, *command_key_family;
    const char *auto_ac_result;
    int64_t control_started_us, control_elapsed_ms;
    int command_rejection;
    bool command_pending, command_preconn_hit;
} state = {
#if CONFIG_QCBY_ENABLE_4G_MODEM
    .network = "waiting_token",
#else
    .network = "disabled",
#endif
    .result = "idle",
    .command = { .action = "", .source = "" },
    .command_state = "idle", .command_reason = "", .command_channel = "", .command_rejection = -1,
};

#if CONFIG_QCBY_ENABLE_4G_MODEM
bool local_admin_valid_token(const char *token, unsigned length)
{
    return length == ADMIN_TOKEN_LENGTH &&
        strspn(token, "0123456789abcdefABCDEF") == ADMIN_TOKEN_LENGTH;
}

void local_admin_network(const char *network)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    state.network = network;
    xSemaphoreGive(state_mutex);
}

void local_admin_result(const char *result)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    state.result = result;
    xSemaphoreGive(state_mutex);
}

void local_admin_token_applied(bool configured)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    state.token_configured = configured;
    ++state.token_revision;
    state.reported_ms = 0;
    state.readings[0] = '\0';
    state.result = "idle";
    xSemaphoreGive(state_mutex);
}

void local_admin_snapshot(const char *readings, int64_t reported_ms, bool stale)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    if (reported_ms >= state.reported_ms && strlen(readings) < sizeof(state.readings)) {
        strlcpy(state.readings, readings, sizeof(state.readings));
        state.reported_ms = reported_ms;
        state.stale = stale;
    }
    xSemaphoreGive(state_mutex);
}

bool local_admin_take_token(char token[ADMIN_TOKEN_LENGTH + 1])
{
    return xQueueReceive(token_updates, token, 0) == pdTRUE;
}

void local_admin_queue_token(const char token[ADMIN_TOKEN_LENGTH + 1])
{
    xQueueOverwrite(token_updates, token);
    local_admin_wake_work();
}

bool local_admin_take_refresh(void)
{
    return (xEventGroupClearBits(events, REFRESH_REQUESTED) & REFRESH_REQUESTED) != 0;
}

void local_admin_wait_work(uint32_t timeout_ms)
{
    xEventGroupWaitBits(events, WORK_WAKEUP, pdTRUE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
}

void local_admin_wake_work(void)
{
    xEventGroupSetBits(events, WORK_WAKEUP);
}

static const char *cloud_error_locked(void)
{
    if (!state.token_configured) return "token_missing";
    if (strcmp(state.network, "online") != 0) return "device_offline";
    if (strcmp(state.result, "auth_rejected") == 0) return "unauthorized";
    return NULL;
}

const char *local_admin_cloud_error(uint32_t token_revision)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    const char *error = state.token_revision == token_revision ? cloud_error_locked() : "token_changed";
    xSemaphoreGive(state_mutex);
    return error;
}
#endif

static void new_request_id(char id[37]);

static const char *queue_control_locked(const char *action, const char *source, const ble_auto_request_t *automatic,
                                        const byd_legacy_config_status_t *legacy)
{
    byd_key_family_t family = byd_key_active(legacy);
    byd_legacy_mode_t mode = byd_key_control_mode(family, legacy->mode);
    bool ble_available = (family == BYD_KEY_DK || legacy->ready) && mode != BYD_CLOUD_ONLY;
#if CONFIG_QCBY_ENABLE_4G_MODEM
    if (mode == BYD_BLE_ONLY) {
        if (!ble_available) return "ble_not_ready";
    } else if (!ble_available) {
        const char *error = cloud_error_locked();
        if (error) return error;
    }
#else
    if (mode == BYD_CLOUD_ONLY) return VEHICLE_MODEM_DISABLED_REASON;
    if (!ble_available) {
        return mode == BYD_BLE_ONLY ? "ble_not_ready" : VEHICLE_MODEM_DISABLED_REASON;
    }
#endif

    new_request_id(state.command.id);
    state.command.action = action;
    state.command.source = source;
    state.command.automatic = automatic ? *automatic : (ble_auto_request_t){0};
    state.command.token_revision = state.token_revision;
    state.command_state = "queued";
    state.command_reason = "";
    state.command_channel = "";
    state.command_key_family = "";
    state.auto_ac_result = NULL;
    state.command_rejection = -1;
    state.command_pending = true;
    state.command_preconn_hit = false;
    state.control_started_us = esp_timer_get_time();
    state.control_elapsed_ms = 0;
    state.command.queue_deadline_us = automatic ? automatic->deadline_us : state.control_started_us + INT64_C(30000000);
    return NULL;
}

static const char *queue_control(const char *action, const char *source, const ble_auto_request_t *automatic)
{
    vehicle_operation_t owner = vehicle_operation_try_acquire(VEHICLE_OP_CONTROL);
    if (owner == VEHICLE_OP_OTA) return "ota_busy";
    if (owner == VEHICLE_OP_CONTROL) return "control_busy";
    if (owner == VEHICLE_OP_PAIRING) return "pairing_busy";
    if (owner != VEHICLE_OP_IDLE) return "maintenance_busy";

    byd_legacy_config_status_t legacy;
    byd_legacy_get_config(&legacy);
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    const char *reason = queue_control_locked(action, source, automatic, &legacy);
    xSemaphoreGive(state_mutex);
    if (reason) vehicle_operation_release(VEHICLE_OP_CONTROL);
    else vehicle_control_wake();
    return reason;
}

bool local_admin_submit_auto_control(const char *action, const ble_auto_request_t *automatic, const char **reject_reason)
{
    action = vehicle_control_action(action);
    if (!action || !automatic || !automatic->presence_session || strcmp(action, automatic->lock ? "lock" : "unlock") ||
        (automatic->boot && automatic->signal_loss)) {
        if (reject_reason) *reject_reason = "invalid_action";
        return false;
    }
    const char *reason = queue_control(action, automatic->boot ? "boot" : "auto", automatic);
    if (reject_reason) *reject_reason = reason;
    return reason == NULL;
}

bool local_admin_take_control(vehicle_command_t *command)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    bool queued = state.command_pending && strcmp(state.command_state, "queued") == 0;
    if (queued) {
        *command = state.command;
        state.command_state = "routing";
    }
    xSemaphoreGive(state_mutex);
    if (queued && ble_request_has_guard(&command->automatic)) {
        ble_monitor_on_control_update("routing", "", true);
    }
    return queued;
}

void local_admin_control_update(const char *result, const char *reason, bool pending)
{
    byd_legacy_progress_t progress;
    if (!pending) byd_legacy_get_progress(&progress);
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    bool is_auto = ble_request_has_guard(&state.command.automatic);
    bool manual_unlocked = !pending && !is_auto && state.command.action &&
                           !strcmp(state.command.action, "unlock") && !strcmp(result, "confirmed");
    state.command_state = result;
    state.command_reason = reason;
    state.command_pending = pending;
    if (!pending) {
        state.control_elapsed_ms = esp_timer_get_time() / 1000 - state.control_started_us / 1000;
        state.command_preconn_hit = strcmp(state.command_channel, "ble") == 0 && progress.preconn_hit;
        if (is_auto && state.command.automatic.auto_unlock_ac && !strcmp(state.command.action, "unlock")) {
            bool has_receipt = !strcmp(state.command_channel, "ble") && reason &&
                (!strcmp(reason, "ble_ack") || !strcmp(reason, "ble_status_confirmed") ||
                 !strcmp(reason, "ble_status_mismatch"));
            state.auto_ac_result = has_receipt && progress.auto_ac_result ? progress.auto_ac_result : "skipped";
        }
    }
    xSemaphoreGive(state_mutex);
    if (is_auto) ble_monitor_on_control_update(result, reason, pending);
    if (manual_unlocked) ble_monitor_manual_unlocked();
    if (!pending) vehicle_operation_release(VEHICLE_OP_CONTROL);
}

void local_admin_control_channel(const char *channel, const char *family)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    int64_t started_us = state.control_started_us;
    state.command_channel = channel;
    state.command_key_family = family;
    xSemaphoreGive(state_mutex);
    byd_legacy_note_channel(channel, started_us);
}

void local_admin_control_rejected(uint8_t code)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    state.command_rejection = code;
    xSemaphoreGive(state_mutex);
}

static esp_err_t page(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    local_http_headers(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    const unsigned char *html = req->user_ctx ? req->user_ctx : admin_html_start;
    return httpd_resp_sendstr(req, (const char *)html);
}

static void add_ble_config(cJSON *ble_json, const ble_monitor_status_t *ble, bool status_view)
{
    const ble_automation_config_t *cfg = &ble->config;
    cJSON_AddBoolToObject(ble_json, "bound", ble->bound_count != 0);
    cJSON_AddNumberToObject(ble_json, "boundCount", ble->bound_count);
    cJSON_AddNumberToObject(ble_json, "maxDevices", BLE_MAX_BOUND_DEVICES);
    cJSON_AddNumberToObject(ble_json, "phoneLinks", ble->phone_links);
    cJSON_AddNumberToObject(ble_json, "phoneLimit", ble->phone_limit);
    cJSON_AddNumberToObject(ble_json, "carLinks", ble->car_links);
    cJSON_AddNumberToObject(ble_json, "carLimit", ble->car_limit);
    cJSON_AddStringToObject(ble_json, "address", cfg->address);
    cJSON_AddStringToObject(ble_json, "name", cfg->name);
    cJSON_AddBoolToObject(ble_json, "hasIrk", cfg->has_irk);
    cJSON *devices = cJSON_AddArrayToObject(ble_json, "devices");
    for (unsigned i = 0; devices && i < ble->bound_count; ++i) {
        const ble_device_status_t *d = &ble->devices[i];
        cJSON *item = cJSON_CreateObject();
        if (!item) break;
        cJSON_AddItemToArray(devices, item);
        cJSON_AddStringToObject(item, "mac", d->mac);
        cJSON_AddStringToObject(item, "name", d->name);
        cJSON_AddBoolToObject(item, "hasIrk", d->has_irk);
        cJSON_AddBoolToObject(item, "car", d->car);
        cJSON_AddBoolToObject(item, "visible", d->visible);
        cJSON_AddBoolToObject(item, "connected", d->connected);
        cJSON_AddStringToObject(item, "mode", d->irk_only ? "irk_only" : "hybrid");
        cJSON_AddStringToObject(item, "signalSource", d->signal_source ? d->signal_source : "");
        cJSON_AddNumberToObject(item, "sampleAgeMs", (double)d->sample_age_ms);
        cJSON_AddNumberToObject(item, "irkHits", d->irk_hits);
        cJSON_AddNumberToObject(item, "lastIrkAgeMs", (double)d->last_irk_age_ms);
        cJSON_AddNumberToObject(item, "maxIrkGapMs", d->max_irk_gap_ms);
        if (d->car) cJSON_AddBoolToObject(item, "carConnected", d->car_connected);
        cJSON_AddStringToObject(item, "state", d->state == BLE_CROSSING_NEAR ? "NEAR" :
                                d->state == BLE_CROSSING_FAR ? "FAR" : "UNKNOWN");
        if (d->visible && d->rssi != 127) cJSON_AddNumberToObject(item, "rssi", d->rssi);
        else cJSON_AddNullToObject(item, "rssi");
        cJSON_AddNumberToObject(item, "lastSeenMs", (double)d->last_seen_ms);
    }
    cJSON_AddBoolToObject(ble_json, "microEnabled", cfg->micro_enabled);
    cJSON_AddBoolToObject(ble_json, "microCompat28", cfg->micro_compat28);
    cJSON_AddBoolToObject(ble_json, "autoUnlock", cfg->auto_unlock);
    cJSON_AddBoolToObject(ble_json, "autoUnlockAc", cfg->auto_unlock_ac);
    cJSON_AddBoolToObject(ble_json, "dkAutoPreconnect", cfg->dk_auto_preconnect);
    cJSON_AddBoolToObject(ble_json, "autoLock", cfg->auto_lock);
    cJSON_AddBoolToObject(ble_json, "dryRun", cfg->dry_run);
    cJSON_AddNumberToObject(ble_json, "near", cfg->near);
    cJSON_AddNumberToObject(ble_json, "far", cfg->far);
    cJSON_AddNumberToObject(ble_json, status_view ? "cooldownSeconds" : "cooldown", cfg->cooldown_seconds);
    cJSON_AddNumberToObject(ble_json, status_view ? "signalTimeoutSeconds" : "signalTimeout", cfg->signal_timeout_seconds);
    cJSON_AddNumberToObject(ble_json, "nearSamples", cfg->near_samples);
    cJSON_AddNumberToObject(ble_json, "stayMinutes", ble->stay_minutes);
    cJSON_AddNumberToObject(ble_json, "appearance", ble->appearance);
#if CONFIG_IDF_TARGET_ESP32S3
    cJSON_AddNumberToObject(ble_json, "txBrightness", ble->tx_brightness);
    cJSON_AddNumberToObject(ble_json, "rgbBrightness", ble->rgb_brightness);
#endif
    cJSON_AddBoolToObject(ble_json, "autoLockPowerOff", cfg->auto_lock_power_off);
    cJSON_AddBoolToObject(ble_json, "autoLockCloseWindows", cfg->auto_lock_close_windows);
    cJSON_AddStringToObject(ble_json, "powerOffCmd", cfg->power_off_cmd == BYD_CMD_POWER_OFF_ALT ? "09" : "08");
    cJSON_AddStringToObject(ble_json, "closeWindowCmd", cfg->close_window_cmd == BYD_CMD_CLOSE_WINDOWS_ALT ? "0B" : "0C");
    cJSON_AddNumberToObject(ble_json, "lockStepMs", cfg->lock_step_ms);
}

static void add_ble_vehicle(cJSON *root)
{
    car_view_t v;
    ble_vehicle_view(&v);
    int64_t now = esp_timer_get_time() / 1000;
    cJSON *json = cJSON_AddObjectToObject(root, "bleVehicle");
    if (!json) return;
    cJSON_AddStringToObject(json, "readState", byd_ble_vehicle_read_state());
    cJSON_AddStringToObject(json, "keyFamily", !v.link ? "" : v.dk ? "dk" : "legacy");
    cJSON_AddBoolToObject(json, "connected", v.connected);
    cJSON_AddNumberToObject(json, "freshMs", CAR_FRESH_MS);
    if (v.received_at) cJSON_AddNumberToObject(json, "lastRxAgeMs", (double)(now - v.received_at));
    else cJSON_AddNullToObject(json, "lastRxAgeMs");
    if (ble_vehicle_stable(&v, 0, now)) cJSON_AddBoolToObject(json, "locked", v.lock == CAR_LOCKED);
    else cJSON_AddNullToObject(json, "locked");
    cJSON_AddNumberToObject(json, "subscriptions", v.subscriptions);
    cJSON_AddNumberToObject(json, "writeFailures", v.write_failures);
    cJSON_AddNumberToObject(json, "frames", v.frames);
    cJSON_AddNumberToObject(json, "ignored", v.ignored);
    cJSON_AddBoolToObject(json, "microBusy", vehicle_operation_current() == VEHICLE_OP_MICRO);
    cJSON_AddBoolToObject(json, "diagActive", vehicle_operation_current() == VEHICLE_OP_MICRO_DIAG);
    micro_view_t m;
    ble_micro_view(&m);
    bool listening = m.state == MICRO_LISTENING && v.connected && v.link == m.link && !m.dropped;
    bool compat28 = false;
    bool present = listening && m.phone_at > 0 && m.phone_at == ble_monitor_micro_session(&compat28) &&
                   compat28 == m.compat28;
    cJSON_AddBoolToObject(json, "microReady", present && ble_micro_ready(now));
    if (present && !m.resumed) {
        cJSON_AddNumberToObject(json, "micro23", m.primary.frames);
        cJSON_AddNumberToObject(json, "micro28", m.aux.frames);
        if (m.aux_paused) cJSON_AddBoolToObject(json, "micro28Paused", true);
        cJSON_AddNumberToObject(json, "microRejected", m.rejected);
    }
}

static esp_err_t read_ble_vehicle(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    if (req->content_len) return local_http_error(req, "400 Bad Request", "无需提交参数", true);
    byd_legacy_config_status_t cfg;
    byd_legacy_get_config(&cfg);
    byd_key_family_t family = byd_key_active(&cfg);
    if (family != BYD_KEY_DK && (family != BYD_KEY_LEGACY || !cfg.ready || cfg.mode == BYD_CLOUD_ONLY))
        return local_http_error(req, "409 Conflict", "请先启用可用的蓝牙钥匙", false);
    if (vehicle_operation_current() != VEHICLE_OP_IDLE || !byd_ble_request_vehicle_read())
        return local_http_error(req, "409 Conflict", "车辆蓝牙正在使用，请稍后再试", false);
    cJSON *json = cJSON_CreateObject();
    if (json) cJSON_AddBoolToObject(json, "queued", true);
    return local_http_json(req, json);
}

// All times are relative to the run, never to a browser clock.
static void add_diag_channel(cJSON *row, const char *name, const diag_channel_t *c, int64_t start)
{
    cJSON *obj = cJSON_AddObjectToObject(row, name);
    if (!obj) return;
    cJSON_AddNumberToObject(obj, "frames", c->frames);
    cJSON_AddNumberToObject(obj, "invalid", c->invalid);
    cJSON_AddNumberToObject(obj, "value", c->value);
    if (c->last_at) cJSON_AddNumberToObject(obj, "lastMs", (double)(c->last_at - start));
    if (c->high_at) cJSON_AddNumberToObject(obj, "highMs", (double)(c->high_at - start));
    if (c->edge_at) cJSON_AddNumberToObject(obj, "edgeMs", (double)(c->edge_at - start));
    if (c->fall_at) cJSON_AddNumberToObject(obj, "fallMs", (double)(c->fall_at - start));
}

static void add_diag_counts(cJSON *obj, const char *name, const uint8_t v[DIAG_WINDOWS])
{
    int counts[] = {v[DIAG_QUIET], v[DIAG_ACTION], v[DIAG_REST]};
    cJSON_AddItemToObject(obj, name, cJSON_CreateIntArray(counts, DIAG_WINDOWS));
}

static void add_diag_diff(cJSON *row, const char *channel, const diag_diff_t *d)
{
    if (!d->frames[0] && !d->frames[1] && !d->frames[2]) return;
    cJSON *obj = cJSON_GetObjectItemCaseSensitive(row, channel);
    if (!obj) return;
    add_diag_counts(obj, "samples", d->frames);
    add_diag_counts(obj, "wake", d->wake);
    if (d->first_wake_ms) cJSON_AddNumberToObject(obj, "wakeMs", d->first_wake_ms);
    if (d->first_change_ms) cJSON_AddNumberToObject(obj, "changeMs", d->first_change_ms);
    if (d->returned) cJSON_AddNumberToObject(obj, "returned", d->returned);
    if (d->gaps) cJSON_AddNumberToObject(obj, "gaps", d->gaps);
    // Sparse decimal triples: field number, change count, changed bits. A
    // fixed bounded string per window avoids hundreds of cJSON allocations.
    const char *const names[] = {"quiet", "action", "rest"};
    for (int w = 0; w < DIAG_WINDOWS; ++w) {
        char list[DIAG_FIELDS * sizeof("14:255:255,")];
        size_t used = 0;
        for (unsigned j = 0; j < DIAG_FIELDS; ++j) {
            if (!d->changes[w][j]) continue;
            int n = snprintf(list + used, sizeof(list) - used, "%s%u:%u:%u", used ? "," : "",
                             j + 1, (unsigned)d->changes[w][j], (unsigned)d->bits[w][j]);
            if (n < 0 || (size_t)n >= sizeof(list) - used) return;
            used += (size_t)n;
        }
        if (used) cJSON_AddStringToObject(obj, names[w], list);
    }
}

static void add_diag_notice(cJSON *obj, const diag_notice_t *n)
{
    if (!obj) return;
    cJSON_AddNumberToObject(obj, "type", n->type);
    cJSON_AddNumberToObject(obj, "frames", n->frames);
    cJSON_AddNumberToObject(obj, "firstMs", n->first_ms);
    cJSON_AddNumberToObject(obj, "lastMs", n->last_ms);
    if (n->first_after_ms) cJSON_AddNumberToObject(obj, "afterMs", n->first_after_ms);
    add_diag_counts(obj, "samples", n->count);
}

static void add_diag_result(cJSON *row, unsigned group, const diag_result_t *r, int64_t now,
                            const diag_trace_t *trace, const unsigned *prior)
{
    static const char *const outcome[] = {
        "running", "held", "dropped", "cancelled", "openFailed", "writeFailed",
        "refused", "authLost", "lost", "cleanup"
    };
    if (!row) return;
    int64_t start = r->start_at;
    cJSON_AddNumberToObject(row, "run", r->run);
    cJSON_AddNumberToObject(row, "trial", r->trial);
    if (prior && prior[0]) cJSON_AddNumberToObject(row, "blankRun", prior[0]);
    if (prior && prior[1]) cJSON_AddNumberToObject(row, "firstRun", prior[1]);
    cJSON_AddStringToObject(row, "key", r->dk ? "dk" : "legacy");
    cJSON_AddStringToObject(row, "outcome", outcome[r->outcome]);
    if (r->cleanup_failed) cJSON_AddBoolToObject(row, "cleanupFailed", true);
    if (r->cue_at) cJSON_AddNumberToObject(row, "cueMs", (double)(r->cue_at - start));
    if (r->drop_at) {
        cJSON_AddNumberToObject(row, "dropMs", (double)(r->drop_at - start));
        cJSON_AddNumberToObject(row, "reason", r->reason);
    }
    if (!trace && r->outcome != DIAG_NONE) return;  // compact poll index
    cJSON_AddNumberToObject(row, "elapsedMs", (double)((r->end_at ? r->end_at : now) - start));
    cJSON_AddBoolToObject(row, "written", r->written);
    if (r->interval) cJSON_AddNumberToObject(row, "intervalMs", r->interval * 1.25);
    if (r->auth_at) cJSON_AddNumberToObject(row, "authMs", (double)(r->auth_at - start));
    if (r->write_at) cJSON_AddNumberToObject(row, "writeMs", (double)(r->write_at - start));
    add_diag_channel(row, "c23", &r->primary, start);
    add_diag_channel(row, "c28", &r->aux, start);
    add_diag_channel(row, "c32", &r->lock, start);
    add_diag_channel(row, "c36", &r->compare, start);
    cJSON_AddNumberToObject(row, "notices", r->notices);
    if (!trace) return;
    cJSON *writes = cJSON_AddArrayToObject(row, "writes");
    if (writes) for (unsigned i = 0; i < r->attempted; ++i) {
        cJSON *step = cJSON_CreateObject();
        if (!step) break;
        cJSON_AddItemToArray(writes, step);
        cJSON_AddNumberToObject(step, "type", micro_diag_type(group, i));
        if (i < r->submitted) cJSON_AddNumberToObject(step, "ms", r->sent_ms[i]);
        if (r->refused && i + 1 == r->submitted) cJSON_AddBoolToObject(step, "refused", true);
    }
    add_diag_diff(row, "c23", &trace->primary);
    add_diag_diff(row, "c28", &trace->aux);
    add_diag_diff(row, "c36", &trace->compare);
    if (r->lock.frames) {
        add_diag_counts(row, "lockSamples", trace->lock_samples);
        if (trace->lock_samples[DIAG_QUIET]) {
            cJSON_AddNumberToObject(row, "quietLock", trace->quiet_lock);
            cJSON_AddNumberToObject(row, "quietLockAge", trace->quiet_lock_age);
        }
    }
    if (trace->notice.frames) add_diag_notice(cJSON_AddObjectToObject(row, "c25"), &trace->notice);
    cJSON *other = cJSON_AddArrayToObject(row, "other");
    if (other) for (unsigned i = 0; i < DIAG_OTHERS && trace->other[i].frames; ++i) {
        cJSON *n = cJSON_CreateObject();
        if (!n) break;
        cJSON_AddItemToArray(other, n);
        add_diag_notice(n, &trace->other[i]);
    }
    if (trace->overflow) cJSON_AddNumberToObject(row, "overflow", trace->overflow);
}

// One completed record per request. Never build all 24 full traces on a C3.
static esp_err_t diag_record(httpd_req_t *req, const char *query)
{
    if (strlen(query) != 10 || memcmp(query, "?record=", 8) ||
        query[8] < 'A' || query[8] >= 'A' + DIAG_GROUPS || query[9] < '0' || query[9] > '2')
        return local_http_error(req, "400 Bad Request", "诊断记录参数无效", false);
    unsigned group = query[8] - 'A';
    diag_result_t r;
    diag_trace_t trace;
    if (!micro_diag_record(group, query[9] - '0', &r, &trace))
        return local_http_error(req, "409 Conflict", "记录已变更或未完成", false);
    cJSON *row = cJSON_CreateObject();
    add_diag_result(row, group, &r, r.end_at, &trace, NULL);
    return local_http_json(req, row);
}

static esp_err_t diag_status(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    const char *query = strchr(req->uri, '?');
    if (query) return diag_record(req, query);
    diag_info_t info;
    micro_diag_info(&info);
    diag_trial_t trial = DIAG_SINGLE;
    // A disconnect can precede the worker's close by one polling cycle.
    // Never prompt for a press on a link already known to have ended.
    if (info.phase == DIAG_OBSERVE) {
        diag_result_t active;
        micro_diag_result(info.group, &active);
        trial = active.trial;
        if (active.drop_at || active.refused || active.outcome != DIAG_NONE) {
            info.phase = DIAG_CLOSING;
            info.deadline = 0;
        }
    }
    int64_t now = esp_timer_get_time() / 1000;
    int64_t until = info.deadline;
    bool quiet = info.phase == DIAG_OBSERVE && now < until - DIAG_PRESS_MS;
    if (quiet) until -= DIAG_PRESS_MS;
    bool press = info.phase == DIAG_OBSERVE && !quiet && now < until;
    bool rest = press && trial >= DIAG_FIRST && now >= until - DIAG_RELEASE_MS;
    if (press && trial >= DIAG_FIRST && !rest) until -= DIAG_RELEASE_MS;
    const char *phase = info.stopping ? "stopping" : info.phase == DIAG_OFF ? "idle" :
        info.phase == DIAG_PAUSE ? "paused" : info.phase == DIAG_CLOSING ? "closing" :
        info.phase != DIAG_OBSERVE ? "connecting" : quiet ? "quiet" : !press ? "closing" :
        trial == DIAG_BLANK ? "blank" : rest ? "release" : "press";
    byd_legacy_config_status_t cfg;
    byd_legacy_get_config(&cfg);
    byd_key_family_t family = byd_key_active(&cfg);
    bool ready = family == BYD_KEY_DK || (family == BYD_KEY_LEGACY && cfg.ready && cfg.mode != BYD_CLOUD_ONLY);
    cJSON *root = cJSON_CreateObject();
    if (!root) return local_http_json(req, NULL);
    char name[] = {(char)('A' + info.group), 0};
    cJSON_AddStringToObject(root, "phase", phase);
    cJSON_AddStringToObject(root, "group", info.phase == DIAG_OFF ? "" : name);
    cJSON_AddStringToObject(root, "key", ready ? byd_key_family_name(family) : "");
    cJSON_AddStringToObject(root, "chip", CONFIG_IDF_TARGET);
    cJSON_AddStringToObject(root, "version", esp_app_get_description()->version);
    cJSON_AddNumberToObject(root, "remainingMs", until > now ? (double)(until - now) : 0);
    cJSON *rows = cJSON_AddObjectToObject(root, "results");
    if (rows) for (unsigned i = 0; i < DIAG_GROUPS; ++i) {
        diag_result_t r;
        unsigned prior[2];
        micro_diag_index(i, &r, prior);
        if (!r.run) continue;
        char id[] = {(char)('A' + i), 0};
        add_diag_result(cJSON_AddObjectToObject(rows, id), i, &r, now, NULL, prior);
    }
    return local_http_json(req, root);
}

static esp_err_t diag_request(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[8];
    size_t len = 0;
    if (req->content_len >= sizeof(body) || local_http_recv_body(req, body, sizeof(body), &len) != ESP_OK ||
        len != req->content_len)
        return local_http_error(req, "400 Bad Request", "诊断参数无效", true);
    if (len == 4 && !memcmp(body, "stop", 4)) {
        byd_ble_stop_diag();
    } else if (len == 5 && !memcmp(body, "clear", 5)) {
        if (!micro_diag_clear()) return local_http_error(req, "409 Conflict", "请先结束诊断", false);
    } else if ((len == 1 || (len == 2 && body[1] >= '0' && body[1] <= '2')) &&
               body[0] >= 'A' && body[0] < 'A' + DIAG_GROUPS) {
        unsigned trial = len == 1 ? DIAG_SINGLE : DIAG_BLANK + body[1] - '0';
        if (!byd_ble_start_diag((unsigned)(body[0] - 'A'), trial))
            return local_http_error(req, "409 Conflict", "请检查钥匙、上轮记录及当前任务，再按顺序开始", false);
    } else {
        return local_http_error(req, "400 Bad Request", "请选择 A 至 H 组和有效轮次", false);
    }
    cJSON *out = cJSON_CreateObject();
    if (out) cJSON_AddBoolToObject(out, "ok", true);
    return local_http_json(req, out);
}

// Owned by the synchronous HTTP server. The receipt is volatile and is
// invalidated by every successful key edit, profile switch or clear.
static char key_write_id[33];

static void key_saved(const key_write_check_t *check)
{
    byd_ble_vehicle_reset();
    if (check) memcpy(key_write_id, check->id, sizeof(key_write_id));
    else key_write_id[0] = 0;
    ble_monitor_on_key_change();
}

static void add_key_receipt(cJSON *root)
{
    if (!root) return;
    bool ready = key_store_ready();
    cJSON_AddBoolToObject(root, "keyStorageReady", ready);
    cJSON_AddNumberToObject(root, "keyWriteVersion", ready ? 1 : 0);
    cJSON_AddStringToObject(root, "keyWriteId", ready ? key_write_id : "");
}

static esp_err_t status(httpd_req_t *req)
{
    access_t access = local_http_authorize(req, false);
    if (access == ACCESS_DENIED) return ESP_FAIL;

    local_wifi_status_t wifi;
    local_wifi_status(&wifi);
    ble_monitor_status_t ble;
    ble_monitor_get_status(&ble);
    byd_legacy_config_status_t legacy;
    byd_legacy_progress_t progress;
    byd_legacy_get_config(&legacy);
    byd_legacy_get_progress(&progress);

    cJSON *root = cJSON_CreateObject();
    cJSON *wifi_json = cJSON_CreateObject();
    cJSON *control_json = cJSON_CreateObject();
    cJSON *ble_json = cJSON_CreateObject();
    cJSON *event_json = cJSON_CreateObject();
    cJSON *legacy_json = cJSON_CreateObject();
    cJSON *firmware = cJSON_CreateObject();
    cJSON *system = cJSON_CreateObject();
    if (!root || !wifi_json || !control_json || !ble_json || !event_json || !legacy_json || !firmware || !system) {
        cJSON_Delete(root);
        cJSON_Delete(wifi_json);
        cJSON_Delete(control_json);
        cJSON_Delete(ble_json);
        cJSON_Delete(event_json);
        cJSON_Delete(legacy_json);
        cJSON_Delete(firmware);
        cJSON_Delete(system);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, NULL);
    }

    char lan_ip[16] = "";
    if (wifi.station.ip.addr) {
        snprintf(lan_ip, sizeof(lan_ip), IPSTR, IP2STR(&wifi.station.ip));
    }
    cJSON_AddStringToObject(wifi_json, "ssid", wifi.ssid);
    cJSON_AddStringToObject(wifi_json, "connection", wifi.connection);
    cJSON_AddNumberToObject(wifi_json, "reason", wifi.reason);
    cJSON_AddBoolToObject(wifi_json, "saved", wifi.saved);
    cJSON_AddBoolToObject(wifi_json, "enabled", wifi.radio_on);
    cJSON_AddBoolToObject(wifi_json, "autoOnPowerUp", wifi.auto_on_power_up);
    cJSON_AddStringToObject(wifi_json, "ip", lan_ip);
    if (access == ACCESS_HOTSPOT) cJSON_AddStringToObject(wifi_json, "lanCode", local_wifi_lan_code());

    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *target = local_ota_target(running);
    const esp_app_desc_t *app = esp_app_get_description();
    char compiled_at[sizeof(app->date) + sizeof(app->time)];
    snprintf(compiled_at, sizeof(compiled_at), "%s %s", app->date, app->time);
    cJSON_AddStringToObject(firmware, "partition", running ? running->label : "");
    cJSON_AddStringToObject(firmware, "nextPartition", target ? target->label : "");
    cJSON_AddStringToObject(firmware, "version", app->version);
    cJSON_AddStringToObject(firmware, "compiledAt", compiled_at);
    cJSON_AddItemToObject(root, "firmware", firmware);
#if CONFIG_QCBY_ENABLE_4G_MODEM
    cJSON_AddBoolToObject(system, "has4g", true);
#else
    cJSON_AddBoolToObject(system, "has4g", false);
#endif
    cJSON_AddStringToObject(system, "chip", CONFIG_IDF_TARGET);
    const char *boot_short, *boot_long;
    boot_button_get(&boot_short, &boot_long);
    cJSON_AddStringToObject(system, "bootShort", boot_short);
    cJSON_AddStringToObject(system, "bootLong", boot_long);
    cJSON_AddItemToObject(root, "system", system);

    int64_t now_ms = (int64_t)time(NULL) * 1000;
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    cJSON_AddStringToObject(root, "network", state.network);
    cJSON_AddStringToObject(root, "result", state.result);
    cJSON_AddBoolToObject(root, "tokenConfigured", state.token_configured);
    cJSON_AddBoolToObject(firmware, "otaBusy", local_ota_busy());
    cJSON_AddStringToObject(root, "access", access == ACCESS_HOTSPOT ? "hotspot" : "lan");
    cJSON_AddItemToObject(root, "wifi", wifi_json);
    cJSON_AddNumberToObject(root, "reportedAt", (double)state.reported_ms);
    cJSON_AddBoolToObject(root, "stale", state.stale || now_ms - state.reported_ms > 40000);
    if (state.readings[0]) {
        cJSON_AddRawToObject(root, "readings", state.readings);
    } else {
        cJSON_AddNullToObject(root, "readings");
    }
    cJSON_AddStringToObject(control_json, "id", state.command.id);
    cJSON_AddStringToObject(control_json, "action", state.command.action);
    cJSON_AddStringToObject(control_json, "source", state.command.source ? state.command.source : "");
    cJSON_AddStringToObject(control_json, "state", state.command_state);
    cJSON_AddStringToObject(control_json, "reason", state.command_reason);
    if (state.auto_ac_result) cJSON_AddStringToObject(control_json, "autoAcResult", state.auto_ac_result);
    cJSON_AddStringToObject(control_json, "keyFamily", state.command_key_family ? state.command_key_family : "");
    bool ble_route = !strcmp(state.command_channel, "ble");
    bool cloud_route = !strcmp(state.command_channel, "cloud") || !strcmp(state.command_channel, "cloud_fallback");
    bool verified = !state.command_pending && !strcmp(state.command_state, "confirmed") &&
                    ((ble_route && !strcmp(state.command_reason, "ble_status_confirmed")) ||
                     (cloud_route && !strcmp(state.command_reason, "vehicle_status_confirmed")));
    cJSON_AddBoolToObject(control_json, "verified", verified);
#if !CONFIG_QCBY_ENABLE_4G_MODEM
    bool ble_failed = !state.command_pending && ble_route && !strcmp(state.command_state, "not_sent") &&
                      !strcmp(state.command_reason, "ble_not_ready");
    if (ble_failed || (state.command_reason && strcmp(state.command_reason, VEHICLE_MODEM_DISABLED_REASON) == 0)) {
        cJSON_AddStringToObject(control_json, "message", VEHICLE_MODEM_DISABLED_MESSAGE);
    }
#endif
    cJSON_AddStringToObject(control_json, "channel", state.command_channel);
    cJSON_AddBoolToObject(control_json, "preconnHit", state.command_preconn_hit);
    // Progress and admin state are sampled under separate locks. An old
    // receipt must never appear on a newly queued command.
    if (ble_route && progress.manual_ack && progress.control_started_us == state.control_started_us &&
            state.command.source && (!strcmp(state.command.source, "manual") || !strcmp(state.command.source, "boot"))) {
        cJSON_AddNumberToObject(control_json, "sentMs", (double)progress.sent_ms);
        cJSON_AddNumberToObject(control_json, "ackMs", (double)progress.ack_ms);
    }
    cJSON_AddNumberToObject(control_json, "lastMs", (double)(state.command_pending ?
                            esp_timer_get_time() / 1000 - state.control_started_us / 1000 : state.control_elapsed_ms));
    if (state.command_rejection >= 0) cJSON_AddNumberToObject(control_json, "rejectCode", state.command_rejection);
    cJSON_AddBoolToObject(control_json, "pending", state.command_pending);
    cJSON_AddBoolToObject(control_json, "busy", vehicle_operation_current() == VEHICLE_OP_CONTROL);
    xSemaphoreGive(state_mutex);
    cJSON_AddItemToObject(root, "control", control_json);
    add_ble_vehicle(root);

    cJSON_AddBoolToObject(ble_json, "ready", ble.ready);
    cJSON_AddBoolToObject(ble_json, "scanning", ble.scanning);
    cJSON_AddStringToObject(ble_json, "scanState", ble.scan_state ? ble.scan_state : "idle");
    cJSON_AddNumberToObject(ble_json, "scanCount", (double)ble.scan_count);
    cJSON_AddBoolToObject(ble_json, "pairing", ble.pairing);
    cJSON_AddStringToObject(ble_json, "pairState", ble.pair_state ? ble.pair_state : "idle");
    cJSON_AddNumberToObject(ble_json, "pairRemaining", (double)ble.pair_remaining_sec);
    cJSON_AddStringToObject(ble_json, "keyName", ble.key_name);
    cJSON_AddBoolToObject(ble_json, "connected", ble.connected);
    cJSON_AddStringToObject(ble_json, "signalSource", ble.signal_source ? ble.signal_source : "");
    cJSON_AddStringToObject(ble_json, "resolvedRpa", ble.resolved_rpa);
    if (ble.has_rssi) {
        cJSON_AddNumberToObject(ble_json, "rssi", ble.rssi);
        cJSON_AddNumberToObject(ble_json, "rssiAgeMs", (double)ble.rssi_age_ms);
    } else {
        cJSON_AddNullToObject(ble_json, "rssi");
        cJSON_AddNullToObject(ble_json, "rssiAgeMs");
    }
    cJSON_AddStringToObject(ble_json, "detail", ble.detail ? ble.detail : "");
    cJSON_AddNumberToObject(ble_json, "cooldown", (double)ble.cooldown_remaining);
    cJSON_AddNumberToObject(ble_json, "stayRemaining", ble.stay_remaining_sec);
    add_ble_config(ble_json, &ble, true);
    cJSON_AddBoolToObject(ble_json, "saved", ble.saved);
    cJSON_AddBoolToObject(ble_json, "autoPending", ble.auto_pending);

    cJSON_AddStringToObject(event_json, "action", ble.last_event.action ? ble.last_event.action : "");
    cJSON_AddStringToObject(event_json, "mode", ble.last_event.mode ? ble.last_event.mode : "");
    cJSON_AddBoolToObject(event_json, "boot", ble.last_event.boot);
    cJSON_AddNumberToObject(event_json, "rssi", ble.last_event.rssi);
    cJSON_AddNumberToObject(event_json, "at", (double)ble.last_event.at_ms);
    cJSON_AddNumberToObject(event_json, "ageMs", (double)ble.last_event.age_ms);
    cJSON_AddStringToObject(event_json, "state", ble.last_event.state ? ble.last_event.state : "");
    cJSON_AddStringToObject(event_json, "reason", ble.last_event.reason ? ble.last_event.reason : "");
    cJSON_AddItemToObject(ble_json, "lastEvent", event_json);
    cJSON_AddItemToObject(root, "ble", ble_json);

    add_key_receipt(root);
    cJSON_AddStringToObject(legacy_json, "mode", byd_legacy_mode_name(legacy.mode));
    cJSON_AddBoolToObject(legacy_json, "ready", legacy.ready);
    cJSON_AddNumberToObject(legacy_json, "configRevision", legacy.config_revision);
    cJSON_AddBoolToObject(legacy_json, "preconnect", legacy.preconnect);
    cJSON_AddBoolToObject(legacy_json, "connected", progress.connected);
    cJSON_AddBoolToObject(legacy_json, "authenticated", progress.authenticated);
    cJSON_AddBoolToObject(legacy_json, "preconnHit", progress.preconn_hit);
    cJSON_AddBoolToObject(legacy_json, "hasSeed", legacy.has_seed);
    cJSON_AddNumberToObject(legacy_json, "seedSize", 0);
    cJSON_AddStringToObject(legacy_json, "seedMode", "builtin");
    cJSON_AddStringToObject(legacy_json, "carMac", legacy.car_mac);
    cJSON_AddNumberToObject(legacy_json, "carAddrType", legacy.car_addr_type);
    cJSON_AddBoolToObject(legacy_json, "hasUid", legacy.has_uid);
    cJSON_AddBoolToObject(legacy_json, "hasPwd", legacy.has_pwd);
    cJSON_AddNumberToObject(legacy_json, "pwdLen", legacy.has_pwd ? 14 : 0);
    cJSON_AddBoolToObject(legacy_json, "busy", progress.busy);
    cJSON_AddStringToObject(legacy_json, "stage", progress.stage);
    cJSON_AddStringToObject(legacy_json, "lastChannel", progress.last_channel);
    cJSON_AddStringToObject(legacy_json, "lastError", progress.last_error);
    cJSON_AddNumberToObject(legacy_json, "lastMs", (double)progress.last_ms);
    cJSON_AddItemToObject(root, "legacy", legacy_json);
    byd_key_family_t family = byd_key_active(&legacy);
    cJSON_AddBoolToObject(legacy_json, "active", family == BYD_KEY_LEGACY);
    cJSON_AddStringToObject(root, "activeKey", byd_key_family_name(family));
    cJSON_AddStringToObject(root, "keyFamily", byd_key_family_name(family));
    cJSON_AddItemToObject(root, "dk", byd_ble_dk_status(family));

    return local_http_json(req, root);
}

static esp_err_t ble_devices(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    ble_nearby_device_t *devices = calloc(BLE_NEARBY_MAX, sizeof(*devices));
    if (!devices) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, NULL);

    bool scanning = false;
    const char *scan_state = "idle";
    size_t count = ble_monitor_get_devices(devices, BLE_NEARBY_MAX, &scanning, &scan_state);

    cJSON *root = cJSON_CreateObject();
    cJSON *list = cJSON_CreateArray();
    if (!root || !list) {
        free(devices);
        cJSON_Delete(root);
        cJSON_Delete(list);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, NULL);
    }
    cJSON_AddBoolToObject(root, "scanning", scanning);
    cJSON_AddStringToObject(root, "state", scan_state ? scan_state : "idle");
    for (size_t i = 0; i < count; ++i) {
        cJSON *item = cJSON_CreateObject();
        if (!item) break;
        cJSON_AddStringToObject(item, "address", devices[i].address);
        cJSON_AddStringToObject(item, "name", devices[i].name);
        cJSON_AddStringToObject(item, "addrType", devices[i].addr_type ? devices[i].addr_type : "public");
        cJSON_AddNumberToObject(item, "rssi", devices[i].rssi);
        cJSON_AddNumberToObject(item, "ageMs", (double)devices[i].age_ms);
        cJSON_AddItemToArray(list, item);
    }
    free(devices);
    cJSON_AddItemToObject(root, "devices", list);
    return local_http_json(req, root);
}

static esp_err_t accepted(httpd_req_t *req)
{
    local_http_headers(req);
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t ble_scan(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[16];
    size_t len = 0;
    esp_err_t err = local_http_recv_body(req, body, sizeof(body), &len);
    if (err == ESP_ERR_INVALID_SIZE) {
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Expected start or stop");
    }
    if (err != ESP_OK) return ESP_FAIL;

    if (len != strlen(body)) return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Expected start or stop");
    if (strcmp(body, "start") == 0) {
        err = ble_monitor_scan_start();
        if (err != ESP_OK) {
            return local_http_error(req, "503 Service Unavailable",
                                    err == ESP_ERR_NO_MEM ? "内存不足，请稍后重试扫描" : "Bluetooth stack not ready", false);
        }
        return accepted(req);
    }
    if (strcmp(body, "stop") == 0) {
        ble_monitor_scan_stop();
        return accepted(req);
    }
    return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Expected start or stop");
}

static esp_err_t ble_pair(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[16];
    size_t len = 0;
    esp_err_t err = local_http_recv_body(req, body, sizeof(body), &len);
    if (err == ESP_ERR_INVALID_SIZE) {
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Expected start or stop");
    }
    if (err != ESP_OK) return ESP_FAIL;

    if (len != strlen(body)) return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Expected start or stop");
    if (strcmp(body, "start") == 0) {
        err = ble_monitor_pair_start();
        if (err == ESP_ERR_TIMEOUT)
            return local_http_error(req, "409 Conflict", "正在控车或维护，暂时无法开启配对。", false);
        if (err == ESP_ERR_NO_MEM)
            return local_http_reject(req, HTTPD_400_BAD_REQUEST, "已达 4 台设备上限，请先移除一台再配对");
        if (err != ESP_OK) {
            local_http_headers(req);
            httpd_resp_set_status(req, "503 Service Unavailable");
            return httpd_resp_sendstr(req, "Bluetooth stack not ready");
        }
        return accepted(req);
    }
    if (strcmp(body, "stop") == 0) {
        ble_monitor_pair_stop();
        return accepted(req);
    }
    return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Expected start or stop");
}

static esp_err_t send_log_entry(httpd_req_t *req, const event_log_entry_t *entry, int64_t now_ms, bool comma)
{
    cJSON *item = cJSON_CreateObject();
    if (!item) return ESP_FAIL;
    char level[] = {entry->level, '\0'};
    bool built = cJSON_AddNumberToObject(item, "seq", entry->seq) &&
                 cJSON_AddNumberToObject(item, "at", (double)entry->epoch_ms) &&
                 cJSON_AddNumberToObject(item, "ageMs", entry->prev_boot ? -1 : (double)(now_ms - entry->mono_ms)) &&
                 cJSON_AddBoolToObject(item, "prevBoot", entry->prev_boot) &&
                 cJSON_AddStringToObject(item, "tag", entry->tag) &&
                 cJSON_AddStringToObject(item, "level", level) &&
                 cJSON_AddStringToObject(item, "msg", entry->msg);
    char chunk[6 * (EVENT_LOG_TAG_MAX + EVENT_LOG_MSG_MAX) + 180];
    chunk[0] = ',';
    char *body = chunk + !comma;
    built = built && cJSON_PrintPreallocated(item, chunk + 1, sizeof(chunk) - 1, false);
    cJSON_Delete(item);
    return built ? httpd_resp_sendstr_chunk(req, body) : ESP_FAIL;
}

static esp_err_t get_logs(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    uint32_t latest_seq;
    size_t count = event_log_window(&latest_seq);
    int64_t now_ms = esp_timer_get_time() / 1000;
    char prefix[96];
    snprintf(prefix, sizeof(prefix), "{\"nowMonoMs\":%" PRId64 ",\"latestSeq\":%" PRIu32 ",\"entries\":[",
             now_ms, latest_seq);
    local_http_headers(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    if (httpd_resp_sendstr_chunk(req, prefix) != ESP_OK) return ESP_FAIL;
    bool comma = false;
    for (size_t i = 0; i < count; ++i) {
        event_log_entry_t entry;
        if (!event_log_read(latest_seq - i, &entry)) break;
        if (send_log_entry(req, &entry, now_ms, comma) != ESP_OK) return ESP_FAIL;
        comma = true;
    }
    if (httpd_resp_sendstr_chunk(req, "]}") != ESP_OK) return ESP_FAIL;
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t clear_logs(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    if (req->content_len != 0) {
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Unexpected request body");
    }
    event_log_clear();
    return accepted(req);
}

static esp_err_t ble_bind(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[256];
    size_t len = 0;
    esp_err_t err = local_http_recv_body(req, body, sizeof(body), &len);
    if (err == ESP_ERR_INVALID_SIZE) {
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Invalid bind payload");
    }
    if (err != ESP_OK) return ESP_FAIL;

    cJSON *root = cJSON_ParseWithLengthOpts(body, len + 1, NULL, true);
    const cJSON *addr_item = cJSON_GetObjectItemCaseSensitive(root, "address");
    if (!addr_item) addr_item = cJSON_GetObjectItemCaseSensitive(root, "mac");
    const cJSON *name_item = cJSON_GetObjectItemCaseSensitive(root, "name");
    const char *address = cJSON_IsString(addr_item) ? addr_item->valuestring : NULL;
    const char *name = cJSON_IsString(name_item) ? name_item->valuestring : "";
    err = address && (!name_item || cJSON_IsString(name_item)) ?
          ble_monitor_bind(address, name) : ESP_ERR_INVALID_ARG;
    cJSON_Delete(root);
    if (err == ESP_ERR_NO_MEM) return local_http_reject(req, HTTPD_400_BAD_REQUEST, "已达 4 台设备上限");
    if (err == ESP_ERR_INVALID_ARG) return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Invalid Bluetooth address");
    if (err != ESP_OK) return local_http_error(req, "500 Internal Server Error", "蓝牙绑定保存失败", false);
    return accepted(req);
}

// Only changes the role of an already bound slot, so pairing stays untouched.
static esp_err_t ble_device_mode(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[160];
    size_t len = 0;
    if (local_http_recv_body(req, body, sizeof(body), &len) != ESP_OK || len != strlen(body) ||
        strstr(body, "\\u0000"))
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, "感应模式请求无效");
    cJSON *root = cJSON_ParseWithLengthOpts(body, len + 1, NULL, true);
    const cJSON *mac = cJSON_GetObjectItemCaseSensitive(root, "mac");
    const cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "mode");
    const char *reason = NULL;
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (cJSON_IsObject(root) && cJSON_GetArraySize(root) == 2 && cJSON_IsString(mac) && cJSON_IsString(mode) &&
        (!strcmp(mode->valuestring, "hybrid") || !strcmp(mode->valuestring, "irk_only")))
        err = ble_monitor_set_irk_only(mac->valuestring, !strcmp(mode->valuestring, "irk_only"), &reason);
    cJSON_Delete(root);
    if (err == ESP_ERR_INVALID_ARG)
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, reason ? reason : "设备或感应模式无效");
    if (err != ESP_OK)
        return local_http_error(req, "500 Internal Server Error", reason ? reason : "感应模式保存失败", false);
    return accepted(req);
}

static esp_err_t ble_rename(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[256];
    size_t len = 0;
    if (local_http_recv_body(req, body, sizeof(body), &len) != ESP_OK || len != strlen(body) ||
        strstr(body, "\\u0000"))
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, "改名请求无效");
    cJSON *root = cJSON_ParseWithLengthOpts(body, len + 1, NULL, true);
    const cJSON *mac = cJSON_GetObjectItemCaseSensitive(root, "mac");
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
    const char *reason = NULL;
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (cJSON_IsObject(root) && cJSON_GetArraySize(root) == 2 && cJSON_IsString(mac) && cJSON_IsString(name))
        err = ble_monitor_rename(mac->valuestring, name->valuestring, &reason);
    cJSON_Delete(root);
    if (err == ESP_ERR_INVALID_ARG)
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, reason ? reason : "设备或名称无效");
    if (err != ESP_OK)
        return local_http_error(req, "500 Internal Server Error", reason ? reason : "设备名称保存失败", false);
    return accepted(req);
}

static esp_err_t ble_role(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[160];
    size_t len = 0;
    if (local_http_recv_body(req, body, sizeof(body), &len) != ESP_OK || len != strlen(body))
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Invalid role payload");
    cJSON *root = cJSON_ParseWithLengthOpts(body, len + 1, NULL, true);
    const cJSON *mac_item = cJSON_GetObjectItemCaseSensitive(root, "mac");
    const cJSON *car_item = cJSON_GetObjectItemCaseSensitive(root, "car");
    const char *mac = cJSON_IsString(mac_item) ? mac_item->valuestring : NULL;
    const char *reason = NULL;
    esp_err_t err = mac && cJSON_IsBool(car_item) ?
                     ble_monitor_set_car_role(mac, cJSON_IsTrue(car_item), &reason) : ESP_ERR_INVALID_ARG;
    cJSON_Delete(root);
    if (err == ESP_ERR_INVALID_ARG) return local_http_reject(req, HTTPD_400_BAD_REQUEST, reason ? reason : "Invalid role payload");
    if (err == ESP_ERR_NO_MEM) return local_http_reject(req, HTTPD_400_BAD_REQUEST, reason ? reason : "车机槽位已满");
    if (err != ESP_OK) return local_http_error(req, "500 Internal Server Error", reason ? reason : "车机标记保存失败", false);
    return accepted(req);
}

static esp_err_t ble_unbind(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (!req->content_len) {
        err = ble_monitor_unbind(NULL);
    } else {
        char body[128];
        size_t len = 0;
        if (local_http_recv_body(req, body, sizeof(body), &len) != ESP_OK || len != strlen(body))
            return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Invalid unbind payload");
        cJSON *root = cJSON_ParseWithLengthOpts(body, len + 1, NULL, true);
        const cJSON *mac = cJSON_GetObjectItemCaseSensitive(root, "mac");
        const cJSON *all = cJSON_GetObjectItemCaseSensitive(root, "all");
        if (cJSON_IsObject(root) && cJSON_GetArraySize(root) == 1) {
            if (cJSON_IsString(mac)) err = ble_monitor_unbind(mac->valuestring);
            else if (cJSON_IsTrue(all)) err = ble_monitor_unbind(NULL);
        }
        cJSON_Delete(root);
    }
    if (err == ESP_ERR_INVALID_ARG) return local_http_reject(req, HTTPD_400_BAD_REQUEST, "请指定已绑定设备的 MAC");
    if (err != ESP_OK) return local_http_error(req, "500 Internal Server Error", "移除设备失败", false);
    return accepted(req);
}

static bool json_int(const cJSON *obj, const char *key, int *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(item)) return false;
    double value = item->valuedouble;
    if (!isfinite(value) || floor(value) != value || value < -10000 || value > 10000) return false;
    *out = (int)value;
    return true;
}

static const char *const invalid_unlock_profile =
    "钥匙类型须为 legacy 或 dk，地址类型须为 0 或 1，解锁指令仅支持 05。";

static bool read_unlock_profile(httpd_req_t *req, const char *field, uint8_t *addr_type,
                                byd_key_family_t *family)
{
    char body[128];
    size_t len;
    if (local_http_recv_body(req, body, sizeof(body), &len) != ESP_OK ||
            len != strlen(body) || strstr(body, "\\u0000")) return false;
    cJSON *root = cJSON_ParseWithLengthOpts(body, len + 1, NULL, true);
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "keyFamily");
    const char *name = cJSON_GetStringValue(item);
    *family = BYD_KEY_AUTO;
    if (name && !strcmp(name, "legacy")) *family = BYD_KEY_LEGACY;
    if (name && !strcmp(name, "dk")) *family = BYD_KEY_DK;
    // Older clients pass an opcode. Validate it, but never use it to select a command.
    const cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, field);
    int addr;
    bool valid = cJSON_IsObject(root) && cJSON_GetArraySize(root) == 1 + (item != NULL) + (cmd != NULL) &&
                 (!item || *family != BYD_KEY_AUTO) &&
                 json_int(root, "addrType", &addr) && (addr == 0 || addr == 1) &&
                 (!cmd || (cJSON_IsNumber(cmd) && cmd->valuedouble == BYD_CMD_UNLOCK) ||
                  (cJSON_IsString(cmd) && !strcmp(cmd->valuestring, "05")));
    if (valid) *addr_type = addr;
    cJSON_Delete(root);
    return valid;
}

// Call with the vehicle operation held. byd_key_active only selects a configured DK.
static byd_key_family_t ready_key_family(void)
{
    byd_legacy_config_status_t legacy;
    byd_legacy_get_config(&legacy);
    byd_key_family_t family = byd_key_active(&legacy);
    return family == BYD_KEY_LEGACY && !legacy.ready ? BYD_KEY_AUTO : family;
}

// Resolve the optional family under VEHICLE_OP_CONTROL. Explicit probes are
// independent of the selected key and of the normal Legacy control policy.
static const char *resolve_unlock_family(byd_key_family_t *family)
{
    if (*family == BYD_KEY_AUTO) *family = ready_key_family();
    if (*family == BYD_KEY_LEGACY) {
        byd_legacy_config_status_t legacy;
        byd_legacy_get_config(&legacy);
        if (!legacy.ready) return "老钥匙未就绪，请检查车机 MAC、手机号和蓝牙密码。";
    } else if (*family == BYD_KEY_DK) {
        byd_dk_key_t dk;
        bool configured = byd_ble_dk_open_key(&dk);
        mbedtls_platform_zeroize(&dk, sizeof(dk));
        if (!configured) return "新钥匙（DK）未就绪，请先在设置中配置新钥匙。";
    } else {
        return "请先配置并启用可用的老钥匙或新钥匙（DK）。";
    }
    return NULL;
}

static uint8_t power_code(const cJSON *item)
{
    if (cJSON_IsNumber(item)) {
        if (item->valuedouble == BYD_CMD_POWER_OFF) return BYD_CMD_POWER_OFF;
        if (item->valuedouble == BYD_CMD_POWER_OFF_ALT) return BYD_CMD_POWER_OFF_ALT;
    } else if (cJSON_IsString(item)) {
        const char *s = item->valuestring;
        if (!strcmp(s, "08") || !strcmp(s, "0x08")) return BYD_CMD_POWER_OFF;
        if (!strcmp(s, "09") || !strcmp(s, "0x09")) return BYD_CMD_POWER_OFF_ALT;
    }
    return 0;
}

static uint8_t window_code(const cJSON *item)
{
    if (cJSON_IsNumber(item)) {
        if (item->valuedouble == 12) return BYD_CMD_CLOSE_WINDOWS;
        if (item->valuedouble == 11) return BYD_CMD_CLOSE_WINDOWS_ALT;
    } else if (cJSON_IsString(item)) {
        const char *s = item->valuestring;
        if (!strcmp(s, "0C") || !strcmp(s, "0x0C")) return BYD_CMD_CLOSE_WINDOWS;
        if (!strcmp(s, "0B") || !strcmp(s, "0x0B")) return BYD_CMD_CLOSE_WINDOWS_ALT;
    }
    return 0;
}

#if CONFIG_IDF_TARGET_ESP32S3
static esp_err_t indicator_brightness(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[64];
    size_t len;
    if (local_http_recv_body(req, body, sizeof(body), &len) != ESP_OK ||
            len != strlen(body) || strstr(body, "\\u0000")) {
        return local_http_error(req, "400 Bad Request", "亮度参数无效", true);
    }
    cJSON *root = cJSON_ParseWithLengthOpts(body, len + 1, NULL, true);
    int tx, rgb;
    bool valid = cJSON_IsObject(root) && cJSON_GetArraySize(root) == 2 &&
                 json_int(root, "tx", &tx) && json_int(root, "rgb", &rgb);
    cJSON_Delete(root);
    esp_err_t err = valid ? ble_monitor_set_brightness(tx, rgb) : ESP_ERR_INVALID_ARG;
    if (err == ESP_ERR_INVALID_ARG)
        return local_http_error(req, "400 Bad Request", "亮度须为 0 到 100 之间的整数", false);
    if (err != ESP_OK)
        return local_http_error(req, "503 Service Unavailable", "亮度保存失败，请稍后重试", false);
    return accepted(req);
}
#endif

static esp_err_t ble_appearance(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[64];
    size_t len;
    if (local_http_recv_body(req, body, sizeof(body), &len) != ESP_OK ||
            len != strlen(body) || strstr(body, "\\u0000")) {
        return local_http_error(req, "400 Bad Request", "蓝牙标识参数无效", true);
    }
    cJSON *root = cJSON_ParseWithLengthOpts(body, len + 1, NULL, true);
    int appearance;
    bool valid = cJSON_IsObject(root) && cJSON_GetArraySize(root) == 1 &&
                 json_int(root, "appearance", &appearance);
    cJSON_Delete(root);
    esp_err_t err = valid ? ble_monitor_set_appearance(appearance) : ESP_ERR_INVALID_ARG;
    if (err == ESP_ERR_INVALID_ARG)
        return local_http_error(req, "400 Bad Request", "请选择支持的蓝牙标识", false);
    if (err != ESP_OK)
        return local_http_error(req, "503 Service Unavailable", "蓝牙标识保存失败，请稍后重试", false);
    return accepted(req);
}

static esp_err_t stay_duration(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[64];
    size_t len;
    if (local_http_recv_body(req, body, sizeof(body), &len) != ESP_OK ||
            len != strlen(body) || strstr(body, "\\u0000")) {
        return local_http_error(req, "400 Bad Request", "驻留时长参数无效", true);
    }
    cJSON *root = cJSON_ParseWithLengthOpts(body, len + 1, NULL, true);
    int minutes = 0;
    bool valid = cJSON_IsObject(root) && cJSON_GetArraySize(root) == 1 && json_int(root, "minutes", &minutes);
    cJSON_Delete(root);
    esp_err_t err = valid ? ble_monitor_set_stay_minutes(minutes) : ESP_ERR_INVALID_ARG;
    if (err == ESP_ERR_INVALID_ARG)
        return local_http_error(req, "400 Bad Request", "请输入 1 到 1440 之间的整数分钟数", false);
    if (err != ESP_OK)
        return local_http_error(req, "503 Service Unavailable", "驻留时长保存失败，请稍后重试", false);
    return accepted(req);
}

static esp_err_t ble_config(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    ble_monitor_status_t ble;
    ble_monitor_get_status(&ble);
    if (req->method == HTTP_GET) {
        cJSON *json = cJSON_CreateObject();
        if (json) add_ble_config(json, &ble, false);
        return local_http_json(req, json);
    }
    char body[512];
    size_t len = 0;
    esp_err_t err = local_http_recv_body(req, body, sizeof(body), &len);
    if (err == ESP_ERR_INVALID_SIZE) {
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Invalid automation settings");
    }
    if (err != ESP_OK) return ESP_FAIL;

    cJSON *root = cJSON_ParseWithLengthOpts(body, len + 1, NULL, true);
    const cJSON *auto_unlock = cJSON_GetObjectItemCaseSensitive(root, "autoUnlock");
    const cJSON *micro = cJSON_GetObjectItemCaseSensitive(root, "microEnabled");
    const cJSON *compat28 = cJSON_GetObjectItemCaseSensitive(root, "microCompat28");
    const cJSON *unlock_ac = cJSON_GetObjectItemCaseSensitive(root, "autoUnlockAc");
    const cJSON *dk_preconnect = cJSON_GetObjectItemCaseSensitive(root, "dkAutoPreconnect");
    const cJSON *auto_lock = cJSON_GetObjectItemCaseSensitive(root, "autoLock");
    const cJSON *dry_run = cJSON_GetObjectItemCaseSensitive(root, "dryRun");
    int near = 0, far = 0, cooldown = 0;
    int sig_timeout = BLE_DEFAULT_SIGNAL_TIMEOUT_SEC;
    int near_samples = BLE_DEFAULT_NEAR_SAMPLES;
    const cJSON *timeout_item = cJSON_GetObjectItemCaseSensitive(root, "signalTimeout");
    const cJSON *samples_item = cJSON_GetObjectItemCaseSensitive(root, "nearSamples");
    bool timeout_ok = !timeout_item || (json_int(root, "signalTimeout", &sig_timeout) &&
                       sig_timeout >= BLE_SIGNAL_TIMEOUT_MIN_SEC && sig_timeout <= BLE_SIGNAL_TIMEOUT_MAX_SEC);
    bool samples_ok = !samples_item || json_int(root, "nearSamples", &near_samples);
    const cJSON *power = cJSON_GetObjectItemCaseSensitive(root, "autoLockPowerOff");
    const cJSON *windows = cJSON_GetObjectItemCaseSensitive(root, "autoLockCloseWindows");
    const cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, "closeWindowCmd");
    uint8_t code = cmd ? window_code(cmd) : ble.config.close_window_cmd;
    const cJSON *power_item = cJSON_GetObjectItemCaseSensitive(root, "powerOffCmd");
    uint8_t power_cmd = power_item ? power_code(power_item) : ble.config.power_off_cmd;
    int lock_step_ms = ble.config.lock_step_ms;
    bool step_ok = !cJSON_GetObjectItemCaseSensitive(root, "lockStepMs") ||
                   json_int(root, "lockStepMs", &lock_step_ms);
    bool parsed = (!micro || cJSON_IsBool(micro)) && (!compat28 || cJSON_IsBool(compat28)) &&
                  power_cmd && code && (!power || cJSON_IsBool(power)) && (!windows || cJSON_IsBool(windows)) &&
                  cJSON_IsBool(auto_unlock) && cJSON_IsBool(auto_lock) &&
                  (!dk_preconnect || cJSON_IsBool(dk_preconnect)) && (!unlock_ac || cJSON_IsBool(unlock_ac)) &&
                  cJSON_IsBool(dry_run) && timeout_ok && samples_ok && step_ok &&
                  json_int(root, "near", &near) &&
                  json_int(root, "far", &far) &&
                  json_int(root, "cooldown", &cooldown);
    const char *error_message = "Invalid automation settings";
    err = parsed ? ble_monitor_update_config(
        cJSON_IsTrue(auto_unlock), cJSON_IsTrue(auto_lock), cJSON_IsTrue(dry_run),
        near, far, cooldown, sig_timeout, near_samples,
        dk_preconnect ? cJSON_IsTrue(dk_preconnect) : ble.config.dk_auto_preconnect,
        unlock_ac ? cJSON_IsTrue(unlock_ac) : ble.config.auto_unlock_ac,
        micro ? cJSON_IsTrue(micro) : ble.config.micro_enabled,
        compat28 ? cJSON_IsTrue(compat28) : ble.config.micro_compat28,
        power ? cJSON_IsTrue(power) : ble.config.auto_lock_power_off, power_cmd,
        windows ? cJSON_IsTrue(windows) : ble.config.auto_lock_close_windows, code,
        lock_step_ms, &error_message) : ESP_ERR_INVALID_ARG;
    cJSON_Delete(root);
    if (err == ESP_ERR_INVALID_ARG) return local_http_reject(req, HTTPD_400_BAD_REQUEST, error_message);
    if (err != ESP_OK) return local_http_error(req, "500 Internal Server Error", error_message, false);
    ble_monitor_get_status(&ble);
    httpd_resp_set_status(req, "202 Accepted");
    cJSON *json = cJSON_CreateObject();
    if (json) {
        cJSON_AddBoolToObject(json, "ok", true);
        add_ble_config(json, &ble, false);
    }
    return local_http_json(req, json);
}

typedef struct {
    httpd_req_t *req;
    byd_key_family_t family;
    uint8_t addr_type;
} probe_job_t;

static void probe_worker(void *arg)
{
    probe_job_t job = *(probe_job_t *)arg;
    free(arg);
    int64_t start = esp_timer_get_time();
    const char *reason;
    uint8_t status_byte = 0;
    byd_ble_result_t result = byd_ble_probe_unlock(job.family, job.addr_type, &reason, &status_byte);
    int64_t elapsed = (esp_timer_get_time() - start) / 1000;
    vehicle_operation_release(VEHICLE_OP_CONTROL);
    cJSON *json = cJSON_CreateObject();
    if (json) {
        bool ack = result == BLE_CTRL_OK;
        cJSON_AddBoolToObject(json, "ok", ack && strcmp(reason, "ble_status_mismatch") != 0);
        cJSON_AddBoolToObject(json, "acknowledged", ack);
        cJSON_AddStringToObject(json, "keyFamily", byd_key_family_name(job.family));
        cJSON_AddNumberToObject(json, "addrType", job.addr_type);
        cJSON_AddStringToObject(json, "cmdHex", "05");
        if (result == BLE_CTRL_OK || result == BLE_CTRL_REJECTED) cJSON_AddNumberToObject(json, "status", status_byte);
        else cJSON_AddNullToObject(json, "status");
        cJSON_AddStringToObject(json, "message", reason);
        cJSON_AddNumberToObject(json, "elapsedMs", (double)elapsed);
    }
    local_http_json(job.req, json);
    httpd_req_async_handler_complete(job.req);
    vTaskDelete(NULL);
}

static esp_err_t ble_test_unlock(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    uint8_t addr_type;
    byd_key_family_t family;
    if (!read_unlock_profile(req, "cmd", &addr_type, &family)) {
        return local_http_error(req, "400 Bad Request", invalid_unlock_profile, true);
    }
    if (vehicle_operation_try_acquire(VEHICLE_OP_CONTROL) != VEHICLE_OP_IDLE) {
        return local_http_error(req, "409 Conflict", "设备正忙，请稍后重试。", false);
    }
    const char *error = resolve_unlock_family(&family);
    if (error) {
        vehicle_operation_release(VEHICLE_OP_CONTROL);
        return local_http_error(req, "400 Bad Request", error, false);
    }
    probe_job_t *job = malloc(sizeof(*job));
    if (!job || httpd_req_async_handler_begin(req, &job->req) != ESP_OK) {
        free(job);
        vehicle_operation_release(VEHICLE_OP_CONTROL);
        return local_http_error(req, "503 Service Unavailable", "无法启动解锁测试", false);
    }
    job->family = family;
    job->addr_type = addr_type;
    if (xTaskCreate(probe_worker, "ble_probe", 5120, job, 4, NULL) != pdPASS) {
        vehicle_operation_release(VEHICLE_OP_CONTROL);
        local_http_error(job->req, "503 Service Unavailable", "无法启动解锁测试", false);
        httpd_req_async_handler_complete(job->req);
        free(job);
    }
    return ESP_OK;
}

static esp_err_t set_unlock_address(byd_key_family_t family, uint8_t addr_type)
{
    return family == BYD_KEY_DK ? byd_ble_dk_set_car_addr_type(addr_type) :
                                  byd_legacy_set_car_addr_type(addr_type);
}

static esp_err_t apply_unlock_profile(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    uint8_t addr_type;
    byd_key_family_t family;
    if (!read_unlock_profile(req, "unlockCmd", &addr_type, &family)) {
        return local_http_error(req, "400 Bad Request", invalid_unlock_profile, true);
    }
    if (vehicle_operation_try_acquire(VEHICLE_OP_CONTROL) != VEHICLE_OP_IDLE) {
        return local_http_error(req, "409 Conflict", "设备正忙，请稍后重试。", false);
    }
    const char *error = resolve_unlock_family(&family);
    if (error || !byd_legacy_begin_settings()) {
        vehicle_operation_release(VEHICLE_OP_CONTROL);
        return error ? local_http_error(req, "400 Bad Request", error, false) :
                       local_http_error(req, "409 Conflict", "设备正忙，请稍后重试。", false);
    }
    // The address setters atomically activate the tested family and invalidate the idle link.
    esp_err_t err = set_unlock_address(family, addr_type);
    if (err == ESP_OK) key_saved(NULL);
    byd_legacy_end_settings();
    vehicle_operation_release(VEHICLE_OP_CONTROL);
    if (err != ESP_OK) return local_http_error(req, "500 Internal Server Error", "保存失败，请核对当前配置。", false);
    cJSON *json = cJSON_CreateObject();
    if (json) {
        cJSON_AddBoolToObject(json, "ok", true);
        cJSON_AddStringToObject(json, "keyFamily", byd_key_family_name(family));
        cJSON_AddNumberToObject(json, "carAddrType", addr_type);
    }
    return local_http_json(req, json);
}

static esp_err_t update_token(httpd_req_t *req)
{
    if (local_http_authorize(req, true) == ACCESS_DENIED) return ESP_FAIL;
#if CONFIG_QCBY_ENABLE_4G_MODEM
    if (req->content_len != 0 && req->content_len != ADMIN_TOKEN_LENGTH) {
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Expected a 64-character hex token");
    }
    char token[ADMIN_TOKEN_LENGTH + 1] = {0};
    unsigned read = 0;
    while (read < req->content_len) {
        int count = httpd_req_recv(req, token + read, req->content_len - read);
        if (count <= 0) {
            memset(token, 0, sizeof(token));
            return ESP_FAIL;
        }
        read += count;
    }
    if (read && !local_admin_valid_token(token, read)) {
        memset(token, 0, sizeof(token));
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Expected a 64-character hex token");
    }
    local_admin_queue_token(token);
    memset(token, 0, sizeof(token));
    return accepted(req);
#else
    return local_http_error(req, "409 Conflict", VEHICLE_MODEM_DISABLED_MESSAGE, req->content_len != 0);
#endif
}

static esp_err_t refresh(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
#if CONFIG_QCBY_ENABLE_4G_MODEM
    if (req->content_len != 0) {
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Unexpected request body");
    }
    xEventGroupSetBits(events, REFRESH_REQUESTED | WORK_WAKEUP);
    return accepted(req);
#else
    return local_http_error(req, "409 Conflict", VEHICLE_MODEM_DISABLED_MESSAGE, req->content_len != 0);
#endif
}

static void new_request_id(char id[37])
{
    unsigned char bytes[16];
    esp_fill_random(bytes, sizeof(bytes));
    bytes[6] = (bytes[6] & 0x0f) | 0x40;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
    snprintf(id, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
             bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
}

static const char *control_rejection_message(const char *reason)
{
    if (strcmp(reason, "ota_busy") == 0) return "固件升级中，请重启完成后再控车";
    if (strcmp(reason, "maintenance_busy") == 0) return "设备正在维护，请稍后再控车";
    if (strcmp(reason, "control_busy") == 0) return "正在处理另一条控车指令";
    if (strcmp(reason, "pairing_busy") == 0) return "请先结束手机蓝牙配对";
    if (strcmp(reason, "ble_not_ready") == 0) return "老钥匙蓝牙未就绪，请检查车机 MAC 和凭据";
#if !CONFIG_QCBY_ENABLE_4G_MODEM
    return VEHICLE_MODEM_DISABLED_MESSAGE;
#else
    if (strcmp(reason, "token_missing") == 0) return "请先配置 4G 访问令牌";
    if (strcmp(reason, "unauthorized") == 0) return "4G 令牌未通过鉴权";
    return "4G 未上线，当前没有可用控车通道";
#endif
}

static esp_err_t submit_control(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[8];
    size_t len = 0;
    esp_err_t err = local_http_recv_body(req, body, sizeof(body), &len);
    if (err != ESP_OK && err != ESP_ERR_INVALID_SIZE) return ESP_FAIL;
    const char *action = err == ESP_OK && len == strlen(body) ? vehicle_control_action(body) : NULL;
    if (!action) return local_http_reject(req, HTTPD_400_BAD_REQUEST, "不支持的控车动作");

    const char *reason = queue_control(action, "manual", NULL);
    if (reason) {
        local_http_headers(req);
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        return httpd_resp_sendstr(req, control_rejection_message(reason));
    }
    return accepted(req);
}

static bool begin_legacy_settings(void)
{
    if (vehicle_operation_try_acquire(VEHICLE_OP_LEGACY) != VEHICLE_OP_IDLE) return false;
    if (byd_legacy_begin_settings()) return true;
    vehicle_operation_release(VEHICLE_OP_LEGACY);
    return false;
}

static void end_legacy_settings(void)
{
    byd_legacy_end_settings();
    vehicle_operation_release(VEHICLE_OP_LEGACY);
}

static bool key_write_header(httpd_req_t *req, key_write_check_t *check)
{
    const char *name = "X-QCBY-Write";
    size_t n = httpd_req_get_hdr_value_len(req, name);
    if (n == 0) return true;
    char value[98];
    if (n != sizeof(value) - 1 ||
            httpd_req_get_hdr_value_str(req, name, value, sizeof(value)) != ESP_OK) return false;
    const char *hex = "0123456789abcdef";
    bool valid = value[32] == '.' && strspn(value, hex) == 32 && strspn(value + 33, hex) == 64;
    if (valid) {
        memcpy(check->id, value, 32);
        memcpy(check->tag, value + 33, 64);
    }
    mbedtls_platform_zeroize(value, sizeof(value));
    return valid;
}

static esp_err_t verified_legacy_response(httpd_req_t *req)
{
    byd_legacy_config_status_t current;
    byd_legacy_get_config(&current);
    byd_key_family_t family = byd_key_active(&current);
    cJSON *root = cJSON_CreateObject();
    if (root) {
        add_key_receipt(root);
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddStringToObject(root, "keyFamily", byd_key_family_name(family));
        cJSON_AddBoolToObject(root, "active", family == BYD_KEY_LEGACY);
        cJSON_AddBoolToObject(root, "ready", current.ready);
        cJSON_AddBoolToObject(root, "hasSeed", current.has_seed);
        cJSON_AddBoolToObject(root, "hasUid", current.has_uid);
        cJSON_AddBoolToObject(root, "hasPwd", current.has_pwd);
        cJSON_AddNumberToObject(root, "pwdLen", current.has_pwd ? 14 : 0);
        cJSON_AddStringToObject(root, "mode", byd_legacy_mode_name(current.mode));
        cJSON_AddStringToObject(root, "carMac", current.car_mac);
        cJSON_AddNumberToObject(root, "carAddrType", current.car_addr_type);
        cJSON_AddBoolToObject(root, "preconnect", current.preconnect);
    }
    return local_http_json(req, root);
}

static esp_err_t legacy_config(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[192] = {0};
    size_t len = 0;
    key_write_check_t check = {0};
    esp_err_t err = local_http_recv_body(req, body, sizeof(body), &len);
    if (err == ESP_OK) {
        if (!len || len != strlen(body) || !key_write_header(req, &check)) err = ESP_ERR_INVALID_ARG;
        else if (!begin_legacy_settings()) err = ESP_ERR_INVALID_STATE;
        else {
            err = byd_legacy_update_checked(body, &check);
            if (err == ESP_OK) key_saved(&check);
            end_legacy_settings();
        }
    }
    mbedtls_platform_zeroize(body, sizeof(body));
    mbedtls_platform_zeroize(&check, sizeof(check));
    if (err == ESP_OK && key_write_id[0]) return verified_legacy_response(req);
    return local_legacy_response(req, err, NULL);
}

static esp_err_t legacy_clear(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[24];
    size_t len;
    esp_err_t err = local_http_recv_body(req, body, sizeof(body), &len);
    if (err != ESP_OK) return local_legacy_response(req, err, NULL);
    bool all = strcmp(body, "target=all") == 0;
    bool seed = all || strcmp(body, "target=seed") == 0;
    bool creds = all || strcmp(body, "target=creds") == 0;
    if (len != strlen(body) || !(seed || creds)) err = ESP_ERR_INVALID_ARG;
    else if (!begin_legacy_settings()) err = ESP_ERR_INVALID_STATE;
    else {
        err = byd_legacy_clear(seed, creds);
        if (err == ESP_OK) key_saved(NULL);
        end_legacy_settings();
    }
    return local_legacy_response(req, err, NULL);
}

static esp_err_t legacy_disconnect(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    if (req->content_len != 0) return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Unexpected request body");
    if (!begin_legacy_settings()) return local_legacy_response(req, ESP_ERR_INVALID_STATE, NULL);
    byd_legacy_disconnect();
    end_legacy_settings();
    byd_legacy_progress_t progress;
    byd_legacy_get_progress(&progress);
    esp_err_t err = progress.connected ? ESP_ERR_TIMEOUT : ESP_OK;
    return local_legacy_response(req, err, NULL);
}

static esp_err_t dk_config_response(httpd_req_t *req)
{
    byd_legacy_config_status_t legacy;
    byd_legacy_get_config(&legacy);
    byd_key_family_t family = byd_key_active(&legacy);
    cJSON *root = byd_ble_dk_status(family);
    if (root) cJSON_AddStringToObject(root, "keyFamily", byd_key_family_name(family));
    add_key_receipt(root);
    return local_http_json(req, root);
}

static esp_err_t dk_config_get(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    return dk_config_response(req);
}

static esp_err_t dk_settings_error(httpd_req_t *req, esp_err_t err)
{
    if (err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_SIZE) {
        return local_http_error(req, "400 Bad Request", "Invalid key configuration", false);
    }
    if (err == ESP_ERR_INVALID_STATE || err == ESP_ERR_NOT_FOUND) {
        return local_http_error(req, "409 Conflict",
                                err == ESP_ERR_NOT_FOUND ? "Key family is not configured" : "Vehicle operation busy", false);
    }
    return local_http_error(req, "500 Internal Server Error", "Could not save key configuration", false);
}

static esp_err_t dk_settings_post(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    bool select = strcmp(req->uri, "/api/key-family") == 0;
    key_write_check_t check = {0};
    char body[400] = {0};
    size_t len = 0;
    esp_err_t err = local_http_recv_body(req, body, sizeof(body), &len);
    cJSON *json = NULL;
    if (err == ESP_OK && len == strlen(body) && !strstr(body, "\\u0000")) {
        json = cJSON_ParseWithLengthOpts(body, len + 1, NULL, true);
    }
    if (err == ESP_OK) {
        if (!cJSON_IsObject(json) || !key_write_header(req, &check) || (select && check.id[0]))
            err = ESP_ERR_INVALID_ARG;
        else if (!begin_legacy_settings()) err = ESP_ERR_INVALID_STATE;
        else {
            if (select) {
                const cJSON *family = cJSON_GetObjectItemCaseSensitive(json, "family");
                const char *name = cJSON_GetStringValue(family);
                if (name && strcmp(name, "dk") == 0) err = byd_key_select(BYD_KEY_DK);
                else if (name && strcmp(name, "legacy") == 0) {
                    byd_legacy_config_status_t legacy;
                    byd_legacy_get_config(&legacy);
                    err = legacy.car_mac[0] && legacy.has_uid && legacy.has_pwd ?
                        byd_key_select(BYD_KEY_LEGACY) : ESP_ERR_NOT_FOUND;
                } else err = ESP_ERR_INVALID_ARG;
            } else {
                err = byd_ble_dk_save(json, &check);
            }
            if (err == ESP_OK) key_saved(&check);
            end_legacy_settings();
        }
    }
    if (cJSON_IsObject(json)) {
        cJSON *item;
        cJSON_ArrayForEach(item, json) {
            if (cJSON_IsString(item)) mbedtls_platform_zeroize(item->valuestring, strlen(item->valuestring));
        }
    }
    cJSON_Delete(json);
    mbedtls_platform_zeroize(body, sizeof(body));
    mbedtls_platform_zeroize(&check, sizeof(check));
    return err == ESP_OK ? dk_config_response(req) : dk_settings_error(req, err);
}

static esp_err_t dk_clear(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    if (req->content_len) return dk_settings_error(req, ESP_ERR_INVALID_ARG);
    if (!begin_legacy_settings()) return dk_settings_error(req, ESP_ERR_INVALID_STATE);
    esp_err_t err = byd_ble_dk_clear();
    if (err == ESP_OK) key_saved(NULL);
    end_legacy_settings();
    return err == ESP_OK ? dk_config_response(req) : dk_settings_error(req, err);
}

static esp_err_t dk_test_response(httpd_req_t *req, bool ok, const byd_dk_result_t *result)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return local_http_json(req, NULL);
    cJSON_AddBoolToObject(root, "ok", ok);
    cJSON_AddStringToObject(root, "stage", result->stage);
    cJSON_AddStringToObject(root, "message", result->message);
    cJSON_AddNumberToObject(root, "status", result->status);
    cJSON_AddNumberToObject(root, "elapsedMs", (double)result->elapsed_ms);
    return local_http_json(req, root);
}

static void dk_test_worker(void *arg)
{
    httpd_req_t *req = arg;
    byd_dk_result_t result;
    bool ok = byd_ble_dk_test_auth(&result);
    vehicle_operation_release(VEHICLE_OP_LEGACY);
    dk_test_response(req, ok, &result);
    httpd_req_async_handler_complete(req);
    vTaskDelete(NULL);
}

static esp_err_t dk_test_auth(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    if (req->content_len) return dk_settings_error(req, ESP_ERR_INVALID_ARG);
    if (vehicle_operation_try_acquire(VEHICLE_OP_LEGACY) != VEHICLE_OP_IDLE) {
        const byd_dk_result_t result = {.stage = "connect", .message = "Vehicle operation busy"};
        httpd_resp_set_status(req, "409 Conflict");
        return dk_test_response(req, false, &result);
    }
    httpd_req_t *async;
    if (httpd_req_async_handler_begin(req, &async) != ESP_OK) {
        vehicle_operation_release(VEHICLE_OP_LEGACY);
        return local_http_error(req, "503 Service Unavailable", "Could not start authentication test", false);
    }
    if (xTaskCreate(dk_test_worker, "dk_test", 4096, async, 4, NULL) != pdPASS) {
        vehicle_operation_release(VEHICLE_OP_LEGACY);
        local_http_error(async, "503 Service Unavailable", "Could not start authentication test", false);
        httpd_req_async_handler_complete(async);
    }
    return ESP_OK;
}

static esp_err_t update_wifi(httpd_req_t *req)
{
    if (local_http_authorize(req, true) == ACCESS_DENIED) return ESP_FAIL;
    char body[400] = {0};
    local_wifi_settings_t settings = {0};
    size_t read = 0;
    esp_err_t err = local_http_recv_body(req, body, sizeof(body), &read);
    if (err != ESP_OK) {
        mbedtls_platform_zeroize(body, sizeof(body));
        if (err == ESP_ERR_INVALID_SIZE) return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Invalid Wi-Fi settings");
        return ESP_FAIL;
    }
    if (read) {
        cJSON *root = cJSON_ParseWithLengthOpts(body, read + 1, NULL, true);
        const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "ssid"));
        char *key = (char *)cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "password"));
        bool valid = ssid && key && strlen(ssid) < sizeof(settings.ssid) && strlen(key) < sizeof(settings.password);
        if (valid) {
            strlcpy(settings.ssid, ssid, sizeof(settings.ssid));
            strlcpy(settings.password, key, sizeof(settings.password));
            valid = local_wifi_valid(&settings);
        }
        if (key) memset(key, 0, strlen(key));
        cJSON_Delete(root);
        memset(body, 0, sizeof(body));
        if (!valid) {
            memset(&settings, 0, sizeof(settings));
            return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Invalid Wi-Fi settings");
        }
    }
    local_wifi_apply(&settings);
    memset(&settings, 0, sizeof(settings));
    return accepted(req);
}

static esp_err_t update_boot_button(httpd_req_t *req)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[96];
    size_t len = 0;
    if (local_http_recv_body(req, body, sizeof(body), &len) != ESP_OK ||
            len != strlen(body) || strstr(body, "\\u0000")) {
        return local_http_error(req, "400 Bad Request", "BOOT 按键参数无效", true);
    }
    cJSON *root = cJSON_ParseWithLengthOpts(body, len + 1, NULL, true);
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (cJSON_IsObject(root) && cJSON_GetArraySize(root) == 2) {
        const char *tap = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "short"));
        const char *hold = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "long"));
        err = boot_button_set(tap, hold);
    }
    cJSON_Delete(root);
    if (err == ESP_ERR_INVALID_ARG)
        return local_http_error(req, "400 Bad Request", "请分别选择短按和长按功能", false);
    if (err != ESP_OK)
        return local_http_error(req, "503 Service Unavailable", "按键设置保存失败，请稍后重试", false);
    return accepted(req);
}

static esp_err_t update_wifi_switch(httpd_req_t *req, bool power_up_setting)
{
    if (local_http_authorize(req, false) == ACCESS_DENIED) return ESP_FAIL;
    char body[16];
    size_t len = 0;
    esp_err_t err = local_http_recv_body(req, body, sizeof(body), &len);
    if (err == ESP_ERR_INVALID_SIZE) {
        return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Expected on or off");
    }
    if (err != ESP_OK) return ESP_FAIL;
    bool next;
    if (len != strlen(body)) return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Expected on or off");
    if (strcmp(body, "on") == 0) next = true;
    else if (strcmp(body, "off") == 0) next = false;
    else return local_http_reject(req, HTTPD_400_BAD_REQUEST, "Expected on or off");

    if (power_up_setting) {
        if (local_wifi_set_auto_on_power_up(next) != ESP_OK)
            return local_http_error(req, "503 Service Unavailable", "Wi-Fi 上电设置保存失败，请重试。", false);
        return accepted(req);
    }

    esp_err_t resp = accepted(req);
    if (!next) vTaskDelay(pdMS_TO_TICKS(120));
    local_wifi_set_radio(next, "管理页");
    return resp;
}

static esp_err_t update_wifi_radio(httpd_req_t *req)
{
    return update_wifi_switch(req, false);
}

static esp_err_t update_wifi_power_up(httpd_req_t *req)
{
    return update_wifi_switch(req, true);
}

void local_admin_start(void)
{
    state_mutex = xSemaphoreCreateMutex();
    configASSERT(state_mutex);
#if CONFIG_QCBY_ENABLE_4G_MODEM
    token_updates = xQueueCreate(1, ADMIN_TOKEN_LENGTH + 1);
    events = xEventGroupCreate();
    configASSERT(token_updates && events);
#endif

    local_wifi_start();
    byd_legacy_store_init();
    byd_ble_dk_init();
    byd_legacy_ble_init();
    ble_monitor_start();
    boot_button_start();
    local_http_init();
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 6144;
    config.open_fn = local_http_accept;
    config.max_open_sockets = 4;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;
    httpd_handle_t server;
    static const httpd_uri_t routes[] = {
        { .uri = "/", .method = HTTP_GET, .handler = page },
        { .uri = "/micro-diag", .method = HTTP_GET, .handler = page, .user_ctx = (void *)micro_diag_html_start },
        { .uri = "/api/ble/micro-diag", .method = HTTP_GET, .handler = diag_status },
        { .uri = "/api/ble/micro-diag", .method = HTTP_POST, .handler = diag_request },
        { .uri = "/api/status", .method = HTTP_GET, .handler = status },
        { .uri = "/api/token", .method = HTTP_POST, .handler = update_token },
        { .uri = "/api/refresh", .method = HTTP_POST, .handler = refresh },
        { .uri = "/api/control", .method = HTTP_POST, .handler = submit_control },
        { .uri = "/api/legacy/config", .method = HTTP_POST, .handler = legacy_config },
        { .uri = "/api/legacy/disconnect", .method = HTTP_POST, .handler = legacy_disconnect },
        { .uri = "/api/legacy/seed", .method = HTTP_POST, .handler = local_ota_seed },
        { .uri = "/api/legacy/clear", .method = HTTP_POST, .handler = legacy_clear },
        { .uri = "/api/dk/config", .method = HTTP_GET, .handler = dk_config_get },
        { .uri = "/api/dk/config", .method = HTTP_POST, .handler = dk_settings_post },
        { .uri = "/api/dk/clear", .method = HTTP_POST, .handler = dk_clear },
        { .uri = "/api/dk/test-auth", .method = HTTP_POST, .handler = dk_test_auth },
        { .uri = "/api/key-family", .method = HTTP_POST, .handler = dk_settings_post },
        { .uri = "/api/wifi", .method = HTTP_POST, .handler = update_wifi },
        { .uri = "/api/wifi/radio", .method = HTTP_POST, .handler = update_wifi_radio },
        { .uri = "/api/wifi/power-up", .method = HTTP_POST, .handler = update_wifi_power_up },
        { .uri = "/api/ble/test-unlock", .method = HTTP_POST, .handler = ble_test_unlock },
        { .uri = "/api/ble/apply-unlock-profile", .method = HTTP_POST, .handler = apply_unlock_profile },
        { .uri = "/api/ble/vehicle", .method = HTTP_POST, .handler = read_ble_vehicle },
        { .uri = "/api/ble/devices", .method = HTTP_GET, .handler = ble_devices },
        { .uri = "/api/ble/scan", .method = HTTP_POST, .handler = ble_scan },
        { .uri = "/api/ble/pair", .method = HTTP_POST, .handler = ble_pair },
        { .uri = "/api/ble/unbind", .method = HTTP_POST, .handler = ble_unbind },
        { .uri = "/api/ble/bind", .method = HTTP_POST, .handler = ble_bind },
        { .uri = "/api/ble/device-mode", .method = HTTP_POST, .handler = ble_device_mode },
        { .uri = "/api/ble/rename", .method = HTTP_POST, .handler = ble_rename },
        { .uri = "/api/ble/role", .method = HTTP_POST, .handler = ble_role },
        { .uri = "/api/ble/config", .method = HTTP_GET, .handler = ble_config },
        { .uri = "/api/ble/config", .method = HTTP_POST, .handler = ble_config },
        { .uri = "/api/ble/stay-duration", .method = HTTP_POST, .handler = stay_duration },
        { .uri = "/api/ble/appearance", .method = HTTP_POST, .handler = ble_appearance },
#if CONFIG_IDF_TARGET_ESP32S3
        { .uri = "/api/indicators/brightness", .method = HTTP_POST, .handler = indicator_brightness },
#endif
        { .uri = "/api/system/boot", .method = HTTP_POST, .handler = update_boot_button },
        { .uri = "/api/system/ota", .method = HTTP_POST, .handler = local_ota_upload },
        { .uri = "/api/logs", .method = HTTP_GET, .handler = get_logs },
        { .uri = "/api/logs/clear", .method = HTTP_POST, .handler = clear_logs },
    };
    config.max_uri_handlers = sizeof(routes) / sizeof(routes[0]);
    ESP_ERROR_CHECK(httpd_start(&server, &config));
    for (size_t i = 0; i < config.max_uri_handlers; ++i) {
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &routes[i]));
    }
    ESP_LOGI(TAG, "ADMIN_READY url=http://" ADMIN_IP);
}
#endif
