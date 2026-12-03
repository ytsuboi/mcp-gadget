// relay との接続（relay/README.md）
//   WebSocket: <relay>/device（Authorization: Bearer <デバイストークン>）。JSON のテキストフレーム
//   画像: GET <relay>/device/image/<版>（同じトークン）。JPEG か RGB565 をそのまま受け取る
//   伝言: POST <relay>/device/voice（同じトークン）。16kHz・16bit・モノラルの PCM
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LINK_IDLE,
    LINK_CONNECTING,
    LINK_CONNECTED,
    LINK_CLOSED,       // 切れた（再接続してよい）
    LINK_UNAUTHORIZED, // トークンが拒否された（401）か、デバイスが削除された（4001）。再接続しない
} link_state_t;

esp_err_t link_start(const char *relay, const char *token);
link_state_t link_state(void);
/** 受け取ったメッセージを1つ取り出す。呼び出し側が free する */
char *link_recv(int timeout_ms);
esp_err_t link_send(const char *json);
/** 閉じる（送り残しを待ってから） */
void link_stop(void);

typedef struct {
    uint8_t *data; // PSRAM。呼び出し側が free する
    size_t len;
    bool jpeg;     // false なら RGB565
    int row;       // -1 は既定（JPEG は縦方向の中央、RGB565 は0行目）
    int version;
} link_image_t;

/**
 * 画像を取得する。古い版なら relay が 410 と最新の版を返すので、*current に入れて ESP_ERR_INVALID_VERSION を返す。
 * 呼び出し側は最新の版で取り直す。
 */
esp_err_t link_fetch_image(const char *path, link_image_t *out, int *current);

/** 伝言（録音）を送る。16bit・モノラルの PCM（リトルエンディアン）。relay が受け取れば ESP_OK */
esp_err_t link_post_voice(const int16_t *pcm, size_t samples, int sample_rate);

#ifdef __cplusplus
}
#endif
