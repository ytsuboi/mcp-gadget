// パネル（Muse の Sticky 版の e-paper 表示に合わせる）
//   パネルとフレームバッファを持ち、画像を描く。ステータス画面と設定画面は ui/ が描く。
//   画像: JPEG（ROM の TJpgDec で展開、1/2・1/4・1/8 に縮小して中央へ）か RGB565 を、4階調（E1002 は6色）にディザリングして全面に描く
#pragma once

#include <stdbool.h>
#include "board.h"
#include "esp_err.h"
#include "link.h"

#ifdef __cplusplus
#include <FreeInkUIDisplayTarget.h>
/** ui/ が描くための描画先。screen_lock() の間だけ使う */
freeink::ui::DisplayTarget &screen_target(void);
extern "C" {
#endif

esp_err_t screen_init(void);
/** パネルとフレームバッファを使う間は取る（画像を描くメインのタスクと、画面を描く UI のタスクが使う） */
void screen_lock(void);
void screen_unlock(void);
/** フレームバッファを白にする（screen_lock の中で） */
void screen_clear(void);
/** フレームバッファを出す。clean なら全面の書き換え、そうでなければ速い書き換え（screen_lock の中で） */
void screen_present(bool clean);
/**
 * 画像を描く。失敗したら理由を *why に入れて ESP_FAIL を返す（Muse の draw_jpeg と同じ文言）。
 * 画像の上には何も重ねない
 */
esp_err_t screen_image(const link_image_t *img, const char **why);
/** パネルを眠らせる（ディープスリープの前に呼ぶ。絵は残る） */
void screen_sleep(void);

#ifdef __cplusplus
}
#endif
