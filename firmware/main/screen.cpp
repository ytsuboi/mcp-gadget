/*
 * 画面の描画。
 *
 * 画像のディザリングと4階調表示は Muse SDK の esp32/components/muse/eink/muse_eink_ui.cpp
 * （dither_image、present_image）と、JPEG の縮小規則は esp32/main/image_fetch.c（draw_jpeg、jpeg_out）を元にしている。
 *   Copyright (c) Meta Platforms, Inc. and affiliates. Licensed under the Apache License, Version 2.0.
 * 変更: 入力を RGB565 のフレームバッファから 8bit の輝度に変え、ダウンロード済みのメモリから展開するようにした。
 * E1001 / E1002 の4階調と6色のディザリングは Muse SDK の esp32/main/epaper_status.c（dither_gray4_planes、dither_color）から（Apache-2.0）。
 *
 * パネル: Sticky は FreeInk の EInkDisplay（480x800 の縦長に回して使う）。E1001 / E1002 は epd_e100x.h のドライバーに、
 * ここで持つフレームバッファ（800x480、回さない）を渡す。ステータス画面などは ui/ が FreeInk の DisplayTarget で描く。
 */
#include "screen.h"

#include "board.h"
#include <FreeInkUIDisplayTarget.h>
#include <string.h>
#if BOARD_PANEL == BOARD_PANEL_FREEINK
#include <EInkDisplay.h>
#else
#include "epd_e100x.h"
#endif

#include "cjk_font.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "rom/tjpgd.h"

using freeink::ui::BitmapFormat;
using freeink::ui::BitmapMode;
using freeink::ui::BitmapRef;
using freeink::ui::Color;
using freeink::ui::Rect;

static const char *TAG = "screen";

static freeink::ui::DisplayTarget *s_target;
static int s_w = BOARD_SCREEN_W, s_h = BOARD_SCREEN_H;
static SemaphoreHandle_t s_lock; // パネルとフレームバッファ（再帰的に取れる）

// 画像を展開する先の1画素のバイト数。6色のパネルは RGB、ほかは輝度
#if BOARD_PANEL == BOARD_PANEL_SPECTRA6
#define CANVAS_BPP 3
#else
#define CANVAS_BPP 1
#endif

#if BOARD_PANEL == BOARD_PANEL_FREEINK
static EInkDisplay s_display(0, 0, 0, 0, 0, 0); // ピンは FreeInk の Sticky 用設定（BoardConfig）から

esp_err_t screen_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateRecursiveMutex();
    s_display.begin();
    if (!s_display.getFrameBuffer()) {
        ESP_LOGE(TAG, "display init failed");
        return ESP_FAIL;
    }
    static freeink::ui::DisplayTarget target(s_display.getFrameBuffer(), s_display.getDisplayWidth(),
                                             s_display.getDisplayHeight(), s_display.getDisplayWidthBytes());
    s_target = &target;
    target.setGlyphFallback(&cjk_font()); // ASCII にない文字は Noto Sans CJK 24px（デバイス名など）
    s_w = target.logicalWidth();
    s_h = target.logicalHeight();
    if (s_w != BOARD_SCREEN_W || s_h != BOARD_SCREEN_H) ESP_LOGW(TAG, "panel is %dx%d", s_w, s_h);
    return ESP_OK;
}

static uint8_t *fb(void)
{
    return s_display.getFrameBuffer();
}

static size_t fb_len(void)
{
    return (size_t)s_display.getDisplayWidthBytes() * s_display.getDisplayHeight();
}

void screen_present(bool clean)
{
    if (!s_target) return;
    int64_t t = esp_timer_get_time();
    s_display.displayBuffer(clean ? EInkDisplay::FULL_REFRESH : EInkDisplay::FAST_REFRESH);
    ESP_LOGD(TAG, "%s refresh %d ms", clean ? "full" : "fast", (int)((esp_timer_get_time() - t) / 1000));
}

#else
// E1001 / E1002: フレームバッファはここで持つ（1画素1ビット、1が白）。s_shown は今パネルに出ているもの
static uint8_t *s_fb, *s_shown;

esp_err_t screen_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateRecursiveMutex();
    s_fb = static_cast<uint8_t *>(heap_caps_malloc(EPD_MONO_BYTES, MALLOC_CAP_SPIRAM));
    s_shown = static_cast<uint8_t *>(heap_caps_malloc(EPD_MONO_BYTES, MALLOC_CAP_SPIRAM));
    if (!s_fb || !s_shown || epd_init() != ESP_OK) {
        ESP_LOGE(TAG, "display init failed");
        return ESP_FAIL;
    }
    memset(s_fb, 0xFF, EPD_MONO_BYTES);
    memset(s_shown, 0xFF, EPD_MONO_BYTES);
    static freeink::ui::DisplayTarget target(s_fb, EPD_W, EPD_H, EPD_W / 8, freeink::ui::Orientation::LandscapeCounterClockwise);
    s_target = &target;
    target.setGlyphFallback(&cjk_font());
    s_w = target.logicalWidth();
    s_h = target.logicalHeight();
    return ESP_OK;
}

static uint8_t *fb(void)
{
    return s_fb;
}

static size_t fb_len(void)
{
    return EPD_MONO_BYTES;
}

void screen_present(bool clean)
{
    if (!s_target) return;
    // 描き直しても同じ絵なら書き換えない。電池の電圧や Wi-Fi の電波の強さが変わるたびに UI は描き直すが、
    // 画面に出ない値のこともある。E1002 は1回に約20秒かかるので、書き換え続けてしまう（2026-12-01 に実機で確かめた）
    if (memcmp(s_fb, s_shown, EPD_MONO_BYTES) == 0) return;
    if (epd_update_mono(s_fb, s_shown, clean) == ESP_OK) memcpy(s_shown, s_fb, EPD_MONO_BYTES);
}

void screen_sleep(void)
{
    // パネルは書き換えのたびに眠る（epd_*.c がコマンド 0x07 を送る）
}
#endif

freeink::ui::DisplayTarget &screen_target(void)
{
    return *s_target;
}

void screen_lock(void)
{
    if (s_lock) xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
}

void screen_unlock(void)
{
    if (s_lock) xSemaphoreGiveRecursive(s_lock);
}

void screen_clear(void)
{
    // FreeInk の fill は1画素ずつ描くので、白はまとめて埋める（Muse と同じ）
    if (s_target) memset(fb(), 0xFF, fb_len());
}

// ---- 画像 ----

