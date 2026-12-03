/*
 * reTerminal E1001 / E1002 の基板まわり（Sticky は board_sticky.c）
 *
 * 次のコードと資料を元にしている:
 *   - Muse SDK esp32/main/reterminal_battery.c（電池の ADC、分圧、電圧と残量の対応表）
 *     Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0
 *   - Muse SDK esp32/main/reterminal_sht4x.c（E100x の SHT4x は SDA GPIO19、SCL GPIO20）
 *   - Seeed の wiki（reterminal_e10xx_with_esphome、_advanced、_rtc_sd_microphone）: ボタン、マイク、ブザー、LED
 * 変更: Muse から切り離し、board.h の形にした。ボタンの割り当てとマイクは実機で未確認（2026-12-01）。
 *
 * Sticky との違い: タッチなし、電池ゲージなし（電圧から残量を見積もる）、電源保持のラッチなし（電源を切る機能はない）、
 * USB 給電を知るピンが分からない（常に電池とみなす）。
 */
#include "board.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_pdm.h"
#include "driver/ledc.h"
#include "driver/rtc_io.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_sleep.h"
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "board";

#if BOARD_PANEL == BOARD_PANEL_SPECTRA6
const char *const BOARD_CAPS[] = {"epd-color6", "jpeg", "rgb565", "sht4x", "battery-adc", "mic", NULL};
#else
const char *const BOARD_CAPS[] = {"epd-gray2", "jpeg", "rgb565", "sht4x", "battery-adc", "mic", NULL};
#endif

// Seeed の wiki。緑が GPIO3、白が GPIO4 と GPIO5（どちらが左右かは文書で食い違うので、E1002 の実機で確かめた）
#define PIN_BTN_AI      GPIO_NUM_3   // 緑（2026-12-01 に E1002 の実機で確かめた）
#define PIN_BTN_UP      GPIO_NUM_5   // 左の白
#define PIN_BTN_DOWN    GPIO_NUM_4   // 右の白
#define PIN_SENSOR_SDA  GPIO_NUM_19
#define PIN_SENSOR_SCL  GPIO_NUM_20
#define PIN_BAT_EN      GPIO_NUM_21  // 電池の分圧を有効にする
#define PIN_MIC_PWR     GPIO_NUM_38
#define PIN_MIC_DATA    GPIO_NUM_41
#define PIN_MIC_CLK     GPIO_NUM_42
#define PIN_LED         GPIO_NUM_6   // Low で点く
#define PIN_BUZZER      GPIO_NUM_45
#define PIN_SD_PWR      GPIO_NUM_16

#define SHT4X_ADDR 0x44
#define SHT4X_CMD_MEASURE_HPM 0xFD
#define SHT4X_MEASURE_MS 10

static i2c_master_bus_handle_t s_sensor_bus;
static i2c_master_dev_handle_t s_sht;
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;

static esp_err_t sht_connect(void)
{
    if (s_sht) return ESP_OK;
    ESP_RETURN_ON_ERROR(i2c_master_probe(s_sensor_bus, SHT4X_ADDR, 100), TAG, "SHT4x probe");
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SHT4X_ADDR,
        .scl_speed_hz = 100000,
    };
    return i2c_master_bus_add_device(s_sensor_bus, &cfg, &s_sht);
}

/** 電池の電圧を読む ADC（GPIO1、ADC1 チャンネル0、12dB、2:1 の分圧。Muse と同じ） */
static void battery_init(void)
{
    gpio_set_level(PIN_BAT_EN, 1);
    const adc_oneshot_unit_init_cfg_t unit = {.unit_id = ADC_UNIT_1};
    if (adc_oneshot_new_unit(&unit, &s_adc) != ESP_OK) {
        s_adc = NULL;
        return;
    }
    const adc_oneshot_chan_cfg_t chan = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
    const adc_cali_curve_fitting_config_t cali = {
        .unit_id = ADC_UNIT_1,
        .chan = ADC_CHANNEL_0,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_oneshot_config_channel(s_adc, ADC_CHANNEL_0, &chan) != ESP_OK ||
        adc_cali_create_scheme_curve_fitting(&cali, &s_cali) != ESP_OK) {
        ESP_LOGW(TAG, "battery ADC unavailable");
        adc_oneshot_del_unit(s_adc);
        s_adc = NULL;
        s_cali = NULL;
    }
}

