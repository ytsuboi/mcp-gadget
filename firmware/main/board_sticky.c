/*
 * reTerminal Sticky の基板まわり（E1001 / E1002 は board_e100x.c）
 *
 * 次のコードを元にしている（Apache-2.0）:
 *   - Muse SDK esp32/components/muse/boards/board_reterminal_sticky.c
 *     Copyright (c) 2026 limengdu. SPDX-License-Identifier: Apache-2.0
 *     （GPIO の初期化、GT911 の起動手順、BQ27220 の読み方）
 *   - Muse SDK esp32/main/reterminal_sht4x.c
 *     Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0
 *     （SHT4x のコマンド、CRC、換算式）
 *   - 電源を切る手順（power_off）も board_reterminal_sticky.c から
 *   - PDM マイク（mic_init、mic_power、mic_read）も board_reterminal_sticky.c から
 * 変更: Muse の基板インターフェースから切り離し、ディープスリープの起床設定を足した。
 */
#include "board.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_pdm.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "board";

const char *const BOARD_CAPS[] = {"epd-gray2", "jpeg", "rgb565", "sht4x", "bq27220", "touch", "mic", NULL};

// 回路図（2026-06-05 Rev01）
#define PIN_BTN_AI      GPIO_NUM_4   // PWR_BUTTON。R9 10k で VDD_3V3 にプルアップ、押すと Low
#define PIN_BTN_UP      GPIO_NUM_5   // BUTTON_UP。R60 10k プルアップ
#define PIN_BTN_DOWN    GPIO_NUM_6   // BUTTON_DOWN。R62 10k プルアップ
#define PIN_USB_DETECT  GPIO_NUM_9   // PWR_IN_VOLT。VIN_5V を 5.1k/5.1k で分圧、給電中に High
#define PIN_CHARGE_STAT GPIO_NUM_40  // CHARGE_STATE（BQ25616）
#define PIN_SENSOR_SDA  GPIO_NUM_1   // BQ27220 0x55、SHT40 0x44、PCF8563 0x51、LSM6DS3 0x6A
#define PIN_SENSOR_SCL  GPIO_NUM_0
#define PIN_TOUCH_SDA   GPIO_NUM_3
#define PIN_TOUCH_SCL   GPIO_NUM_2
#define PIN_TOUCH_INT   GPIO_NUM_21
#define PIN_TOUCH_RST   GPIO_NUM_41
#define PIN_TOUCH_PWR   GPIO_NUM_42  // TP_PWR_EN、High で給電
#define PIN_SD_CS       GPIO_NUM_8
#define PIN_SD_PWR      GPIO_NUM_10
#define PIN_MIC_PWR     GPIO_NUM_38
#define PIN_CHARGE_EN   GPIO_NUM_39  // EN_BAT_CHGn。FreeInk の holdPowerRails() が Low にして保持する

#define GAUGE_ADDR 0x55
#define SHT4X_ADDR 0x44
#define SHT4X_CMD_MEASURE_HPM 0xFD
#define SHT4X_MEASURE_MS 10

static i2c_master_bus_handle_t s_sensor_bus, s_touch_bus;
static i2c_master_dev_handle_t s_gauge, s_sht;
static esp_lcd_touch_handle_t s_touch;

static esp_err_t gauge_connect(void)
{
    if (s_gauge) return ESP_OK;
    ESP_RETURN_ON_ERROR(i2c_master_probe(s_sensor_bus, GAUGE_ADDR, 100), TAG, "BQ27220 probe");
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = GAUGE_ADDR,
        .scl_speed_hz = 100000,
    };
    return i2c_master_bus_add_device(s_sensor_bus, &cfg, &s_gauge);
}

static esp_err_t sht_connect(void)
{
    if (s_sht) return ESP_OK;
    ESP_RETURN_ON_ERROR(i2c_master_probe(s_sensor_bus, SHT4X_ADDR, 100), TAG, "SHT40 probe");
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SHT4X_ADDR,
        .scl_speed_hz = 100000,
    };
    return i2c_master_bus_add_device(s_sensor_bus, &cfg, &s_sht);
}

