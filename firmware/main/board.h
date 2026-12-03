// 基板まわり。ボードごとの実装は board_sticky.c と board_e100x.c
//   Sticky: Muse SDK の board_reterminal_sticky.c（Apache-2.0、Copyright (c) 2026 limengdu）と Seeed の回路図（2026-06-05 Rev01）
//   E1001 / E1002: Muse SDK の epd_uc8179.c、epd_spectra6.c、reterminal_battery.c、reterminal_sht4x.c と Seeed の wiki
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 機種ごとの違いの表。ほかのファイルは機種（CONFIG_MGD_BOARD_*）を見ず、ここの性質だけを見る。
 * 機種を足すときは、ここに1組足し、CMakeLists.txt でボードとパネルのファイルを選ぶ。
 *
 * BOARD_SCREEN_W / H   画面の大きさ（論理の向き、つまり AI に伝える大きさ）
 * BOARD_COLORS         relay に伝える色の種類（gray4、color6）
 * BOARD_PANEL          パネルの種類。screen.cpp がドライバーと減色の方法を選ぶ
 * BOARD_FAST_REFRESH   速い部分書き換えがある。ない機種は書き換えるたびに全面が点滅し時間もかかる（E1002 は約20秒）ので、
 *                      書き換えを減らし、伝言の進み具合も画面に出さない（LED とブザーで知らせる）
 * BOARD_HAS_TOUCH      タッチがある。ない機種は設定画面を出せず、Up のボタンで「Show last image」
 * BOARD_HAS_LED        ファームから点けられる LED がある（board_led）
 * BOARD_HAS_BUZZER     ブザーがある（board_beep）
 * BOARD_POWER_HOLD     起動直後に BoardConfig::holdPowerRails() で電源を保持する
 */
#define BOARD_PANEL_FREEINK 1  // FreeInk の EInkDisplay（480x800 を縦に使う、4階調）
#define BOARD_PANEL_UC8179 2   // UC8179（800x480、4階調。epd_uc8179.c）
#define BOARD_PANEL_SPECTRA6 3 // Spectra 6（800x480、6色。epd_spectra6.c）

#if CONFIG_MGD_BOARD_STICKY
#define BOARD_ID "reterminal-sticky"
#define BOARD_SCREEN_W 480
#define BOARD_SCREEN_H 800
#define BOARD_COLORS "gray4"
#define BOARD_PANEL BOARD_PANEL_FREEINK
#define BOARD_FAST_REFRESH 1
#define BOARD_HAS_TOUCH 1
#define BOARD_HAS_LED 0
#define BOARD_HAS_BUZZER 0
#define BOARD_POWER_HOLD 1
#elif CONFIG_MGD_BOARD_E1001
#define BOARD_ID "reterminal-e1001"
#define BOARD_SCREEN_W 800
#define BOARD_SCREEN_H 480
#define BOARD_COLORS "gray4"
#define BOARD_PANEL BOARD_PANEL_UC8179
#define BOARD_FAST_REFRESH 0
#define BOARD_HAS_TOUCH 0
#define BOARD_HAS_LED 1
#define BOARD_HAS_BUZZER 1
#define BOARD_POWER_HOLD 0
#elif CONFIG_MGD_BOARD_E1002
#define BOARD_ID "reterminal-e1002"
#define BOARD_SCREEN_W 800
#define BOARD_SCREEN_H 480
#define BOARD_COLORS "color6"
#define BOARD_PANEL BOARD_PANEL_SPECTRA6
#define BOARD_FAST_REFRESH 0
#define BOARD_HAS_TOUCH 0
#define BOARD_HAS_LED 1
#define BOARD_HAS_BUZZER 1
#define BOARD_POWER_HOLD 0
#endif

typedef enum {
    BOARD_WAKE_POWER_ON, // 電源投入、リセット、書き込み直後
    BOARD_WAKE_TIMER,    // 定期起床
    BOARD_WAKE_BUTTON,   // AI / Up / Down（ext1）
    BOARD_WAKE_USB,      // USB 給電の開始（ext0）
} board_wake_t;

typedef struct {
    bool ok;       // 電池の値を読めた
    int pct;
    int mv;
    bool charging;
    bool usb;      // USB 給電中（GPIO9）
} board_power_t;

// AI: Sticky は AI ボタン、E100x は緑のボタン。UP / DOWN: Sticky は上下、E100x は白いボタン2つ
enum { BOARD_BTN_AI = 1, BOARD_BTN_UP = 2, BOARD_BTN_DOWN = 4 };

/** relay の hello に入れる、できること（caps） */
extern const char *const BOARD_CAPS[];

/** GPIO、センサーの I2C、電池、タッチを初期化する。Sticky の電源保持は先に BoardConfig::holdPowerRails() で行う */
esp_err_t board_init(void);
board_wake_t board_wake_cause(void);
bool board_usb_powered(void);
void board_read_power(board_power_t *out);
/** 押されているボタン（BOARD_BTN_*）。生の値 */
unsigned board_buttons(void);
/** タッチ。触れていれば true と画面の座標（論理の向き）。タッチのないボードは常に false */
bool board_touch_read(int16_t *x, int16_t *y);
/** SHT40 を1回測る（高精度）。無線をオンにする前に呼ぶ（自己発熱を避ける） */
esp_err_t board_sht40_read(float *temp_c, float *rh);
/**
 * 電源を切る（電源保持のラッチを外す。Muse の board_reterminal_sticky.c の power_off と同じ手順）。
 * USB 給電中は切れないので ESP_ERR_NOT_SUPPORTED を返す。AI ボタンで電源が入る
 */
esp_err_t board_power_off(void);
/** マイク（PDM）。16kHz・16bit・モノラル */
#define BOARD_MIC_RATE 16000
/** マイクの電源を入れて録り始める */
esp_err_t board_mic_start(void);
/** 録った音を読む。読めたサンプル数を返す */
size_t board_mic_read(int16_t *mono, size_t frames, int timeout_ms);
/** マイクを止めて電源を切る */
void board_mic_stop(void);
/** 本体の LED を点ける・消す（LED のないボードでは何もしない） */
void board_led(bool on);
/** ブザーを hz の音で ms ミリ秒鳴らす（鳴り終わるまで戻らない。ブザーのないボードでは何もしない） */
void board_beep(int hz, int ms);
/** Wi-Fi の MAC アドレス（"AA:BB:CC:DD:EE:FF"） */
void board_mac(char out[18]);
/** ディープスリープに入る。起こすのはタイマー、ボタン（ext1）、USB 給電（ext0） */
void board_deep_sleep(uint32_t seconds) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif
