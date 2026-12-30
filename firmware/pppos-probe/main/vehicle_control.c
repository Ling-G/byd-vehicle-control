#include "sdkconfig.h"

#if CONFIG_QCBY_VEHICLE_STATUS
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "ble_monitor.h"
#include "byd_legacy_table.h"
#include "byd_ble_dk.h"
#include "cJSON.h"
#include "esp_timer.h"
#include "event_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "local_admin.h"
#include "vehicle_control.h"
#include "vehicle_status.h"

static TaskHandle_t executor;

#if CONFIG_QCBY_ENABLE_4G_MODEM
#define GATEWAY_BASE_URL CONFIG_QCBY_GATEWAY_URL
#define COMMANDS_URL GATEWAY_BASE_URL "/v1/commands"
#define POLL_INTERVAL_US INT64_C(2000000)
#define COMMAND_DEADLINE_US INT64_C(90000000)

static SemaphoreHandle_t cloud_mutex;
static struct {
    vehicle_command_t command;
    const char *channel;
    bool online, pending;
} handoff;
#endif

typedef struct {
    const char *action;
    const char *label;
    bool unlock;
} control_action_t;

static const control_action_t actions[] = {
    { "unlock", "解锁", true },
    { "lock", "锁车", false },
};

static const control_action_t *find_action(const char *action)
{
    if (!action) return NULL;
    for (size_t i = 0; i < sizeof(actions) / sizeof(actions[0]); ++i) {
        if (strcmp(action, actions[i].action) == 0) return &actions[i];
    }
    return NULL;
}

const char *vehicle_control_action(const char *action)
{
    const control_action_t *entry = find_action(action);
    return entry ? entry->action : NULL;
}

static const char *action_label(const char *action)
{
    const control_action_t *entry = find_action(action);
    return entry ? entry->label : "控车";
}

static bool auto_valid(const vehicle_command_t *command, const char **reason)
{
    const ble_auto_request_t *request = &command->automatic;
    if (!ble_request_has_guard(request)) return true;
    return ble_monitor_can_submit_auto(request, command->action, reason);
}

static void report_result(const vehicle_command_t *command, const char *channel,
                          const char *state, const char *reason)
{
    const char *source = command->automatic.boot ? "BOOT " :
                         command->automatic.presence_session ? "自动" : "手动";
    char level = strcmp(state, "confirmed") == 0 ? 'I' : 'W';
    bool ack_only = !strcmp(state, "acknowledged");
    bool ble_receipt = !strcmp(channel, "ble") && (ack_only || !strcmp(state, "confirmed") || !strcmp(state, "unconfirmed"));
    if (ble_receipt) {
        byd_legacy_progress_t progress;
        byd_legacy_get_progress(&progress);
        bool wanted_unlock = strcmp(command->action, "unlock") == 0;
        bool unlocked = !strcmp(state, "confirmed") ? wanted_unlock : !wanted_unlock;
        const char *detail = ack_only ? "收到回执，门锁未核实" :
                             unlocked ? "门锁核验 · 已解锁" : "门锁核验 · 已锁定";
        if (progress.manual_ack && (!command->automatic.presence_session || command->automatic.boot)) {
            // Keep all three milestones in the same 96-byte persistent record.
            event_log_add_critical("ctrl", ack_only ? 'I' : level,
                                   "%s%s [ble] %s %s 发送%" PRId64 "ms 回执%" PRId64 "ms 总计%" PRId64 "ms",
                                   source, action_label(command->action), ack_only ? "门锁未核实" : detail,
                                   progress.preconn_hit ? "预连" : "新连", progress.sent_ms, progress.ack_ms,
                                   esp_timer_get_time() / 1000 - progress.control_started_us / 1000);
        } else if (ack_only) {
            event_log_add_critical("ctrl", 'I', "%s%s [ble] %s cmd=%02X status=01 %s %" PRId64 "ms",
                                   source, action_label(command->action), detail,
                                   wanted_unlock ? BYD_CMD_UNLOCK : BYD_CMD_LOCK,
                                   progress.preconn_hit ? "预连" : "新连", progress.last_ms);
        } else {
            event_log_add_critical("ctrl", level, "%s%s [ble] %s", source, action_label(command->action), detail);
        }
    } else if (command->automatic.boot && reason && !strcmp(reason, "boot_phone_required")) {
        event_log_add_critical("ctrl", 'W', "BOOT %s未发送，原手机信号已过期或不再靠近", action_label(command->action));
    } else if (strcmp(channel, "ble") == 0) {
        // The executor has already persisted the error details.
        event_log_add("ctrl", level, "%s%s [ble] %s (%s)", source, action_label(command->action), state, reason);
    } else {
        event_log_add_critical("ctrl", level, "%s%s [%s] %s (%s)", source, action_label(command->action),
                               channel[0] ? channel : "-", state, reason && reason[0] ? reason : "-");
    }
    // The BLE executor logs the follow-up only after an unlock receipt.
    if (!ble_receipt && command->automatic.presence_session && command->automatic.auto_unlock_ac &&
        !strcmp(command->action, "unlock")) {
        const char *detail = !strcmp(channel, "cloud") || !strcmp(channel, "cloud_fallback") ? "4G 解锁不联动蓝牙空调" :
                             !strcmp(state, "blocked") ? "车机拒绝解锁" :
                             !strcmp(state, "unknown") ? "未收到解锁回执" : "本次未发送蓝牙解锁指令";
        event_log_add("ctrl", 'W', "%s自动开空调已跳过 · %s", command->automatic.boot ? "BOOT " : "", detail);
    }
    local_admin_control_update(state, reason, false);
}