namespace {

struct Decode {
    const uint8_t *src;
    size_t len, pos;
    uint8_t *gray; // s_w × s_h の輝度（CANVAS_BPP が 3 なら RGB）
    int x0, y0;
};

UINT jpeg_in(JDEC *jd, BYTE *buf, UINT len)
{
    Decode *d = static_cast<Decode *>(jd->device);
    size_t n = d->len - d->pos < len ? d->len - d->pos : len;
    if (buf) memcpy(buf, d->src + d->pos, n);
    d->pos += n;
    return (UINT)n;
}

UINT jpeg_out(JDEC *jd, void *bitmap, JRECT *rect)
{
    Decode *d = static_cast<Decode *>(jd->device);
    const uint8_t *rgb = static_cast<const uint8_t *>(bitmap);
    for (int y = rect->top; y <= rect->bottom; y++) {
        for (int x = rect->left; x <= rect->right; x++, rgb += 3) {
            int px = d->x0 + x, py = d->y0 + y;
            if (px < 0 || py < 0 || px >= s_w || py >= s_h) continue;
#if CANVAS_BPP == 3
            memcpy(d->gray + ((size_t)py * s_w + px) * 3, rgb, 3);
#else
            d->gray[(size_t)py * s_w + px] = (uint8_t)((77 * rgb[0] + 150 * rgb[1] + 29 * rgb[2]) >> 8);
#endif
        }
    }
    return 1;
}

/** JPEG を輝度に展開する。縮小は Muse の draw_jpeg と同じ（幅と、row から下に収まる最小の 2 のべき乗） */
const char *decode_jpeg(const link_image_t *img, uint8_t *gray)
{
    static constexpr UINT POOL = 3100; // TJpgDec の文書が求める大きさ（Muse と同じ）
    void *pool = malloc(POOL);
    if (!pool) return "out of memory";
    Decode d{img->data, img->len, 0, gray, 0, 0};
    JDEC jd = {};
    const char *err = nullptr;
    JRESULT rc = jd_prepare(&jd, jpeg_in, pool, POOL, &d);
    if (rc == JDR_OK) {
        int top = img->row >= 0 ? img->row : 0;
        int avail = s_h - top;
        uint8_t scale = 0;
        while (scale < 3 && ((int)(jd.width >> scale) > s_w || (int)(jd.height >> scale) > avail)) scale++;
        int w = (int)(jd.width >> scale), h = (int)(jd.height >> scale);
        if (w > s_w || h > avail) {
            err = "JPEG is too large even at 1/8 scale";
        } else {
            d.x0 = (s_w - w) / 2;
            d.y0 = img->row >= 0 ? img->row : (s_h - h) / 2;
            rc = jd_decomp(&jd, jpeg_out, scale);
        }
    }
    // ROM の TJpgDec はベースラインの YCbCr（3成分）だけを扱う。プログレッシブやグレースケールは JDR_FMT3
    if (!err && rc != JDR_OK) {
        err = rc == JDR_FMT3 ? "unsupported JPEG: use a baseline color (not progressive, not grayscale) JPEG" : "not a valid JPEG";
    }
    free(pool);
    return err;
}

/** RGB565（上位バイトが先、1行 s_w×2 バイト）を row 行目から置く */
const char *decode_rgb565(const link_image_t *img, uint8_t *gray)
{
    size_t row_bytes = (size_t)s_w * 2;
    int top = img->row >= 0 ? img->row : 0;
    if (img->len % row_bytes) return "raw RGB565 is not whole rows";
    int rows = (int)(img->len / row_bytes);
    if (top + rows > s_h) return "raw RGB565 runs past the screen";
    const uint8_t *p = img->data;
    for (int y = 0; y < rows; y++) {
        uint8_t *dst = gray + (size_t)(top + y) * s_w * CANVAS_BPP;
        for (int x = 0; x < s_w; x++, p += 2) {
            uint16_t v = (uint16_t)(p[0] << 8 | p[1]);
            int r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
#if CANVAS_BPP == 3
            dst[x * 3] = (uint8_t)(r * 255 / 31);
            dst[x * 3 + 1] = (uint8_t)(g * 255 / 63);
            dst[x * 3 + 2] = (uint8_t)(b * 255 / 31);
#else
            dst[x] = (uint8_t)((77 * (r * 255 / 31) + 150 * (g * 255 / 63) + 29 * (b * 255 / 31)) >> 8);
#endif
        }
    }
    return nullptr;
}

#if BOARD_PANEL == BOARD_PANEL_FREEINK
/**
 * Floyd–Steinberg で4階調（輝度 0/85/170/255）にして、2枚のビット面にする（Muse の dither_image と同じ）。
 * LSB 面は黒と薄い灰、MSB 面は黒と濃い灰でビットが立つ（FreeInk の Absolute 面: 黒=00、濃=10、薄=01、白=11）
 */
uint8_t *dither(const uint8_t *gray)
{
    int stride = (s_w + 7) / 8;
    size_t plane = (size_t)stride * s_h;
    uint8_t *bits = static_cast<uint8_t *>(heap_caps_calloc(2 * plane, 1, MALLOC_CAP_SPIRAM));
    int16_t *err = static_cast<int16_t *>(calloc(2 * (size_t)(s_w + 2), sizeof(int16_t)));
    if (!bits || !err) {
        heap_caps_free(bits);
        free(err);
        return nullptr;
    }
    int16_t *cur = err, *next = err + s_w + 2;
    for (int y = 0; y < s_h; y++) {
        memset(next, 0, (size_t)(s_w + 2) * sizeof(*next));
        for (int x = 0; x < s_w; x++) {
            int v = gray[(size_t)y * s_w + x] + cur[x + 1];
            int level = (v * 3 + 127) / 255;
            level = level < 0 ? 0 : level > 3 ? 3 : level;
            int e = v - level * 85;
            uint8_t bit = 0x80 >> (x & 7);
            size_t at = (size_t)y * stride + (x >> 3);
            if (level == 0 || level == 2) bits[at] |= bit;         // LSB 0: 黒、薄い灰
            if (level == 0 || level == 1) bits[plane + at] |= bit; // MSB 0: 黒、濃い灰
            cur[x + 2] += (int16_t)(e * 7 / 16);
            next[x] += (int16_t)(e * 3 / 16);
            next[x + 1] += (int16_t)(e * 5 / 16);
            next[x + 2] += (int16_t)(e / 16);
        }
        int16_t *t = cur;
        cur = next;
        next = t;
    }
    free(err);
    return bits;
}

/** 2枚のビット面を、パネルの向きに直して1回の4階調リフレッシュで描く（Muse の present_image と同じ） */
bool present(const uint8_t *bits)
{
    uint8_t *fb = s_display.getFrameBuffer();
    size_t len = fb_len();
    uint8_t *planes = static_cast<uint8_t *>(heap_caps_malloc(2 * len, MALLOC_CAP_SPIRAM));
    if (!planes) return false;
    size_t plane = (size_t)((s_w + 7) / 8) * s_h;
    for (int i = 0; i < 2; i++) {
        memset(fb, 0xFF, len);
        BitmapRef ref;
        ref.data = bits + i * plane;
        ref.width = (uint16_t)s_w;
        ref.height = (uint16_t)s_h;
        ref.format = BitmapFormat::BW1;
        ref.progmem = false;
        s_target->bitmap(Rect{0, 0, (int16_t)s_w, (int16_t)s_h}, ref, BitmapMode::Center);
        memcpy(planes + i * len, fb, len);
    }
    // フレームバッファには MSB 面（黒と濃い灰）が残る。4階調が使えないパネルではそれを白黒で出す
    if (s_display.displayGrayscaleBase(freeink::GrayscaleMode::Absolute)) {
        s_display.copyGrayscaleBuffers(planes, planes + len);
        s_display.displayGrayBuffer();
    } else {
        s_display.displayBuffer(EInkDisplay::FULL_REFRESH);
    }
    heap_caps_free(planes);
    return true;
}

/** 展開した画像を描く */
const char *show(const uint8_t *canvas)
{
    uint8_t *bits = dither(canvas);
    if (!bits) return "out of memory";
    bool ok = present(bits);
    heap_caps_free(bits);
    return ok ? nullptr : "out of memory";
}
#elif BOARD_PANEL == BOARD_PANEL_UC8179
/**
 * 4階調にして UC8179 の2枚のビット面にする（Muse の dither_gray4_planes と同じ。
 * Muse の実機の確認では、面のコード 00 が白、11 が黒）
 */
const char *show(const uint8_t *gray)
{
    const int w = EPD_W, h = EPD_H;
    uint8_t *old_plane = static_cast<uint8_t *>(heap_caps_malloc(EPD_MONO_BYTES, MALLOC_CAP_SPIRAM));
    uint8_t *new_plane = static_cast<uint8_t *>(heap_caps_malloc(EPD_MONO_BYTES, MALLOC_CAP_SPIRAM));
    int16_t *err = static_cast<int16_t *>(calloc(2 * (size_t)(w + 2), sizeof(int16_t)));
    const char *why = nullptr;
    if (!old_plane || !new_plane || !err) {
        why = "out of memory";
    } else {
        int16_t *cur = err, *next = err + w + 2;
        for (int y = 0; y < h; y++) {
            const uint8_t *row = gray + (size_t)y * w;
            memset(next, 0, (size_t)(w + 2) * sizeof(*next));
            for (int x = 0; x < w; x += 8) {
                uint8_t ob = 0, nb = 0;
                for (int k = 0; k < 8; k++) {
                    int i = x + k;
                    int v = row[i] + cur[i + 1];
                    int level = (v + 42) / 85;
                    level = level < 0 ? 0 : level > 3 ? 3 : level;
                    int e = v - level * 85;
                    cur[i + 2] += (int16_t)(e * 7 / 16);
                    next[i] += (int16_t)(e * 3 / 16);
                    next[i + 1] += (int16_t)(e * 5 / 16);
                    next[i + 2] += (int16_t)(e / 16);
                    int panel_level = 3 - level;
                    ob = (uint8_t)(ob << 1 | (panel_level & 1));
                    nb = (uint8_t)(nb << 1 | (panel_level >> 1));
                }
                old_plane[(size_t)y * (w / 8) + x / 8] = ob;
                new_plane[(size_t)y * (w / 8) + x / 8] = nb;
            }
            int16_t *t = cur;
            cur = next;
            next = t;
        }
        if (epd_update_gray4(old_plane, new_plane) != ESP_OK) why = "display refresh failed";
        // 4階調の後は、前の白黒の面が分からない。次のステータス画面は白から全面で書き換える（Muse と同じ）
        memset(s_shown, 0xFF, EPD_MONO_BYTES);
    }
    heap_caps_free(old_plane);
    heap_caps_free(new_plane);
    free(err);
    return why;
}
#elif BOARD_PANEL == BOARD_PANEL_SPECTRA6
// Spectra 6 のインク（コントローラーのコードと、ディザで目指す色）。
// 色は実機のパネルを写真で測り、白が 255 になるようそろえた値（2026-12-01、E1002）。Muse の値（赤 225,55,70 など）は
// 実際より明るく鮮やかで、橙が暗い黄土色に、クリーム色が黄緑がかった灰色になった
const struct {
    uint8_t code;
    uint8_t target[3];
} INKS[] = {
    {0, {53, 43, 67}},    // 黒
    {1, {255, 255, 255}}, // 白
    {2, {255, 229, 0}},   // 黄
    {3, {187, 72, 42}},   // 赤
    {5, {78, 135, 245}},  // 青
    {6, {182, 209, 89}},  // 緑
};

// これより近い色（RGB の距離）はディザせず、そのインクで塗る。絵の平らな面に点が出なくなる。写真のなだらかな変化には段差が出る
constexpr int SNAP_DIST = 90;

int ink_dist2(int i, int r, int g, int b)
{
    int dr = r - INKS[i].target[0], dg = g - INKS[i].target[1], db = b - INKS[i].target[2];
    return dr * dr + dg * dg + db * db;
}

int nearest_ink(int r, int g, int b)
{
    int best = 0, best_d = 0;
    for (int i = 0; i < 6; i++) {
        int dr = r - INKS[i].target[0], dg = g - INKS[i].target[1], db = b - INKS[i].target[2];
        int d = dr * dr + dg * dg + db * db;
        if (i == 0 || d < best_d) {
            best = i;
            best_d = d;
        }
    }
    return best;
}

/**
 * 6色にディザリングする（Muse の dither_color と同じ: 1行ごとに向きを変える Floyd–Steinberg。
 * 灰色に近い画素は白と黒だけで表す。6色の距離だけで選ぶと中間の灰色が緑になるため）
 */
const char *show(const uint8_t *rgb)
{
    const int w = EPD_W, h = EPD_H;
    uint8_t *codes = static_cast<uint8_t *>(heap_caps_calloc((size_t)w / 2 * h, 1, MALLOC_CAP_SPIRAM));
    int16_t *err = static_cast<int16_t *>(calloc(6 * (size_t)(w + 2), sizeof(int16_t)));
    if (!codes || !err) {
        heap_caps_free(codes);
        free(err);
        return "out of memory";
    }
    int16_t *cur = err, *next = err + 3 * (w + 2);
    for (int y = 0; y < h; y++) {
        const uint8_t *row = rgb + (size_t)y * w * 3;
        uint8_t *out = codes + (size_t)y * (w / 2);
        bool rtl = y & 1;
        int fwd = rtl ? -1 : 1;
        memset(next, 0, 3 * (size_t)(w + 2) * sizeof(*next));
        for (int xi = 0; xi < w; xi++) {
            int x = rtl ? w - 1 - xi : xi;
            int c[3] = {row[x * 3], row[x * 3 + 1], row[x * 3 + 2]};
            int lo = c[0], hi = c[0];
            for (int k = 1; k < 3; k++) {
                lo = c[k] < lo ? c[k] : lo;
                hi = c[k] > hi ? c[k] : hi;
            }
            bool neutral = hi - lo <= 12;
            for (int k = 0; k < 3; k++) {
                c[k] += cur[3 * (x + 1) + k];
                c[k] = c[k] < -255 ? -255 : c[k] > 510 ? 510 : c[k];
            }
            int ink = neutral ? (((77 * c[0] + 150 * c[1] + 29 * c[2]) >> 8) >= 128 ? 1 : 0) : nearest_ink(c[0], c[1], c[2]);
            // 元の色がインクに近ければ、点を混ぜずにそのインクで塗り、誤差も捨てる（クリーム色の背景に黄色の点が散るのを防ぐ）
            int src_ink = nearest_ink(row[x * 3], row[x * 3 + 1], row[x * 3 + 2]);
            bool snap = ink_dist2(src_ink, row[x * 3], row[x * 3 + 1], row[x * 3 + 2]) < SNAP_DIST * SNAP_DIST;
            if (snap) ink = src_ink;
            for (int k = 0; k < 3; k++) {
                int target = INKS[ink].target[k];
                int e = snap ? 0 : c[k] - target;
                cur[3 * (x + 1 + fwd) + k] += (int16_t)(e * 7 / 16);
                next[3 * (x + 1 - fwd) + k] += (int16_t)(e * 3 / 16);
                next[3 * (x + 1) + k] += (int16_t)(e * 5 / 16);
                next[3 * (x + 1 + fwd) + k] += (int16_t)(e / 16);
            }
            out[x / 2] |= (uint8_t)(INKS[ink].code << (x & 1 ? 0 : 4));
        }
        int16_t *t = cur;
        cur = next;
        next = t;
    }
    free(err);
    const char *why = epd_update_color(codes) == ESP_OK ? nullptr : "display refresh failed";
    heap_caps_free(codes);
    memset(s_shown, 0xFF, EPD_MONO_BYTES);
    return why;
}
#endif

} // namespace

esp_err_t screen_image(const link_image_t *img, const char **why)
{
    *why = nullptr;
    screen_lock();
    esp_err_t r = ESP_OK;
    if (!s_target) {
        *why = "display not ready";
        screen_unlock();
        return ESP_FAIL;
    }
    const size_t canvas_len = (size_t)s_w * s_h * CANVAS_BPP;
    uint8_t *gray = static_cast<uint8_t *>(heap_caps_malloc(canvas_len, MALLOC_CAP_SPIRAM));
    if (!gray) {
        *why = "out of memory";
        screen_unlock();
        return ESP_FAIL;
    }
    memset(gray, 0xFF, canvas_len); // 余白は白
    const char *err = img->jpeg ? decode_jpeg(img, gray) : decode_rgb565(img, gray);
    if (!err) err = show(gray);
    heap_caps_free(gray);
    if (err) {
        *why = err;
        ESP_LOGW(TAG, "image v%d: %s", img->version, err);
        r = ESP_FAIL;
    }
    screen_unlock();
    return r;
}

#if BOARD_PANEL == BOARD_PANEL_FREEINK
void screen_sleep(void)
{
    screen_lock();
    if (s_target) s_display.deepSleep();
    screen_unlock();
}
#endif
