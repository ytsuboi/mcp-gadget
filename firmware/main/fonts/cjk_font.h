// CJK の文字（Noto Sans CJK JP Regular を 24px の 1bit ビットマップにしたもの）。FreeInk の DisplayTarget の代替グリフとして使う
#pragma once

#include <FreeInkUIDisplayTarget.h>

/**
 * ASCII にない文字（かな、漢字、全角、ハングル、Latin-1、記号）を描くグリフの供給元。
 * 大きさは 24px だけ（FreeInk 内蔵の Noto Sans と同じ）。頼まれた大きさは見ない
 */
freeink::ui::RuntimeGlyphSource &cjk_font(void);