#if CONFIG_QCBY_ENABLE_4G_MODEM
static bool queue_cloud(const vehicle_command_t *command, const char *channel)
{
    xSemaphoreTake(cloud_mutex, portMAX_DELAY);
    bool queued = handoff.online && !handoff.pending;
    if (queued) {
        handoff.command = *command;
        handoff.channel = channel;
        handoff.pending = true;
    }
    xSemaphoreGive(cloud_mutex);
    if (queued) local_admin_wake_work();
    return queued;
}
#endif

static void route(const vehicle_command_t *command)
{
    if (esp_timer_get_time() >= command->queue_deadline_us) {
        report_result(command, "", "not_sent", "queue_expired");
        return;
    }
    const control_action_t *action = find_action(command->action);
    if (!action) {
        report_result(command, "", "not_sent", "invalid_action");
        return;
    }
    const char *reason = "signal_changed";
    if (!auto_valid(command, &reason)) {
        report_result(command, "", "not_sent", reason);
        return;
    }

    byd_legacy_config_status_t legacy;
    byd_legacy_get_config(&legacy);
    byd_key_family_t family = byd_key_active(&legacy);
    byd_legacy_mode_t mode = byd_key_control_mode(family, legacy.mode);
    const bool attempt_ble = mode != BYD_CLOUD_ONLY && (family == BYD_KEY_DK || legacy.ready);
    const char *channel = "";
    if (attempt_ble) {
        channel = "ble";
        local_admin_control_channel(channel, byd_key_family_name(family));
        local_admin_control_update("ble_running", "", true);
        uint8_t reject_code = 0;
        const ble_auto_request_t *automatic = ble_request_has_guard(&command->automatic) ? &command->automatic : NULL;
        const uint8_t cmd = action->unlock ? BYD_CMD_UNLOCK : BYD_CMD_LOCK;
        bool sequence = automatic && cmd == BYD_CMD_LOCK &&
                        (automatic->power_cmd || automatic->window_cmd || automatic->verify_before_lock);
        byd_ble_result_t result = sequence ?
            byd_ble_auto_lock(family, automatic, &reason, &reject_code) :
            family == BYD_KEY_DK ?
            byd_ble_dk_execute(cmd, automatic, command->action, &reason, &reject_code) :
            byd_legacy_execute(cmd, automatic, command->action, &reason, &reject_code);
        switch (result) {
        case BLE_CTRL_OK:
            // Received commands are never retried or routed to 4G, even if
            // subsequent independent lock reports disagree with the receipt.
            if (!strcmp(reason, "ble_status_confirmed"))
                report_result(command, channel, "confirmed", reason);
            else if (!strcmp(reason, "ble_status_mismatch"))
                report_result(command, channel, "unconfirmed", reason);
            else if (sequence) local_admin_control_update("acknowledged", reason, false);
            else report_result(command, channel, "acknowledged", reason);
            return;
        case BLE_CTRL_TX_NO_ACK:
            report_result(command, channel, "unknown", reason);
            return;
        case BLE_CTRL_REJECTED:
            local_admin_control_rejected(reject_code);
            report_result(command, channel, "blocked", reason);
            return;
        case BLE_CTRL_AUTH_REJECTED:
        case BLE_CTRL_CANCELLED:
            report_result(command, channel, "not_sent", reason);
            return;
        case BLE_CTRL_FAIL_BEFORE_TX:
#if CONFIG_QCBY_ENABLE_4G_MODEM
            if (byd_legacy_may_fallback(mode, result)) break;
#endif
            report_result(command, channel, "not_sent", reason);
            return;
        }
    } else if (mode == BYD_BLE_ONLY) {
        report_result(command, "", "not_sent", "ble_not_ready");
        return;
    }

#if CONFIG_QCBY_ENABLE_4G_MODEM
    const char *cloud_error = local_admin_cloud_error(command->token_revision);
    if (cloud_error) {
        report_result(command, channel, "not_sent", attempt_ble ? reason : cloud_error);
        return;
    }
    if (!attempt_ble && mode == BYD_BLE_FIRST) {
        event_log_add("ctrl", 'I', "老钥匙蓝牙未就绪，准备使用 4G");
    }
    if (attempt_ble && !auto_valid(command, &reason)) {
        report_result(command, channel, "not_sent", reason);
        return;
    }
    const char *next = mode == BYD_CLOUD_ONLY ? "cloud" : "cloud_fallback";
    if (!queue_cloud(command, next)) report_result(command, channel, "not_sent", "device_offline");
#else
    report_result(command, channel, "not_sent", VEHICLE_MODEM_DISABLED_REASON);
#endif
}

static void control_worker(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        vehicle_command_t command;
        while (local_admin_take_control(&command)) route(&command);
    }
}

void vehicle_control_start(void)
{
#if CONFIG_QCBY_ENABLE_4G_MODEM
    cloud_mutex = xSemaphoreCreateMutex();
    configASSERT(cloud_mutex);
#endif
    ESP_ERROR_CHECK(xTaskCreate(control_worker, "vehicle_ctrl", 5120, NULL, 4, &executor) == pdPASS ?
                    ESP_OK : ESP_ERR_NO_MEM);
    vehicle_control_wake();
}

void vehicle_control_wake(void)
{
    if (executor) xTaskNotifyGive(executor);
}

#if CONFIG_QCBY_ENABLE_4G_MODEM
// HTTPS client, token changes and receipt polling remain on the PPP task.
static struct {
    vehicle_command_t command;
    int64_t deadline;
    int64_t next_poll;
    bool active;
    unsigned transport_failures;
    bool reconnect_needed;
    const char *channel;
} tracking;

static void finish(const char *state, const char *reason)
{
    tracking.active = false;
    tracking.transport_failures = 0;
    report_result(&tracking.command, tracking.channel, state, reason);
}

void vehicle_control_set_cloud_online(bool online)
{
    xSemaphoreTake(cloud_mutex, portMAX_DELAY);
    handoff.online = online;
    bool dropped = !online && handoff.pending;
    vehicle_command_t command = handoff.command;
    if (dropped) handoff.pending = false;
    xSemaphoreGive(cloud_mutex);
    if (dropped) report_result(&command, "", "not_sent", "device_offline");
    if (!online && tracking.active) finish("unknown", "device_offline");
}