static esp_err_t touch_start(void)
{
    gpio_set_level(PIN_TOUCH_PWR, 1);
    const gpio_config_t control = {
        .pin_bit_mask = BIT64(PIN_TOUCH_INT) | BIT64(PIN_TOUCH_RST),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&control), TAG, "touch control");
    // INT を Low にしてリセットを解くと GT911 は 0x5D を使う（Muse と同じ手順）
    gpio_set_level(PIN_TOUCH_INT, 0);
    gpio_set_level(PIN_TOUCH_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_TOUCH_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(250));
    ESP_RETURN_ON_ERROR(gpio_set_direction(PIN_TOUCH_INT, GPIO_MODE_INPUT), TAG, "touch INT");
    const i2c_master_bus_config_t bus = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_TOUCH_SDA,
        .scl_io_num = PIN_TOUCH_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus, &s_touch_bus), TAG, "touch I2C");
    uint8_t addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS;
    if (i2c_master_probe(s_touch_bus, addr, 100) != ESP_OK) addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP;
    ESP_RETURN_ON_ERROR(i2c_master_probe(s_touch_bus, addr, 100), TAG, "GT911 probe");
    esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
    io_cfg.dev_addr = addr;
    esp_lcd_panel_io_handle_t io;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(s_touch_bus, &io_cfg, &io), TAG, "GT911 I2C");
    esp_lcd_touch_io_gt911_config_t gt = {.dev_addr = addr};
    const esp_lcd_touch_config_t tp = {
        .x_max = BOARD_SCREEN_W,
        .y_max = BOARD_SCREEN_H,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = GPIO_NUM_NC,
        .levels = {.reset = 0, .interrupt = 0},
        .driver_data = &gt,
    };
    return esp_lcd_touch_new_i2c_gt911(io, &tp, &s_touch);
}

esp_err_t board_init(void)
{
    // FreeInk はパネルの BUSY の割り込みに GPIO の ISR サービスを使う。先に用意しておく
    esp_err_t isr = gpio_install_isr_service(0);
    if (isr != ESP_OK && isr != ESP_ERR_INVALID_STATE) ESP_LOGW(TAG, "GPIO ISR service: %s", esp_err_to_name(isr));

    const gpio_config_t outputs = {
        .pin_bit_mask = BIT64(PIN_SD_CS) | BIT64(PIN_SD_PWR) | BIT64(PIN_MIC_PWR) | BIT64(PIN_TOUCH_PWR),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&outputs), TAG, "output GPIOs");
    gpio_set_level(PIN_SD_CS, 1);
    gpio_set_level(PIN_SD_PWR, 1);
    gpio_set_level(PIN_MIC_PWR, 0);   // マイクは録音するときだけ入れる（board_mic_start）
    gpio_set_level(PIN_TOUCH_PWR, 1);

    // ボタンは基板に 10k のプルアップがある（回路図 R9 / R60 / R62）。内部プルアップは付けない
    const gpio_config_t inputs = {
        .pin_bit_mask = BIT64(PIN_BTN_AI) | BIT64(PIN_BTN_UP) | BIT64(PIN_BTN_DOWN) | BIT64(PIN_USB_DETECT) |
                        BIT64(PIN_CHARGE_STAT),
        .mode = GPIO_MODE_INPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&inputs), TAG, "input GPIOs");

    const i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_NUM_1,
        .sda_io_num = PIN_SENSOR_SDA,
        .scl_io_num = PIN_SENSOR_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&cfg, &s_sensor_bus), TAG, "sensor I2C");
    if (gauge_connect() != ESP_OK) ESP_LOGW(TAG, "BQ27220 not responding; retrying later");
    if (sht_connect() != ESP_OK) ESP_LOGW(TAG, "SHT40 not responding; retrying later");
    if (touch_start() != ESP_OK) ESP_LOGW(TAG, "GT911 unavailable; buttons still work");
    return ESP_OK;
}

board_wake_t board_wake_cause(void)
{
    uint32_t causes = esp_sleep_get_wakeup_causes();
    if (causes & BIT(ESP_SLEEP_WAKEUP_EXT1)) return BOARD_WAKE_BUTTON;
    if (causes & BIT(ESP_SLEEP_WAKEUP_EXT0)) return BOARD_WAKE_USB;
    if (causes & BIT(ESP_SLEEP_WAKEUP_TIMER)) return BOARD_WAKE_TIMER;
    return BOARD_WAKE_POWER_ON;
}

bool board_usb_powered(void)
{
    return gpio_get_level(PIN_USB_DETECT);
}

static esp_err_t gauge_read(uint8_t reg, uint16_t *value)
{
    uint8_t data[2];
    ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(s_gauge, &reg, 1, data, sizeof(data), 100), TAG, "BQ27220 0x%02x", reg);
    *value = (uint16_t)data[0] | (uint16_t)data[1] << 8;
    return ESP_OK;
}

void board_read_power(board_power_t *out)
{
    *out = (board_power_t){.usb = board_usb_powered()};
    if (!s_gauge && gauge_connect() != ESP_OK) return;
    uint16_t mv, soc, current;
    // 0x08 電圧（mV）、0x2C 残量（%）、0x0C 平均電流（mA、符号付き。正なら充電中）
    if (gauge_read(0x08, &mv) != ESP_OK || gauge_read(0x2c, &soc) != ESP_OK || gauge_read(0x0c, &current) != ESP_OK) return;
    if (mv < 2500 || mv > 5000 || soc > 100) return;
    out->ok = true;
    out->mv = mv;
    out->pct = soc;
    out->charging = out->usb && (int16_t)current > 0;
}

