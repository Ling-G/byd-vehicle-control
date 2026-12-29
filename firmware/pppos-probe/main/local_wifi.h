#pragma once

#include <stdbool.h>
#include "esp_netif.h"

#define ADMIN_IP "192.168.4.1"
#define LAN_ACCESS_CODE_LENGTH 16

typedef struct {
    char ssid[33];
    char password[65];
} local_wifi_settings_t;

typedef struct {
    const char *connection;
    char ssid[33];
    esp_netif_ip_info_t station;
    bool saved;
    bool radio_on;
    bool auto_on_power_up;
    unsigned reason;
} local_wifi_status_t;

void local_wifi_start(void);
void local_wifi_status(local_wifi_status_t *status);
void local_wifi_apply(const local_wifi_settings_t *settings);
esp_err_t local_wifi_apply_usb(const local_wifi_settings_t *settings);
void local_wifi_expire_usb(void);
esp_err_t local_wifi_request_scan(void);
bool local_wifi_valid(const local_wifi_settings_t *settings);
const char *local_wifi_lan_code(void);
const char *local_wifi_ap_ssid(void);
const char *local_wifi_ap_password(void);
esp_err_t local_wifi_set_auto_on_power_up(bool enabled);
void local_wifi_set_radio(bool enabled, const char *source);
bool local_wifi_toggle_radio(const char *source);
