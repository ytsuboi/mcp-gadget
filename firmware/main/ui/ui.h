// 画面の動き（タッチ、ページの切り替え、描き直し）。メインのタスクとの間の窓口
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/** screen_init の後に呼ぶ。タッチのタスクと画面のタスクを始める */
/**
 * UI を始める。image_on_screen: 画面に画像が残っている（ディープスリープ前に描いた版が RTC メモリにある）。
 * hold: 最初の自動の描画をしない（ディープスリープからの起床。画面に残っているものをそのままにする）。
 * hold は画面に触れたとき、または ui_set_state / ui_show_status / ui_power_changed で解ける
 */
esp_err_t ui_start(const char *version, bool image_on_screen, bool hold);

/** ステータス画面の状態と補足を変える。ステータス画面が出ていれば描き直す（描き終えてから戻る） */
void ui_set_state(const char *state, const char *detail = nullptr);
/** 画像や設定画面を閉じて、ステータス画面を出す（描き終えてから戻る） */
void ui_show_status(const char *state, const char *detail = nullptr);
/** screen_image で画像を描いた後に呼ぶ。タップで消えるようにする */
void ui_image_drawn(int version);
/** タップで画像が消えたら true（1回だけ）。メインのタスクが relay に screen{null} を送る */
bool ui_take_image_dismissed(void);
/** 画面が休んでいる間はタッチを読まず、描き直さない（Muse と同じ） */
void ui_set_awake(bool awake);
/** 最後に画面に触れた時刻（esp_timer の µs）。操作として眠るまでの時間を数え直す */
int64_t ui_last_touch_us(void);
/** 電池・給電の表示を読み直して描き直す */
void ui_power_changed(void);
/** 設定画面から頼まれたこと（1回だけ true） */
bool ui_take_sleep_now(void);
bool ui_take_power_off(void);
/** 最後の画像に戻せるか（ステータス画面のボタンを出すか） */
void ui_set_restorable(bool on);
/** ステータス画面の「Show last image」が押された */
bool ui_take_restore(void);
/** これ以降は描かない（ディープスリープや電源オフの前） */
void ui_stop(void);
