// 設定の保存
//   NVS: デバイストークン、relay の URL、画面を休ませるまでの時間（書き込みし直しても消えない）。Wi-Fi は net.c が持つ
//   RTC メモリ: relay から受け取った設定と画面の状態（ディープスリープをまたいで残る。電源が切れたら消える）
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char token[96];
    char relay[160];
    int sleep_s;  // 最後の操作から画面を休ませるまでの秒数。0 は休ませない（設定画面の Sleep。Muse の既定は120）
} settings_t;

/** RTC メモリに残す状態 */
typedef struct {
    uint32_t magic;
    char name[64];             // config.name
    uint32_t wake_interval_s;  // config.wake_interval_s
    float temp_offset_c;
    float rh_offset;
    int32_t screen_version;    // 画面に出ている画像の版。0 はステータス画面
    int32_t last_image_version; // 最後に描いた画像の版。0 はなし（ステータス画面の「Show last image」で relay から取り直す）
} retained_t;

extern settings_t g_settings;
extern retained_t g_retained;

esp_err_t settings_load(void);
esp_err_t settings_save_token(const char *token);
esp_err_t settings_save_sleep(int sleep_s);
esp_err_t settings_save_relay(const char *url);
bool settings_ready(void);

#ifdef __cplusplus
}
#endif