esp_err_t board_init(void)
{
    esp_err_t isr = gpio_install_isr_service(0);
    if (isr != ESP_OK && isr != ESP_ERR_INVALID_STATE) ESP_LOGW(TAG, "GPIO ISR service: %s", esp_err_to_name(isr));

    const gpio_config_t outputs = {
        .pin_bit_mask = BIT64(PIN_BAT_EN) | BIT64(PIN_MIC_PWR) | BIT64(PIN_LED) | BIT64(PIN_BUZZER) | BIT64(PIN_SD_PWR),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&outputs), TAG, "output GPIOs");
    gpio_set_level(PIN_MIC_PWR, 0); // マイクは録音するときだけ
    gpio_set_level(PIN_LED, 1);     // 消す
    gpio_set_level(PIN_BUZZER, 0);
    gpio_set_level(PIN_SD_PWR, 0);  // SD は使わない

    const gpio_config_t buttons = {
        .pin_bit_mask = BIT64(PIN_BTN_AI) | BIT64(PIN_BTN_UP) | BIT64(PIN_BTN_DOWN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE, // Muse の button.c と同じ
    };
    ESP_RETURN_ON_ERROR(gpio_config(&buttons), TAG, "buttons");

    const i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_NUM_1,
        .sda_io_num = PIN_SENSOR_SDA,
        .scl_io_num = PIN_SENSOR_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&cfg, &s_sensor_bus), TAG, "sensor I2C");
    if (sht_connect() != ESP_OK) ESP_LOGW(TAG, "SHT4x not responding; retrying later");
    battery_init();
    return ESP_OK;
}

board_wake_t board_wake_cause(void)
{
    uint32_t causes = esp_sleep_get_wakeup_causes();
    if (causes & BIT(ESP_SLEEP_WAKEUP_EXT1)) return BOARD_WAKE_BUTTON;
    if (causes & BIT(ESP_SLEEP_WAKEUP_TIMER)) return BOARD_WAKE_TIMER;
    return BOARD_WAKE_POWER_ON;
}

bool board_usb_powered(void)
{
    return false; // 知るピンが分からない。電池で動いているとみなす（眠る）
}

// 電圧と残量（Seeed の ESPHome の例の calibrate_linear。Muse と同じ）
static const struct {
    int mv, pct;
} CURVE[] = {
    {4150, 100}, {3960, 90}, {3910, 80}, {3850, 70}, {3800, 60}, {3750, 50},
    {3680, 40},  {3580, 30}, {3490, 20}, {3410, 10}, {3300, 5},  {3270, 0},
};

static int pct_for_mv(int mv)
{
    if (mv >= CURVE[0].mv) return 100;
    for (size_t i = 1; i < sizeof(CURVE) / sizeof(CURVE[0]); i++) {
        if (mv >= CURVE[i].mv) {
            return CURVE[i].pct + (CURVE[i - 1].pct - CURVE[i].pct) * (mv - CURVE[i].mv) / (CURVE[i - 1].mv - CURVE[i].mv);
        }
    }
    return 0;
}

void board_read_power(board_power_t *out)
{
    *out = (board_power_t){0};
    if (!s_adc || !s_cali) return;
    int sum = 0;
    for (int i = 0; i < 8; i++) {
        int raw;
        if (adc_oneshot_read(s_adc, ADC_CHANNEL_0, &raw) != ESP_OK) return;
        sum += raw;
    }
    int pin_mv;
    if (adc_cali_raw_to_voltage(s_cali, sum / 8, &pin_mv) != ESP_OK) return;
    int mv = pin_mv * 2;
    if (mv < 2500) return; // 電池がない、または読めていない
    out->ok = true;
    out->mv = mv;
    out->pct = pct_for_mv(mv);
}

unsigned board_buttons(void)
{
    return (gpio_get_level(PIN_BTN_AI) ? 0 : BOARD_BTN_AI) | (gpio_get_level(PIN_BTN_UP) ? 0 : BOARD_BTN_UP) |
           (gpio_get_level(PIN_BTN_DOWN) ? 0 : BOARD_BTN_DOWN);
}

bool board_touch_read(int16_t *x, int16_t *y)
{
    (void)x;
    (void)y;
    return false;
}

static uint8_t sht4x_crc(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
    return crc;
}

