// 画面のページ: ステータス画面と設定画面（Muse の e-paper 版の画面に合わせる）
// FreeInk だけに依存する（ESP-IDF に依存しない）ので、ホストでも描いて確かめられる。
#pragma once

#include <FreeInkApp.h>
#include <FreeInkUIDisplayTarget.h>

#include "ui_env.h"

namespace ui {

using App = freeink::ui::FreeInkApp<160, 96>;
using Screen = App::ScreenType;

/** ページを App に登録する（ルートの描画とボタンの処理） */
void pages_setup(App &app, freeink::ui::DisplayTarget &target);

/** 設定画面を出しているか（false ならステータス画面） */
bool pages_settings_shown(void);
/** 横のスワイプ: true で設定画面へ、false でステータス画面へ */
void pages_show_settings(bool on);
/** 設定画面の中で1つ戻る。設定のホームなら false */
bool pages_back(void);
/** キーボードを出している（スワイプで抜けない） */
bool pages_typing(void);
/** 縦のスワイプで長いページを動かす */
void pages_scroll(int dy);
/** デバイスの状態を読み直す。描き直しが要るなら true */
bool pages_tick(void);
/** キーボードの面が変わった（キーの当たり判定を作り直してから次のタップを処理する） */
bool pages_keyboard_changed(void);
/** ページを移ると増える。前のページで始まったタッチを捨てるのに使う */
uint32_t pages_epoch(void);

} // namespace ui
