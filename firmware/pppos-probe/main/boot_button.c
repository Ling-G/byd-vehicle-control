#include "sdkconfig.h"

#if CONFIG_QCBY_VEHICLE_STATUS
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "ble_monitor.h"
#include "boot_button.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "local_wifi.h"
#include "nvs.h"

#ifndef CONFIG_QCBY_BOOT_BUTTON_GPIO
#if CONFIG_IDF_TARGET_ESP32S3
#define CONFIG_QCBY_BOOT_BUTTON_GPIO GPIO_NUM_0
#else
#define CONFIG_QCBY_BOOT_BUTTON_GPIO GPIO_NUM_9
#endif
#endif
#define BOOT_BUTTON_GPIO ((gpio_num_t)CONFIG_QCBY_BOOT_BUTTON_GPIO)

typedef enum { BOOT_NONE, BOOT_SHORT, BOOT_LONG } boot_gesture_t;
typedef struct {
    int level;
    int64_t changed_ms, down_ms;
    bool armed, pressed, fired;
} boot_button_t;

static boot_gesture_t boot_sample(boot_button_t *btn, int level, int64_t now_ms)
{
    if (level != btn->level) {
        btn->level = level;
        btn->changed_ms = now_ms;
    }
    int64_t stable = now_ms - btn->changed_ms;
    if (!btn->armed) {
        // Ignore BOOT held during startup or left pressed after flashing.
        if (level && stable >= 200) btn->armed = true;
        return BOOT_NONE;
    }
    if (!level) {
        if (!btn->pressed && stable >= 60) {
            btn->pressed = true;
            btn->fired = false;
            btn->down_ms = btn->changed_ms;
        }
        if (btn->pressed && !btn->fired && now_ms - btn->down_ms >= 3000) {
            btn->fired = true;
            return BOOT_LONG;
        }
    } else if (btn->pressed && stable >= 100) {
        btn->pressed = false;
        if (btn->fired) return BOOT_NONE;
        int64_t held = btn->changed_ms - btn->down_ms;
        if (held >= 3000) return BOOT_LONG;
        // Releasing between 1 and 3 seconds cancels the gesture.
        if (held <= 1000) return BOOT_SHORT;
    }
    return BOOT_NONE;
}

// Stored as one byte. Never change the IDs of existing actions.
typedef enum { BOOT_WIFI = 1, BOOT_STAY = 2, BOOT_UNLOCK = 3, BOOT_LOCK = 4 } boot_action_t;
static const char *const action_names[] = {
    [BOOT_WIFI] = "wifi", [BOOT_STAY] = "stay", [BOOT_UNLOCK] = "unlock", [BOOT_LOCK] = "lock",
};
static SemaphoreHandle_t button_mutex;
static nvs_handle_t button_nvs;
static bool storage_ready;
static boot_action_t tap = BOOT_STAY, hold = BOOT_WIFI;
static boot_button_t button;

static boot_action_t parse_action(const char *name)
{
    if (name) {
        for (int i = BOOT_WIFI; i <= BOOT_LOCK; i++) {
            if (!strcmp(name, action_names[i])) return (boot_action_t)i;
        }
    }
    return 0;
}

static void load_actions(void)
{
    uint8_t saved;
    tap = BOOT_STAY;
    hold = BOOT_WIFI;
    if (!storage_ready || nvs_get_u8(button_nvs, "actions", &saved) != ESP_OK) return;
    unsigned a = saved >> 4, b = saved & 15;
    if (a >= BOOT_WIFI && a <= BOOT_LOCK && b >= BOOT_WIFI && b <= BOOT_LOCK) {
        tap = (boot_action_t)a;
        hold = (boot_action_t)b;
    }
}

void boot_button_get(const char **short_action, const char **long_action)
{
    xSemaphoreTake(button_mutex, portMAX_DELAY);
    *short_action = action_names[tap];
    *long_action = action_names[hold];
    xSemaphoreGive(button_mutex);
}

esp_err_t boot_button_set(const char *short_action, const char *long_action)
{
    boot_action_t a = parse_action(short_action), b = parse_action(long_action);
    if (!a || !b) return ESP_ERR_INVALID_ARG;
    if (!storage_ready) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(button_mutex, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (a != tap || b != hold) {
        err = nvs_set_u8(button_nvs, "actions", (uint8_t)((a << 4) | b));
        if (err == ESP_OK) err = nvs_commit(button_nvs);
        if (err == ESP_OK) {
            tap = a;
            hold = b;
            // A hold spanning a remap must not fire a newly assigned door action.
            button = (boot_button_t){0};
        }
    }
    xSemaphoreGive(button_mutex);
    return err;
}

static void sample_and_dispatch(int level, int64_t now_ms)
{
    xSemaphoreTake(button_mutex, portMAX_DELAY);
    boot_gesture_t gesture = boot_sample(&button, level, now_ms);
    boot_action_t action = gesture == BOOT_SHORT ? tap : hold;
    xSemaphoreGive(button_mutex);

    if (gesture == BOOT_NONE) return;
    const char *source = gesture == BOOT_SHORT ? "BOOT 短按" : "BOOT 长按 3 秒";
    switch (action) {
    case BOOT_WIFI:   local_wifi_toggle_radio(source); break;
    case BOOT_STAY:   ble_monitor_toggle_stay(source); break;
    case BOOT_UNLOCK: ble_monitor_submit_boot(false, source); break;
    case BOOT_LOCK:   ble_monitor_submit_boot(true, source); break;
    }
}

static void boot_button_worker(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(20));
        sample_and_dispatch(gpio_get_level(BOOT_BUTTON_GPIO), esp_timer_get_time() / 1000);
    }
}

void boot_button_start(void)
{
    button_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(button_mutex ? ESP_OK : ESP_ERR_NO_MEM);
    storage_ready = nvs_open("qcby_boot", NVS_READWRITE, &button_nvs) == ESP_OK;
    load_actions();
    gpio_config_t pin_config = {
        .pin_bit_mask = 1ULL << BOOT_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&pin_config));

    ESP_ERROR_CHECK(xTaskCreate(boot_button_worker, "boot_btn", 3072, NULL, 3, NULL) == pdPASS ?
                    ESP_OK : ESP_ERR_NO_MEM);
    ESP_LOGI("boot_btn", "BOOT_BTN_READY chip=%s gpio=%d short=%s long=%s",
             CONFIG_IDF_TARGET, (int)BOOT_BUTTON_GPIO, action_names[tap], action_names[hold]);
}
#endif