bool vehicle_control_take_reconnect(void)
{
    bool needed = tracking.reconnect_needed;
    tracking.reconnect_needed = false;
    return needed;
}

void vehicle_control_token_changed(void)
{
    if (tracking.active) finish("unknown", "token_changed");
}

static const char *gateway_reason(const char *value)
{
    static const char *const known[] = {
        "vehicle_status_confirmed", "stationary_not_confirmed", "precheck_rejected",
        "precheck_unavailable", "invalid_report_time", "vehicle_selection_required",
        "vehicle_not_found", "vehicle_busy", "account_not_configured", "unauthorized",
        "target_state_unconfirmed", "gateway_interrupted", "gateway_error",
        "id_used_for_different_action",
    };
    if (value) {
        for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); ++i) {
            if (strcmp(value, known[i]) == 0) return known[i];
        }
    }
    return "gateway_response";
}

static void interpret_response(int status, const char *json, bool submission)
{
    cJSON *response = json ? cJSON_ParseWithLengthOpts(json, strlen(json) + 1, NULL, true) : NULL;
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(response, "id"));
    const char *action = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(response, "action"));
    const char *state = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(response, "state"));
    const char *reason = gateway_reason(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(response,
                                            status >= 400 ? "error" : "reason")));
    if ((status == 200 || status == 202) && id && action && state &&
            strcmp(id, tracking.command.id) == 0 && strcmp(action, tracking.command.action) == 0) {
        if (strcmp(state, "in_progress") == 0) {
            local_admin_control_update("in_progress", "", true);
        } else if (strcmp(state, "confirmed") == 0) {
            if (strcmp(reason, "vehicle_status_confirmed") == 0) finish("confirmed", reason);
            else finish("unconfirmed", "target_state_unconfirmed");
        } else if (strcmp(state, "blocked") == 0) {
            finish("blocked", reason);
        } else if (strcmp(state, "unconfirmed") == 0) {
            finish("unconfirmed", reason);
        } else if (strcmp(state, "unknown") == 0) {
            finish("unknown", reason);
        } else {
            local_admin_control_update("checking", "", true);
        }
    } else if (submission && (status == 400 || status == 401 || status == 403 ||
                              status == 404 || status == 409 || status == 413 || status == 415)) {
        if (status == 401) local_admin_result("auth_rejected");
        finish("not_sent", status == 401 || status == 403 ? "gateway_auth_rejected" : reason);
    } else if (!submission && (status == 401 || status == 403)) {
        if (status == 401) local_admin_result("auth_rejected");
        finish("unknown", "lookup_unauthorized");
    } else {
        // If the receipt was lost, query the original ID instead of submitting again.
        local_admin_control_update("checking", "", true);
    }
    cJSON_Delete(response);
}

