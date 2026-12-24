#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32S3 && CONFIG_QCBY_VEHICLE_STATUS
#include "s3_indicators.h"
#include "ble_monitor.h"
#include "driver/ledc.h"
#include "driver/rmt_tx.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "soc/gpio_sig_map.h"
#include "soc/soc_caps.h"
#include "soc/uart_pins.h"

#if CONFIG_QCBY_S3_RGB_GPIO38
#define RGB_PIN 38
#else
#define RGB_PIN 48
#endif

static rmt_channel_handle_t rgb;
static rmt_encoder_handle_t encoder;
static int shown = -1; // Explicitly clear any color retained across a warm reboot.
static int64_t rgb_next_us;
static bool pwm_ready, tx_needs_separator;
static uint8_t tx_level;
static int64_t quiet_until_us;

#define UART_QUIET_US 5000000

void s3_indicators_init(void)
{
    // Keep the normal idle level for the flasher's post-reset handshake.
    quiet_until_us = esp_timer_get_time() + UART_QUIET_US;
    // UART0 owns GPIO43. Set up the PWM generator without routing it to a pin
    // until the console confirms that UART0 is available and idle.
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_0,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .freq_hz = 500,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err == ESP_OK) err = ledc_bind_channel_timer(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, LEDC_TIMER_0);
    pwm_ready = err == ESP_OK;
    if (!pwm_ready) ESP_LOGW("s3_led", "TX PWM unavailable: %s", esp_err_to_name(err));
    const rmt_tx_channel_config_t channel = {
        .gpio_num = RGB_PIN,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10000000,
        .mem_block_symbols = SOC_RMT_MEM_WORDS_PER_CHANNEL,
        .trans_queue_depth = 1,
    };
    const rmt_bytes_encoder_config_t bytes = {
        .bit0 = {.level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9},
        .bit1 = {.level0 = 1, .duration0 = 8, .level1 = 0, .duration1 = 4},
        .flags.msb_first = 1,
    };
    err = rmt_new_tx_channel(&channel, &rgb);
    if (err == ESP_OK) err = rmt_new_bytes_encoder(&bytes, &encoder);
    if (err == ESP_OK) err = rmt_enable(rgb);
    if (err != ESP_OK) {
        if (encoder) rmt_del_encoder(encoder);
        if (rgb) rmt_del_channel(rgb);
        encoder = NULL;
        rgb = NULL;
        ESP_LOGW("s3_led", "RGB unavailable on GPIO%d: %s", RGB_PIN, esp_err_to_name(err));
    }
}

static void show_stay(uint8_t level, int64_t now)
{
    if (!rgb || shown == level || now < rgb_next_us) return;
    // Keep the in-flight GRB buffer intact until the next frame is queued.
    // 100% is the previous amber. Keep both color channels on at low levels.
    static uint8_t colors[2][3];
    static unsigned next;
    uint8_t *grb = colors[next];
    grb[0] = (8 * level + 50) / 100;
    grb[1] = (24 * level + 50) / 100;
    if (level && grb[0] < 1) grb[0] = 1;
    if (level && grb[1] < 2) grb[1] = 2;
    const rmt_transmit_config_t config = {.flags.queue_nonblocking = 1};
    esp_err_t err = rmt_transmit(rgb, encoder, grb, sizeof(colors[0]), &config);
    if (err == ESP_OK) {
        shown = level;
        next ^= 1;
    }
    // Leave the line low for the reset interval. Back off if the channel is busy.
    rgb_next_us = now + (err == ESP_OK ? 1000 : 1000000);
}

static void release_tx(void)
{
    if (!tx_level) return;
    // Both routes use the S3 GPIO matrix. Only the console task switches TX.
    esp_rom_gpio_connect_out_signal(U0TXD_GPIO_NUM, U0TXD_OUT_IDX, false, false);
    tx_level = 0;
    tx_needs_separator = true;
}

void s3_indicators_serial_activity(void)
{
    quiet_until_us = esp_timer_get_time() + UART_QUIET_US;
    release_tx();
}

bool s3_indicators_prepare_uart_reply(void)
{
    s3_indicators_serial_activity();
    if (tx_needs_separator) {
        // PWM may look like data or BREAK. Allow >2 character times of
        // normal idle, then separate any bridge framing bytes from QCBY_RESP.
        esp_rom_delay_us(200);
        if (uart_write_bytes(UART_NUM_0, "\n", 1) != 1) return false;
        tx_needs_separator = false;
    }
    return true;
}

void s3_indicators_poll(bool uart_ready, bool serial_busy)
{
    int64_t now = esp_timer_get_time();
    if (serial_busy) s3_indicators_serial_activity();

    bool wifi, stay;
    uint8_t tx, amber;
    if (!ble_monitor_read_indicators(&wifi, &stay, &tx, &amber)) return;
    show_stay(stay ? amber : 0, now);
    if (!wifi || !tx || !pwm_ready || !uart_ready || now < quiet_until_us) {
        release_tx();
        return;
    }
    if (tx_level == tx || uart_wait_tx_done(UART_NUM_0, 0) != ESP_OK) return;
    // Active-low TX LED. 100% is a steady low, 0% leaves normal UART idle.
    uint32_t duty = ((100 - tx) * (1u << LEDC_TIMER_10_BIT) + 50) / 100;
    if (ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty) != ESP_OK ||
        ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0) != ESP_OK) {
        release_tx();
        return;
    }
    if (!tx_level) {
        esp_rom_gpio_pad_select_gpio(U0TXD_GPIO_NUM);
        esp_rom_gpio_connect_out_signal(U0TXD_GPIO_NUM, LEDC_LS_SIG_OUT0_IDX, false, false);
    }
    tx_level = tx;
}
#endif
