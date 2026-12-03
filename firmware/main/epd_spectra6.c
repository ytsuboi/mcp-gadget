/*
 * reTerminal E1002: 7.3インチ 800x480 E Ink Spectra 6（6色、1画素4ビット、全面の書き換えだけで約30秒）。
 * コマンドは ESPHome の epaper_spi の Spectra E6（Muse の注記）
 *
 * Muse SDK esp32/main/epd_spectra6.c を元にしている。
 *   Copyright (c) Meta Platforms, Inc. and affiliates. Licensed under the Apache License, Version 2.0.
 * 変更: Muse の epd_panel_t から epd_e100x.h の関数に変えた。
 */
#include "epd_e100x.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "epd";

#define EPD_HOST        SPI2_HOST
#define EPD_PIN_SCLK    7
#define EPD_PIN_MOSI    9
#define EPD_PIN_CS      10
#define EPD_PIN_DC      11
#define EPD_PIN_RST     12
#define EPD_PIN_BUSY    13
#define EPD_SPI_HZ      (10 * 1000 * 1000)
#define EPD_ROW_BYTES   (EPD_W / 2)
#define EPD_FRAME_BYTES (EPD_ROW_BYTES * EPD_H)
#define EPD_CHUNK_BYTES 4000
#define EPD_BUSY_TIMEOUT_MS 60000

static spi_device_handle_t s_spi;
static uint8_t *s_chunk;

static esp_err_t epd_write(bool data, const uint8_t *buf, size_t len) {
    gpio_set_level(EPD_PIN_DC, data);
    while (len) {
        size_t n = len < EPD_CHUNK_BYTES ? len : EPD_CHUNK_BYTES;
        memcpy(s_chunk, buf, n);
        spi_transaction_t t = {.length = n * 8, .tx_buffer = s_chunk};
        esp_err_t err = spi_device_polling_transmit(s_spi, &t);
        if (err != ESP_OK) return err;
        buf += n;
        len -= n;
    }
    return ESP_OK;
}

static esp_err_t epd_cmd(uint8_t cmd, const uint8_t *data, size_t len) {
    esp_err_t err = epd_write(false, &cmd, 1);
    if (err == ESP_OK && len) err = epd_write(true, data, len);
    return err;
}

static esp_err_t epd_wait_idle(void) {
    int64_t give_up = esp_timer_get_time() + EPD_BUSY_TIMEOUT_MS * 1000LL;
    while (gpio_get_level(EPD_PIN_BUSY) == 0) {
        if (esp_timer_get_time() > give_up) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}

typedef struct { uint8_t cmd, len; uint8_t data[6]; } init_cmd_t;

static const init_cmd_t s_init[] = {
    {0xAA, 6, {0x49, 0x55, 0x20, 0x08, 0x09, 0x18}},
    {0x01, 1, {0x3F}},
    {0x00, 2, {0x5F, 0x69}},
    {0x03, 4, {0x00, 0x54, 0x00, 0x44}},
    {0x05, 4, {0x40, 0x1F, 0x1F, 0x2C}},
    {0x06, 4, {0x6F, 0x1F, 0x17, 0x49}},
    {0x08, 4, {0x6F, 0x1F, 0x1F, 0x22}},
    {0x30, 1, {0x03}},
    {0x50, 1, {0x3F}},
    {0x60, 2, {0x02, 0x00}},
    {0x61, 4, {EPD_W >> 8, EPD_W & 0xFF, EPD_H >> 8, EPD_H & 0xFF}},
    {0x84, 1, {0x01}},
    {0xE3, 1, {0x2F}},
};

esp_err_t epd_init(void) {
    const gpio_config_t out = {
        .pin_bit_mask = 1ULL << EPD_PIN_DC | 1ULL << EPD_PIN_RST,
        .mode = GPIO_MODE_OUTPUT,
    };
    const gpio_config_t busy = {
        .pin_bit_mask = 1ULL << EPD_PIN_BUSY,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    esp_err_t err = gpio_config(&out);
    if (err == ESP_OK) err = gpio_config(&busy);
    gpio_set_level(EPD_PIN_RST, 1);
    const spi_bus_config_t bus = {
        .sclk_io_num = EPD_PIN_SCLK,
        .mosi_io_num = EPD_PIN_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = EPD_CHUNK_BYTES,
    };
    const spi_device_interface_config_t dev = {
        .mode = 0,
        .clock_speed_hz = EPD_SPI_HZ,
        .spics_io_num = EPD_PIN_CS,
        .queue_size = 1,
    };
    s_chunk = heap_caps_malloc(EPD_CHUNK_BYTES, MALLOC_CAP_DMA);
    if (!s_chunk) return ESP_ERR_NO_MEM;
    if (err == ESP_OK) err = spi_bus_initialize(EPD_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err == ESP_OK) err = spi_bus_add_device(EPD_HOST, &dev, &s_spi);
    return err;
}

esp_err_t epd_update_color(const uint8_t *frame) {
    gpio_set_level(EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    esp_err_t err = epd_wait_idle();
    for (size_t i = 0; err == ESP_OK && i < sizeof(s_init) / sizeof(s_init[0]); i++) {
        err = epd_cmd(s_init[i].cmd, s_init[i].data, s_init[i].len);
    }
    static const uint8_t zero = 0x00;
    if (err == ESP_OK) err = epd_wait_idle();
    if (err == ESP_OK) err = epd_cmd(0x10, frame, EPD_FRAME_BYTES);
    if (err == ESP_OK) err = epd_wait_idle();
    if (err == ESP_OK) err = epd_cmd(0x04, NULL, 0);
    if (err == ESP_OK) err = epd_wait_idle();
    int64_t start = esp_timer_get_time();
    if (err == ESP_OK) err = epd_cmd(0x12, &zero, 1);
    if (err == ESP_OK) err = epd_wait_idle();
    int ms = (int)((esp_timer_get_time() - start) / 1000);
    if (err == ESP_OK) err = epd_cmd(0x02, &zero, 1);
    if (err == ESP_OK) err = epd_wait_idle();
    static const uint8_t check = 0xA5;
    if (err == ESP_OK) err = epd_cmd(0x07, &check, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "e-paper refresh failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "e-paper full refresh in %d ms", ms);
    return ESP_OK;
}

esp_err_t epd_update_gray4(const uint8_t *old_plane, const uint8_t *new_plane) {
    (void)old_plane;
    (void)new_plane;
    return ESP_ERR_NOT_SUPPORTED;
}

/** 白黒の1枚を、白と黒のコードにして描く（6色のパネルは全面の書き換えだけ） */
esp_err_t epd_update_mono(const uint8_t *frame, const uint8_t *prev, bool full) {
    (void)prev;
    (void)full;
    uint8_t *codes = heap_caps_malloc(EPD_FRAME_BYTES, MALLOC_CAP_SPIRAM);
    if (!codes) return ESP_ERR_NO_MEM;
    for (size_t i = 0; i < EPD_MONO_BYTES; i++) {
        uint8_t b = frame[i];
        for (int k = 0; k < 4; k++) {
            uint8_t hi = (b & (0x80 >> (2 * k))) ? 1 : 0, lo = (b & (0x40 >> (2 * k))) ? 1 : 0;
            codes[i * 4 + k] = (uint8_t)(hi << 4 | lo);
        }
    }
    esp_err_t err = epd_update_color(codes);
    heap_caps_free(codes);
    return err;
}