bool vehicle_control_service(esp_netif_t *ppp)
{
    int64_t now = esp_timer_get_time();
    const char *reply;
    if (!tracking.active) {
        xSemaphoreTake(cloud_mutex, portMAX_DELAY);
        bool pending = handoff.pending;
        tracking.command = handoff.command;
        tracking.channel = handoff.channel;
        handoff.pending = false;
        xSemaphoreGive(cloud_mutex);
        if (!pending) return false;

        byd_legacy_config_status_t legacy;
        byd_legacy_get_config(&legacy);
        const char *cancel_reason = local_admin_cloud_error(tracking.command.token_revision);
        if (now >= tracking.command.queue_deadline_us) cancel_reason = "queue_expired";
        byd_legacy_mode_t expected_mode = strcmp(tracking.channel, "cloud") == 0 ? BYD_CLOUD_ONLY : BYD_BLE_FIRST;
        byd_key_family_t family = byd_key_active(&legacy);
        if (byd_key_control_mode(family, legacy.mode) != expected_mode) {
            cancel_reason = "mode_changed";
        }
        if (cancel_reason || !auto_valid(&tracking.command, &cancel_reason)) {
            report_result(&tracking.command, "", "not_sent", cancel_reason);
            return false;
        }
        local_admin_control_channel(tracking.channel, "");
        local_admin_control_update("submitting", "", true);
        if (strcmp(tracking.channel, "cloud_fallback") == 0) {
            event_log_add_critical("ctrl", 'I', "%s蓝牙未发送，转 4G 执行%s",
                                   family == BYD_KEY_DK ? "新钥匙" : "老钥匙", action_label(tracking.command.action));
        }
        tracking.active = true;
        tracking.transport_failures = 0;
        tracking.deadline = now + COMMAND_DEADLINE_US;
        const char *src = tracking.command.automatic.boot ? "BOOT " :
                          (tracking.command.source && strcmp(tracking.command.source, "auto") == 0) ? "自动" : "手动";
        const char *act = strcmp(tracking.command.action, "unlock") == 0 ? "解锁" : "锁车";
        event_log_add("ctrl", 'I', "提交%s%s指令 (id=%.8s)", src, act, tracking.command.id);
        char payload[90];
        snprintf(payload, sizeof(payload), "{\"id\":\"%s\",\"action\":\"%s\"}",
                 tracking.command.id, tracking.command.action);
        int64_t submit_t0 = esp_timer_get_time();
        if (!auto_valid(&tracking.command, &cancel_reason)) {
            finish("not_sent", cancel_reason);
            return false;
        }
        int status = vehicle_gateway_request(ppp, COMMANDS_URL, payload, 12000, &tracking.command, &reply);
        int64_t submit_ms = (esp_timer_get_time() - submit_t0) / 1000;
        if (status == GATEWAY_SUBMIT_CANCELLED) {
            finish("not_sent", vehicle_gateway_last_error());
            return false;
        }
        if (status >= 200 && status < 300) {
            event_log_add("ctrl", 'I', "网关响应%s%s (HTTP %d, %" PRId64 "ms)", src, act, status, submit_ms);
        } else if (status == 0) {
            tracking.transport_failures++;
            event_log_add_critical("ctrl", 'E', "提交%s%s 4G 失败 (%s, %" PRId64 "ms)",
                                   src, act, vehicle_gateway_last_error(), submit_ms);
        } else {
            event_log_add_critical("ctrl", 'W', "网关拒绝%s%s (HTTP %d, %" PRId64 "ms)",
                                   src, act, status, submit_ms);
        }
        interpret_response(status, reply, true);
        tracking.next_poll = esp_timer_get_time() + POLL_INTERVAL_US;
        return tracking.active;
    }
    if (now >= tracking.deadline) {
        finish("unknown", "result_timeout");
        return false;
    }
    if (now >= tracking.next_poll) {
        char url[sizeof(COMMANDS_URL) + sizeof(tracking.command.id)];
        snprintf(url, sizeof(url), "%s/%s", COMMANDS_URL, tracking.command.id);
        int64_t poll_t0 = esp_timer_get_time();
        int status = vehicle_gateway_request(ppp, url, NULL, 8000, NULL, &reply);
        int64_t poll_ms = (esp_timer_get_time() - poll_t0) / 1000;
        if (status == 0) {
            tracking.transport_failures++;
            if (tracking.transport_failures == 1) {
                event_log_add_critical("ctrl", 'W', "查控车结果 4G 失败 (%s, %" PRId64 "ms)",
                                       vehicle_gateway_last_error(), poll_ms);
            }
            if (tracking.transport_failures >= 3) {
                tracking.reconnect_needed = true;
                finish("unknown", "device_offline");
                return false;
            }
        } else {
            tracking.transport_failures = 0;
        }
        interpret_response(status, reply, false);
        tracking.next_poll = esp_timer_get_time() + POLL_INTERVAL_US;
    }
    return tracking.active;
}
#endif
#endif
