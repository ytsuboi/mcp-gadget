// Wi-Fi（STA）と、覚えているネットワーク（Muse の muse_wifi に合わせる）
//   覚えるのは8件まで（NVS）。先頭が最後に使ったもの。
//   つなぐときは、まず最後に使ったものを試し、だめなら周りを探して、見つかった覚えているものを強い順に試す。
//   電池駆動で使っている間はモデムスリープ（Muse の DOZE に相当）
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NET_SAVED_MAX 8
#define NET_SCAN_MAX 12
#define NET_SSID_MAX 32
#define NET_PASS_MAX 64

typedef enum {
    NET_NOT_SET,    // 覚えているネットワークがない
    NET_CONNECTING,
    NET_CONNECTED,
    NET_FAILED,     // つなげなかった（パスワード違いなど。detail に理由）
    NET_NOT_NEARBY, // 覚えているネットワークが見つからない
} net_state_t;

typedef struct {
    net_state_t state;
    char ssid[NET_SSID_MAX + 1];
    char ip[16];
    char detail[48];
} net_status_t;

typedef struct {
    char ssid[NET_SSID_MAX + 1];
    int8_t rssi;
    bool secure;
} net_ap_t;

typedef struct {
    char ssid[NET_SSID_MAX + 1];
    bool hidden;
} net_saved_t;

/** NVS から覚えているネットワークを読む。Wi-Fi はまだ始めない */
esp_err_t net_init(void);

/** 覚えているネットワークにつなぐ（最後に使ったもの → 周りにある覚えているものを強い順に） */
esp_err_t net_connect_auto(int timeout_ms);
bool net_connected(void);
int net_rssi(void);
void net_status(net_status_t *out);
/** USB 給電中は省電力なし、電池駆動ならモデムスリープ */
void net_power_save(bool on);
void net_stop(void);

/** 覚えているネットワーク（先頭が最後に使ったもの）。数を返す。パスワードは返さない */
int net_saved(net_saved_t *out, int max);
/** 覚える（同じ SSID は上書き）。先頭に置く。シリアルの >wifi= と画面からの参加の両方が使う */
esp_err_t net_saved_add(const char *ssid, const char *pass, bool hidden);
esp_err_t net_forget(const char *ssid);

/** 周りの Wi-Fi を探し始める（すぐ戻る）。結果は net_scan_results で読む */
esp_err_t net_scan_start(void);
bool net_scanning(void);
/** 探した結果（強い順、SSID ごとに1件）。数を返す。*gen は探すたびに増える */
int net_scan_results(net_ap_t *out, int max, uint32_t *gen);

/**
 * 画面から「このネットワークに参加」を頼む。覚えて先頭に置き、つなぎ直しを予約する。
 * 実際のつなぎ直しは relay の接続を持つメインのループが net_take_join() を見て行う
 */
void net_request_join(const char *ssid, const char *pass, bool hidden);
bool net_take_join(void);

#ifdef __cplusplus
}
#endif
