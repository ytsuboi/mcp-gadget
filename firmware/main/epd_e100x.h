// reTerminal E1001 / E1002 のパネル（SPI2: SCLK 7、MOSI 9、CS 10、DC 11、RST 12、BUSY 13。どちらも 800x480 の横長）
//   E1001: UC8179、白黒（4階調の波形あり）。epd_uc8179.c
//   E1002: Spectra 6、6色、1画素4ビット。書き換えは全面だけ（約30秒）。epd_spectra6.c
// Muse SDK の esp32/main/epd_uc8179.c と epd_spectra6.c（Apache-2.0、Copyright (c) Meta Platforms, Inc. and affiliates）から。
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EPD_W 800
#define EPD_H 480
#define EPD_MONO_BYTES (EPD_W / 8 * EPD_H)

esp_err_t epd_init(void);
/** 白黒の1枚（1画素1ビット、左の画素が上位ビット、1が白）。prev は今の表示（E1001 の差分の書き換えに使う） */
esp_err_t epd_update_mono(const uint8_t *frame, const uint8_t *prev, bool full);
/** E1001: 4階調。2枚のビット面（Muse の dither_gray4_planes の形） */
esp_err_t epd_update_gray4(const uint8_t *old_plane, const uint8_t *new_plane);
/** E1002: 6色。1画素4ビットのコード（黒0、白1、黄2、赤3、青5、緑6。左の画素が上位4ビット） */
esp_err_t epd_update_color(const uint8_t *codes);

#ifdef __cplusplus
}
#endif