unsigned board_buttons(void)
{
    return (gpio_get_level(PIN_BTN_AI) ? 0 : BOARD_BTN_AI) | (gpio_get_level(PIN_BTN_UP) ? 0 : BOARD_BTN_UP) |
           (gpio_get_level(PIN_BTN_DOWN) ? 0 : BOARD_BTN_DOWN);
}

bool board_touch_read(int16_t *x, int16_t *y)
{
    esp_lcd_touch_point_data_t point;
    uint8_t count = 0;
    if (!s_touch || esp_lcd_touch_read_data(s_touch) != ESP_OK ||
        esp_lcd_touch_get_data(s_touch, &point, &count, 1) != ESP_OK || !count) {
        return false;
    }
    *x = point.x < BOARD_SCREEN_W ? point.x : BOARD_SCREEN_W - 1;
    // GT911 は下から行を数える（Muse の sticky_touch_y）
    *y = point.y < BOARD_SCREEN_H ? BOARD_SCREEN_H - 1 - point.y : 0;
    return true;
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
    ESP_RETURN_ON_ERROR(sht_connect(), TAG, "SHT40");
    uint8_t cmd = SHT4X_CMD_MEASURE_HPM, raw[6];
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_sht, &cmd, 1, 100), TAG, "SHT40 measure");
    // FreeRTOS の1刻みは 10ms なので、1刻み足して確実に測定時間（高精度で約8.3ms）以上待つ
    vTaskDelay(pdMS_TO_TICKS(SHT4X_MEASURE_MS) + 1);
    ESP_RETURN_ON_ERROR(i2c_master_receive(s_sht, raw, sizeof(raw), 100), TAG, "SHT40 read");
    if (sht4x_crc(raw, 2) != raw[2] || sht4x_crc(raw + 3, 2) != raw[5]) return ESP_ERR_INVALID_CRC;
    *temp_c = -45.0f + 175.0f * (float)((raw[0] << 8) | raw[1]) / 65535.0f;
    float h = -6.0f + 125.0f * (float)((raw[3] << 8) | raw[4]) / 65535.0f;
    *rh = h < 0 ? 0 : h > 100 ? 100 : h;
    return ESP_OK;
}

esp_err_t board_power_off(void)
{
    if (board_usb_powered()) return ESP_ERR_NOT_SUPPORTED;
    // PWR_HOLD（GPIO45）を Low にして、PWR_LOCK（GPIO46）の立ち上がりでラッチ（U3）に覚えさせる
    gpio_hold_dis(GPIO_NUM_45);
    gpio_set_level(GPIO_NUM_45, 0);
    gpio_set_level(GPIO_NUM_46, 0);
    esp_rom_delay_us(10);
    gpio_set_level(GPIO_NUM_46, 1);
    esp_rom_delay_us(10);
    gpio_set_level(GPIO_NUM_46, 0);
    vTaskDelay(pdMS_TO_TICKS(500));
    return ESP_FAIL;  // ここに来たら切れなかった
}

void board_mac(char out[18])
{
    uint8_t m[6] = {0};
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

void board_deep_sleep(uint32_t seconds)
{
    // ボタンが押されたままだとすぐ起きてしまうので、離されるまで待つ
    for (int i = 0; i < 100 && board_buttons(); i++) vTaskDelay(pdMS_TO_TICKS(20));

    esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
    // ボタンは押すと Low、USB 給電は High。極性が違うので ext1 と ext0 に分ける。
    // ESP32-S3 の ext1 は端子ごとに条件を変えられない
    ESP_ERROR_CHECK(esp_sleep_enable_ext1_wakeup_io(BIT64(PIN_BTN_AI) | BIT64(PIN_BTN_UP) | BIT64(PIN_BTN_DOWN),
                                                    ESP_EXT1_WAKEUP_ANY_LOW));
    if (!board_usb_powered()) ESP_ERROR_CHECK(esp_sleep_enable_ext0_wakeup(PIN_USB_DETECT, 1));
    // 充電の有効化（GPIO39）は FreeInk が gpio_hold_en している。ディープスリープ中も保つ
    gpio_deep_sleep_hold_en();
    ESP_LOGI(TAG, "deep sleep for %lu s", (unsigned long)seconds);
    esp_deep_sleep_start();
}

// ---- PDM マイク（Muse の board_reterminal_sticky.c の mic_init / mic_power / mic_read） ----

#define PIN_MIC_CLK GPIO_NUM_19
#define PIN_MIC_DIN GPIO_NUM_20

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
            .gpio_cfg = {.clk = PIN_MIC_CLK, .din = PIN_MIC_DIN},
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
    (void)on; // Sticky の LED は充電の表示で、ファームからは扱わない
}

void board_beep(int hz, int ms)
{
    (void)hz; // Sticky にブザーはない
    (void)ms;
}
