// 画面（ui_pages.cpp）と、デバイスの残り（Wi-Fi、電池、設定など）の境目。
// ui_pages.cpp は FreeInk だけに依存し、ここに並べた関数でデバイスの状態を読み、操作を頼む。
// デバイスでは ui.cpp が、ホストでの描画確認では試験用の偽物が実装する。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define UI_SCAN_MAX 12
#define UI_SAVED_MAX 8

enum UiWifiState { UI_WIFI_NOT_SET, UI_WIFI_CONNECTING, UI_WIFI_CONNECTED, UI_WIFI_FAILED, UI_WIFI_NOT_NEARBY };

struct UiAp {
    char ssid[33];
    int8_t rssi;
    bool secure;
};

struct UiSaved {
    char ssid[33];
    bool hidden;
};

/** 画面に出すデバイスの状態（ひとまとめに読む） */
struct UiModel {
    // ステータス画面
    char state[24];   // READY、CONNECTING など
    char detail[160]; // 補足（空でよい）
    char name[64];    // デバイス名
    bool wifi;
    bool usb, charging, battery_ok;
    int pct, mv;
    // Wi-Fi
    UiWifiState wifi_state;
    char wifi_ssid[33];
    char wifi_ip[16];
    char wifi_detail[48];
    bool scanning;
    uint32_t scan_gen;
    int ap_n;
    UiAp aps[UI_SCAN_MAX];
    int saved_n;
    UiSaved saved[UI_SAVED_MAX];
    // その他
    int sleep_s;
    char version[16];
    char mac[18];
    char relay_host[64];
    bool can_restore; // 最後の画像に戻せる（ステータス画面に「Show last image」を出す）
    bool touch;       // タッチがある。ないボードは設定画面に行けないので丸印を出さず、「Show last image」はボタンの案内にする
};

void ui_env_model(UiModel *out);
int64_t ui_env_now_us(void);
void ui_env_scan(void);
void ui_env_join(const char *ssid, const char *pass, bool hidden);
void ui_env_forget(const char *ssid);
void ui_env_set_sleep(int sleep_s);
void ui_env_sleep_now(void);
void ui_env_power_off(void);
/** ステータス画面の「Show last image」: メインのタスクに最後の画像を描き直してもらう */
void ui_env_restore_image(void);