esp_err_t board_sht40_read(float *temp_c, float *rh)
{
    ESP_RETURN_ON_ERROR(sht_connect(), TAG, "SHT4x");
    uint8_t cmd = SHT4X_CMD_MEASURE_HPM, raw[6];
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_sht, &cmd, 1, 100), TAG, "SHT4x measure");
    vTaskDelay(pdMS_TO_TICKS(SHT4X_MEASURE_MS) + 1);
    ESP_RETURN_ON_ERROR(i2c_master_receive(s_sht, raw, sizeof(raw), 100), TAG, "SHT4x read");
    if (sht4x_crc(raw, 2) != raw[2] || sht4x_crc(raw + 3, 2) != raw[5]) return ESP_ERR_INVALID_CRC;
    *temp_c = -45.0f + 175.0f * (float)((raw[0] << 8) | raw[1]) / 65535.0f;
    float h = -6.0f + 125.0f * (float)((raw[3] << 8) | raw[4]) / 65535.0f;
    *rh = h < 0 ? 0 : h > 100 ? 100 : h;
    return ESP_OK;
}

esp_err_t board_power_off(void)
{
    return ESP_ERR_NOT_SUPPORTED; // 電源スイッチで切る
}

void board_mac(char out[18])
{
    uint8_t m[6] = {0};
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

void board_deep_sleep(uint32_t seconds)
{
    for (int i = 0; i < 100 && board_buttons(); i++) vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_BAT_EN, 0); // 分圧に電流を流さない
    esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
    const gpio_num_t wake[] = {PIN_BTN_AI, PIN_BTN_UP, PIN_BTN_DOWN};
    uint64_t mask = 0;
    for (size_t i = 0; i < sizeof(wake) / sizeof(wake[0]); i++) {
        rtc_gpio_pullup_en(wake[i]); // 眠っている間もボタンを High に保つ
        rtc_gpio_pulldown_dis(wake[i]);
        mask |= BIT64(wake[i]);
    }
    ESP_ERROR_CHECK(esp_sleep_enable_ext1_wakeup_io(mask, ESP_EXT1_WAKEUP_ANY_LOW));
    ESP_LOGI(TAG, "deep sleep for %lu s", (unsigned long)seconds);
    esp_deep_sleep_start();
}

// ---- PDM マイク（Seeed の wiki: 電源 GPIO38、CLK GPIO42、DATA GPIO41） ----

static i2s_chan_handle_t s_mic;
static bool s_mic_on;

esp_err_t board_mic_start(void)
{
    if (s_mic_on) return ESP_OK;
    if (!s_mic) {
        i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
        ESP_RETURN_ON_ERROR(i2s_new_channel(&chan, NULL, &s_mic), TAG, "PDM channel");
        const i2s_pdm_rx_config_t pdm = {
            .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(BOARD_MIC_RATE),
            .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
            .gpio_cfg = {.clk = PIN_MIC_CLK, .din = PIN_MIC_DATA},
        };
        ESP_RETURN_ON_ERROR(i2s_channel_init_pdm_rx_mode(s_mic, &pdm), TAG, "PDM init");
    }
    gpio_set_level(PIN_MIC_PWR, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    esp_err_t err = i2s_channel_enable(s_mic);
    if (err != ESP_OK) {
        gpio_set_level(PIN_MIC_PWR, 0);
        return err;
    }
    s_mic_on = true;
    return ESP_OK;
}

size_t board_mic_read(int16_t *mono, size_t frames, int timeout_ms)
{
    if (!s_mic_on) return 0;
    size_t bytes = 0;
    if (i2s_channel_read(s_mic, mono, frames * sizeof(*mono), &bytes, timeout_ms) != ESP_OK) return 0;
    return bytes / sizeof(*mono);
}

void board_mic_stop(void)
{
    if (!s_mic_on) return;
    i2s_channel_disable(s_mic);
    gpio_set_level(PIN_MIC_PWR, 0);
    s_mic_on = false;
}

void board_led(bool on)
{
    gpio_set_level(PIN_LED, on ? 0 : 1);
}

/** 圧電ブザー（音の高さは PWM の周波数で決まる）。鳴らす間だけ LEDC につなぎ、終わったら Low の GPIO に戻す */
void board_beep(int hz, int ms)
{
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = (uint32_t)hz,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t ch = {
        .gpio_num = PIN_BUZZER,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 512, // 50%
    };
    if (ledc_timer_config(&timer) != ESP_OK || ledc_channel_config(&ch) != ESP_OK) return;
    vTaskDelay(pdMS_TO_TICKS(ms));
    ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    gpio_reset_pin(PIN_BUZZER);
    gpio_set_direction(PIN_BUZZER, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_BUZZER, 0);
}
