/*
 * 画面のページ: ステータス画面と設定画面（ホーム、Wi-Fi、Sleep、Battery、Power off、文字入力）。
 *
 * Muse SDK の次のファイルを元にしている。
 *   esp32/components/muse/eink/muse_eink_settings.cpp（ページの部品 row / switch_row / button / note / info_row、
 *     HOME / WIFI / SLEEP / BATTERY / POWER / TEXT の各ページ、on_action、キーボード、覚えているネットワークの
 *     「2回タップで忘れる」、隠れた SSID の「Other」）
 *   esp32/components/muse/eink/muse_eink_ui.cpp（ページの丸印 draw_dots）
 *   Copyright (c) Meta Platforms, Inc. and affiliates. Licensed under the Apache License, Version 2.0.
 * 変更:
 *   - Muse だけの項目（Muse アプリとの接続、Bluetooth、音、プロキシ）と Wi-Fi のオン・オフを外した
 *   - 文字は FreeInk 内蔵の Noto Sans 24px と Noto Sans CJK 24px の1種類（Muse は unscii と Montserrat の複数の大きさ）。
 *     それに合わせて行の高さと幅を変え、FontAwesome のアイコンをやめた
 *   - デバイスの状態は ui_env.h の関数で読む（ホストでも描けるように）
 *   - ステータス画面（MCP gadget の状態行・状態・名前）をここで描く
 */
#include "ui_pages.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace ui {

using freeink::ui::ActionEvent;
using freeink::ui::ActionId;
using freeink::ui::Color;
using freeink::ui::Paint;
using freeink::ui::Rect;
using freeink::ui::TextAlign;
using freeink::ui::TextStyle;

static freeink::ui::DisplayTarget *s_t;
static App *s_app;
static int g_w = 480, g_h = 800;

// Muse の値（466px の丸い画面用）を 480×800 と 24px の文字に合わせた
#define LIST_W 440
static const Rect BACK = {8, 8, 64, 56};
#define LIST_TOP ((int)(BACK.y + BACK.height + 12))
#define ROW_H 64
#define INFO_H 52
#define GAP 10
#define PAD_BOTTOM 110
#define SHOWN_MAX 96
#define TEXT_MAX 72
#define FORGET_US 4000000

enum Page { HOME, WIFI, SLEEP, BATTERY, POWER, TEXT, PAGE_COUNT };

enum : ActionId {
    ACT_NAV = 100,
    ACT_BACK,
    ACT_WIFI_SCAN,
    ACT_WIFI_AP,
    ACT_WIFI_SAVED,
    ACT_WIFI_OTHER,
    ACT_SLEEP_CHOICE,
    ACT_SLEEP_NOW,
    ACT_POWER_OFF,
    ACT_TEXT_SHOW,
    ACT_KB_KEY,
    ACT_KB_SHIFT,
    ACT_KB_MODE,
    ACT_KB_DEL,
    ACT_KB_OK,
    ACT_KB_LANG,
    ACT_RESTORE,
    ACT_LAST,
};

static const int SLEEP_CHOICES[] = {0, 30, 60, 120, 300, 600};
static const char *const SLEEP_NAMES[] = {"Never", "30 seconds", "1 minute", "2 minutes", "5 minutes", "10 minutes"};
#define SLEEP_COUNT ((int)(sizeof(SLEEP_CHOICES) / sizeof(SLEEP_CHOICES[0])))

static bool s_settings;
static Page s_page = HOME;
static int s_scroll, s_content_h;
static bool s_changed = true;
static uint32_t s_epoch;
static UiModel s_m;
static int s_forget_armed = -1;
static int64_t s_forget_armed_us;

// 文字入力
typedef void (*text_done_cb_t)(const char *text);
static char s_text[TEXT_MAX];
static char s_text_title[SHOWN_MAX], s_text_hint[64];
static size_t s_text_max;
static bool s_text_password, s_text_reveal;
static text_done_cb_t s_text_done;
static Page s_text_back;
static char s_join_ssid[33];
static freeink::ui::KeyboardEntry s_entry;
static const freeink::ui::KeyboardLayout *s_keyboard_frame;

static void navigation_changed(void)
{
    s_epoch++;
}

// ─── 文字の描画（Muse の muse_eink_ui.cpp の draw_text などに当たるもの） ───

static int line_height(void)
{
    return s_t->lineHeight(0);
}

static int text_width(const char *text)
{
    return s_t->measureText(0, text, TextStyle{}).width;
}

static void draw_text(int x, int y, const char *text, Color color = Color::Black)
{
    TextStyle st;
    st.color = color;
    s_t->text(Rect{(int16_t)x, (int16_t)y, (int16_t)(g_w - x), (int16_t)line_height()}, text, st);
}

static void draw_text_centered(int cx, int y, const char *text, Color color = Color::Black)
{
    draw_text(cx - text_width(text) / 2, y, text, color);
}

static size_t utf8_len(const char *s)
{
    unsigned char c = (unsigned char)*s;
    if (!c) return 0;
    size_t n = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
    for (size_t i = 1; i < n; i++) {
        if (!s[i]) return i;
    }
    return n;
}

/** text を幅 w で折り返したとき、1行目に入るバイト数。英数字は空白で、それ以外は1文字ずつ切る */
static size_t fit_line(const char *text, int w)
{
    char buf[256];
    size_t n = 0, last_space = 0;
    while (text[n] && text[n] != '\n') {
        size_t step = utf8_len(text + n);
        if (n + step >= sizeof(buf)) break;
        memcpy(buf, text, n + step);
        buf[n + step] = '\0';
        if (text_width(buf) > w) break;
        n += step;
        if (text[n] == ' ') last_space = n;
    }
    if (text[n] && text[n] != '\n' && last_space && (unsigned char)text[n] < 0x80) n = last_space;
    return n ? n : utf8_len(text);
}

/** 折り返して描き、行数を返す。y が負なら描かずに数えるだけ */
static int draw_wrapped(int x, int y, int w, const char *text, bool center, Color color = Color::Black)
{
    int lines = 0;
    char buf[256];
    while (*text) {
        size_t n = fit_line(text, w);
        if (n >= sizeof(buf)) n = sizeof(buf) - 1;
        memcpy(buf, text, n);
        buf[n] = '\0';
        if (y >= 0) {
            int ly = y + lines * line_height();
            if (center) draw_text_centered(x + w / 2, ly, buf, color);
            else draw_text(x, ly, buf, color);
        }
        lines++;
        text += n;
        while (*text == ' ' || *text == '\n') text++;
    }
    return lines;
}

/** 幅 w に収まるように切り、末尾に ... を付ける（Muse の fit） */
static void fit(char *out, size_t cap, const char *text, int w)
{
    strlcpy(out, text, cap);
    if (text_width(out) <= w) return;
    size_t n = strlen(out);
    while (n > 0) {
        do n--; while (n > 0 && ((unsigned char)out[n] & 0xC0) == 0x80);
        out[n] = '\0';
        char t[SHOWN_MAX + 4];
        snprintf(t, sizeof(t), "%s...", out);
        if (text_width(t) <= w) {
            strlcpy(out, t, cap);
            return;
        }
    }
}

// ─── ページの部品（Muse の Column） ───

struct Column {
    Screen *screen;
    int x, y; // 次の部品の上端（画面の座標）
};

static bool flashing(Column &c, ActionId action, int16_t value)
{
    return c.screen->frame().stateFor(action, value) & freeink::ui::StateFocused;
}

static bool visible(int y, int h)
{
    return y + h > LIST_TOP && y < g_h;
}

static void hit(Column &c, int y, int h, ActionId action, int16_t value)
{
    if (!visible(y, h)) return;
    int top = y < LIST_TOP ? LIST_TOP : y;
    c.screen->frame().hit(Rect{(int16_t)c.x, (int16_t)top, LIST_W, (int16_t)(y + h - top)}, action, value);
}

/** 枠付きのカード。押されている間は黒く塗る。上に描く文字の色を返す */
static Color card(Column &c, int h, bool pressed)
{
    Rect r{(int16_t)c.x, (int16_t)c.y, LIST_W, (int16_t)h};
    if (pressed) {
        c.screen->target().fill(r, Paint::solid(Color::Black), 18);
        return Color::White;
    }
    c.screen->target().stroke(r, Paint::solid(Color::Black), 2, 18);
    return Color::Black;
}

static void advance(Column &c, int h)
{
    c.y += h + GAP;
}

static void note(Column &c, const char *text)
{
    if (!text[0]) return;
    int h = draw_wrapped(c.x, -1, LIST_W, text, true) * line_height();
    if (visible(c.y, h)) draw_wrapped(c.x, c.y, LIST_W, text, true, Color::DarkGray);
    advance(c, h);
}

static void row(Column &c, const char *text, const char *value, ActionId action, int16_t value_id = 0,
                bool selected = false)
{
    bool tappable = action != 0;
    if (visible(c.y, ROW_H)) {
        bool pressed = tappable && flashing(c, action, value_id);
        if (selected && !pressed) {
            c.screen->target().fill(Rect{(int16_t)c.x, (int16_t)c.y, LIST_W, ROW_H}, Paint::dither(Color::LightGray), 18);
        }
        Color ink = card(c, ROW_H, pressed);
        int x = c.x + 18, ty = c.y + (ROW_H - line_height()) / 2;
        char v[SHOWN_MAX] = "";
        int vw = 0;
        if (value && value[0]) {
            fit(v, sizeof(v), value, 190);
            vw = text_width(v);
        }
        char t[SHOWN_MAX];
        fit(t, sizeof(t), text, c.x + LIST_W - 18 - x - (vw ? vw + 14 : 0));
        draw_text(x, ty, t, ink);
        if (vw) draw_text(c.x + LIST_W - 18 - vw, ty, v, ink);
    }
    if (tappable) hit(c, c.y, ROW_H, action, value_id);
    advance(c, ROW_H);
}

static void button(Column &c, const char *text, ActionId action, int16_t value_id = 0)
{
    if (visible(c.y, ROW_H)) {
        Color ink = card(c, ROW_H, flashing(c, action, value_id));
        draw_text_centered(c.x + LIST_W / 2, c.y + (ROW_H - line_height()) / 2, text, ink);
    }
    hit(c, c.y, ROW_H, action, value_id);
    advance(c, ROW_H);
}

static void info_row(Column &c, const char *text, const char *value)
{
    if (visible(c.y, INFO_H)) {
        card(c, INFO_H, false);
        int ty = c.y + (INFO_H - line_height()) / 2;
        draw_text(c.x + 18, ty, text);
        char v[SHOWN_MAX];
        fit(v, sizeof(v), value, 220);
        draw_text(c.x + LIST_W - 18 - text_width(v), ty, v);
    }
    advance(c, INFO_H);
}

// ─── 移動 ───

static void tick_page(void);

static void show(Page p)
{
    if (p == s_page) return;
    navigation_changed();
    s_page = p;
    s_scroll = 0;
    s_changed = true;
    s_forget_armed = -1;
}

static const freeink::ui::KeyboardLayout &keyboard_for_frame(void)
{
    s_keyboard_frame = &freeink::ui::builtinKeyboardLayout(s_entry.layout, s_entry.shifted, s_entry.symbols,
                                                          s_entry.numberRow, /*langKey=*/true);
    return *s_keyboard_frame;
}

bool pages_keyboard_changed(void)
{
    return s_page == TEXT && s_keyboard_frame &&
           s_keyboard_frame != &freeink::ui::builtinKeyboardLayout(s_entry.layout, s_entry.shifted, s_entry.symbols,
                                                                   s_entry.numberRow, /*langKey=*/true);
}

static void close_text(void)
{
    memset(s_text, 0, sizeof(s_text)); // パスワードを残さない
    show(s_text_back);
}

static void open_text(const char *title, bool password, size_t max_len, const char *hint, text_done_cb_t done, Page back)
{
    strlcpy(s_text_title, title, sizeof(s_text_title));
    strlcpy(s_text_hint, hint ? hint : "", sizeof(s_text_hint));
    s_text_max = max_len < sizeof(s_text) - 1 ? max_len : sizeof(s_text) - 1;
    memset(s_text, 0, sizeof(s_text));
    s_entry.attach(s_text, s_text_max + 1);
    s_text_password = password;
    s_text_reveal = false;
    s_text_done = done;
    s_text_back = back;
    show(TEXT);
}

bool pages_settings_shown(void)
{
    return s_settings;
}

void pages_show_settings(bool on)
{
    if (on == s_settings) return;
    navigation_changed();
    s_settings = on;
    if (!on) {
        if (s_page == TEXT) memset(s_text, 0, sizeof(s_text));
        show(HOME);
    }
    s_changed = true;
}

bool pages_back(void)
{
    if (s_page == TEXT) {
        close_text();
        return true;
    }
    if (s_page != HOME) {
        show(HOME);
        return true;
    }
    return false;
}

bool pages_typing(void)
{
    return s_settings && s_page == TEXT;
}

void pages_scroll(int dy)
{
    int view = g_h - LIST_TOP;
    int max = s_content_h + PAD_BOTTOM - view;
    int to = s_scroll + (dy < 0 ? view * 2 / 3 : -view * 2 / 3); // 上へスワイプでページが上へ動く
    to = to > max ? max : to;
    to = to < 0 ? 0 : to;
    if (to != s_scroll) {
        navigation_changed();
        s_scroll = to;
        s_changed = true;
    }
}

uint32_t pages_epoch(void)
{
    return s_epoch;
}

// ─── 操作 ───

static void on_wifi_pass(const char *pass)
{
    ui_env_join(s_join_ssid, pass, false);
}

static void on_hidden_pass(const char *pass)
{
    ui_env_join(s_join_ssid, pass, true);
}

static void on_other_ssid(const char *ssid)
{
    if (!ssid[0]) return;
    strlcpy(s_join_ssid, ssid, sizeof(s_join_ssid));
    open_text(ssid, true, 64, "Empty if it's open", on_hidden_pass, WIFI);
}

static void text_ready(void)
{
    text_done_cb_t done = s_text_done;
    char text[TEXT_MAX];
    strlcpy(text, s_text, sizeof(text));
    close_text();
    if (done) done(text);
    memset(text, 0, sizeof(text));
}

static void on_action(const ActionEvent &e, void *)
{
    s_changed = true;
    int64_t now = ui_env_now_us();
    switch (e.action) {
    case ACT_NAV:
        s_app->clearTapFlash();
        show((Page)e.value);
        break;
    case ACT_BACK:
        s_app->clearTapFlash();
        pages_back();
        break;
    case ACT_WIFI_SCAN: ui_env_scan(); break;
    case ACT_WIFI_AP: {
        if (s_page != WIFI || e.value < 0 || e.value >= s_m.ap_n) break;
        // 覚えているものも、パスワードが変わったときのために聞き直す（Muse と同じ）
        const UiAp &ap = s_m.aps[e.value];
        strlcpy(s_join_ssid, ap.ssid, sizeof(s_join_ssid));
        if (ap.secure) {
            s_app->clearTapFlash();
            open_text(ap.ssid, true, 64, "Password", on_wifi_pass, WIFI);
        } else {
            ui_env_join(s_join_ssid, "", false);
        }
        break;
    }
    case ACT_WIFI_SAVED:
        if (s_page != WIFI || e.value < 0 || e.value >= s_m.saved_n) break;
        // 数秒のうちに2回タップすると忘れる（Muse と同じ）
        if (s_forget_armed == e.value && now - s_forget_armed_us < FORGET_US) {
            ui_env_forget(s_m.saved[e.value].ssid);
            s_forget_armed = -1;
            navigation_changed();
        } else {
            s_forget_armed = e.value;
            s_forget_armed_us = now;
        }
        break;
    case ACT_WIFI_OTHER:
        s_app->clearTapFlash();
        open_text("Network name", false, 32, "SSID", on_other_ssid, WIFI);
        break;
    case ACT_SLEEP_CHOICE:
        if (e.value >= 0 && e.value < SLEEP_COUNT) ui_env_set_sleep(SLEEP_CHOICES[e.value]);
        break;
    case ACT_SLEEP_NOW:
        s_app->clearTapFlash();
        show(HOME);
        pages_show_settings(false);
        ui_env_sleep_now();
        break;
    case ACT_POWER_OFF:
        if (s_m.usb) break; // USB 給電中は切れない（ページに書いてある）
        s_app->clearTapFlash();
        show(HOME);
        pages_show_settings(false);
        ui_env_power_off();
        break;
    case ACT_RESTORE:
        s_app->clearTapFlash();
        ui_env_restore_image();
        break;
    case ACT_TEXT_SHOW: s_text_reveal = !s_text_reveal; break;
    case ACT_KB_KEY: s_entry.key(e.value, e.longPress); break;
    case ACT_KB_SHIFT:
        s_entry.shift();
        if (s_entry.symbols) navigation_changed(); // 記号の面はキーの配置が変わる
        break;
    case ACT_KB_MODE:
        s_entry.mode();
        navigation_changed();
        break;
    case ACT_KB_DEL: s_entry.backspace(); break;
    case ACT_KB_LANG: {
        // フォントで描けるラテン文字の配列だけを回す（Muse はキリル文字も回す）
        static const freeink::ui::KeyboardLayoutId LAYOUTS[] = {
            freeink::ui::KeyboardLayoutId::QwertyEn,
            freeink::ui::KeyboardLayoutId::AzertyFr,
            freeink::ui::KeyboardLayoutId::QwertzDe,
            freeink::ui::KeyboardLayoutId::SpanishEs,
        };
        const size_t n = sizeof(LAYOUTS) / sizeof(LAYOUTS[0]);
        size_t i = 0;
        while (i < n && LAYOUTS[i] != s_entry.layout) i++;
        s_entry.layout = LAYOUTS[(i + 1) % n];
        s_entry.shifted = false;
        s_entry.symbols = false;
        navigation_changed();
        break;
    }
    case ACT_KB_OK:
        s_app->clearTapFlash();
        text_ready();
        break;
    default: break;
    }
    tick_page();
}

// ─── 状態を読む ───

static void tick_page(void)
{
    UiModel m;
    ui_env_model(&m);
    // 一覧の行が変わったら当たり判定も変わるので、前のタップを捨てる（Muse の layout_changed）
    bool rows_changed = m.ap_n != s_m.ap_n || m.saved_n != s_m.saved_n || m.scan_gen != s_m.scan_gen ||
                        memcmp(m.saved, s_m.saved, sizeof(m.saved)) != 0;
    if (memcmp(&m, &s_m, sizeof(m)) != 0) {
        s_changed = true;
        if (rows_changed && s_settings && s_page == WIFI) {
            navigation_changed();
            s_forget_armed = -1;
        }
        s_m = m;
    }
    if (s_forget_armed >= 0 && ui_env_now_us() - s_forget_armed_us >= FORGET_US) {
        s_forget_armed = -1;
        s_changed = true;
    }
}

bool pages_tick(void)
{
    tick_page();
    bool changed = s_changed;
    s_changed = false;
    return changed;
}

// ─── ページ ───

static const char *sleep_name(int secs)
{
    for (int i = 0; i < SLEEP_COUNT; i++) {
        if (SLEEP_CHOICES[i] == secs) return SLEEP_NAMES[i];
    }
    return "Custom";
}

static bool is_saved(const char *ssid)
{
    for (int i = 0; i < s_m.saved_n; i++) {
        if (!strcmp(s_m.saved[i].ssid, ssid)) return true;
    }
    return false;
}

static void title(Screen &screen, const char *text, bool back)
{
    draw_text_centered(g_w / 2, BACK.y + (BACK.height - line_height()) / 2, text);
    if (back) {
        Rect r = BACK;
        bool pressed = screen.frame().stateFor(ACT_BACK, 0) & freeink::ui::StateFocused;
        auto &t = screen.target();
        if (pressed) t.fill(r, Paint::solid(Color::Black), 12);
        else t.stroke(r, Paint::solid(Color::Black), 2, 12);
        // 左向きの矢印（Muse は FontAwesome の記号。こちらは線で描く）
        Color ink = pressed ? Color::White : Color::Black;
        int cx = r.x + r.width / 2, cy = r.y + r.height / 2;
        t.line(freeink::ui::Point{(int16_t)(cx + 8), (int16_t)(cy - 12)}, freeink::ui::Point{(int16_t)(cx - 6), (int16_t)cy}, 3,
               Paint::solid(ink));
        t.line(freeink::ui::Point{(int16_t)(cx - 6), (int16_t)cy}, freeink::ui::Point{(int16_t)(cx + 8), (int16_t)(cy + 12)}, 3,
               Paint::solid(ink));
        screen.frame().hit(r, ACT_BACK);
    }
}

static void wifi_value(char *out, size_t cap)
{
    static const char *const VALUES[] = {"Not set", "Joining", "", "Failed", "Not nearby"};
    strlcpy(out, s_m.wifi_state == UI_WIFI_CONNECTED ? s_m.wifi_ssid : VALUES[s_m.wifi_state], cap);
}

static void page_home(Column &c)
{
    char v[48];
    wifi_value(v, sizeof(v));
    row(c, "Wi-Fi", v, ACT_NAV, WIFI);
    row(c, "Sleep", sleep_name(s_m.sleep_s), ACT_NAV, SLEEP);
    if (!s_m.battery_ok) strlcpy(v, s_m.usb ? "USB" : "-", sizeof(v));
    else snprintf(v, sizeof(v), "%s%d%%", s_m.charging ? "Charging " : "", s_m.pct);
    row(c, "Battery", v, ACT_NAV, BATTERY);
    row(c, "Power off", nullptr, ACT_NAV, POWER);
    char about[192];
    snprintf(about, sizeof(about), "MCP gadget %s\n%s\n%s", s_m.version, s_m.name, s_m.relay_host);
    note(c, about);
}

static void page_wifi(Column &c)
{
    char buf[128];
    switch (s_m.wifi_state) {
    case UI_WIFI_NOT_SET: strlcpy(buf, "No saved networks. Scan and pick one.", sizeof(buf)); break;
    case UI_WIFI_CONNECTING: snprintf(buf, sizeof(buf), "Joining %s\n%s", s_m.wifi_ssid, s_m.wifi_detail); break;
    case UI_WIFI_CONNECTED: snprintf(buf, sizeof(buf), "Connected to %s\n%s", s_m.wifi_ssid, s_m.wifi_ip); break;
    case UI_WIFI_NOT_NEARBY: strlcpy(buf, "No saved network nearby", sizeof(buf)); break;
    case UI_WIFI_FAILED:
    default: snprintf(buf, sizeof(buf), "Couldn't join %s\n%s", s_m.wifi_ssid, s_m.wifi_detail); break;
    }
    note(c, buf);
    // 覚えた Wi-Fi と周りの Wi-Fi を見出しで分ける（Muse は周りの側に見出しがなく、区別しにくい）
    if (s_m.saved_n > 0) note(c, "Saved networks");
    for (int i = 0; i < s_m.saved_n; i++) {
        bool in_range = false;
        for (int k = 0; k < s_m.ap_n; k++) in_range |= !strcmp(s_m.aps[k].ssid, s_m.saved[i].ssid);
        const char *v = i == s_forget_armed ? "Tap to forget"
                        : s_m.wifi_state == UI_WIFI_CONNECTED && !strcmp(s_m.wifi_ssid, s_m.saved[i].ssid) ? "Connected"
                        : in_range ? "In range"
                        : s_m.saved[i].hidden ? "Hidden"
                                              : "";
        row(c, s_m.saved[i].ssid, v, ACT_WIFI_SAVED, (int16_t)i);
    }
    note(c, "Nearby networks");
    // 覚えた Wi-Fi は上に出ているので、ここには出さない
    int shown = 0;
    for (int i = 0; i < s_m.ap_n; i++) {
        const UiAp &ap = s_m.aps[i];
        if (is_saved(ap.ssid)) continue;
        row(c, ap.ssid, ap.secure ? "secured" : "open", ACT_WIFI_AP, (int16_t)i);
        shown++;
    }
    if (s_m.scan_gen && !shown && !s_m.scanning) note(c, s_m.ap_n ? "No other networks found" : "No networks found");
    button(c, s_m.scanning ? "Scanning..." : s_m.scan_gen ? "Scan again" : "Scan for networks", ACT_WIFI_SCAN);
    row(c, "Other network...", nullptr, ACT_WIFI_OTHER);
    info_row(c, "MAC", s_m.mac);
    note(c, "Up to 8 networks are remembered. Tap a saved one twice to forget it.");
}

static void page_sleep(Column &c)
{
    note(c, "Turn the screen off after it has been idle for:");
    for (int i = 0; i < SLEEP_COUNT; i++) {
        bool cur = SLEEP_CHOICES[i] == s_m.sleep_s;
        row(c, SLEEP_NAMES[i], cur ? "●" : "", ACT_SLEEP_CHOICE, (int16_t)i, cur);
    }
    button(c, "Sleep now", ACT_SLEEP_NOW);
    note(c, "On battery, Wi-Fi turns off two minutes after the screen does. Press a button to wake.");
}

static void page_battery(Column &c)
{
    char v[32];
    if (s_m.battery_ok) snprintf(v, sizeof(v), "%d%%", s_m.pct);
    else strlcpy(v, "-", sizeof(v));
    info_row(c, "Battery", v);
    if (s_m.battery_ok) snprintf(v, sizeof(v), "%d mV", s_m.mv);
    info_row(c, "Voltage", v);
    info_row(c, "Charging", s_m.charging ? "Yes" : "No");
    info_row(c, "Power", s_m.usb ? "USB" : "Battery");
}

static void page_power(Column &c)
{
    if (s_m.usb) {
        note(c, "It can't power off while USB is plugged in. Unplug USB first.");
        button(c, "Back", ACT_BACK);
        return;
    }
    note(c, "Power off completely?");
    button(c, "Power off", ACT_POWER_OFF);
    button(c, "Cancel", ACT_BACK);
    note(c, "Press the AI button to turn it back on. It doesn't wake up on its own while off.");
}

/** 文字入力（Muse の page_text: 見出し、1行の入力欄、パスワードなら Show、下にキーボード） */
static void page_text(Screen &screen)
{
    auto &t = screen.target();
    title(screen, "", true);
    char shown[SHOWN_MAX];
    fit(shown, sizeof(shown), s_text_title, 300);
    draw_text_centered(g_w / 2, BACK.y + (BACK.height - line_height()) / 2, shown);

    const int field_y = LIST_TOP;
    const int w = LIST_W, show_w = 96, gap = 8, h = 56;
    int fx = g_w / 2 - w / 2, fw = s_text_password ? w - show_w - gap : w;
    Rect field{(int16_t)fx, (int16_t)field_y, (int16_t)fw, (int16_t)h};
    t.stroke(field, Paint::solid(Color::Black), 2, 14);
    const int ty = field_y + (h - line_height()) / 2;
    if (s_entry.empty()) draw_text(fx + 14, ty, s_text_hint, Color::DarkGray);
    char vis[128];
    if (s_text_password && !s_text_reveal) {
        size_t n = 0;
        for (const char *p = s_text; *p && n < sizeof(vis) - 1; p++) {
            if (((unsigned char)*p & 0xC0) != 0x80) vis[n++] = '*'; // 1文字に1つ
        }
        vis[n] = 0;
    } else {
        strlcpy(vis, s_text, sizeof(vis));
    }
    // 入力欄より長ければ末尾を出す
    const char *start = vis;
    while (*start && text_width(start) > fw - 28 - 4) {
        do start++; while (((unsigned char)*start & 0xC0) == 0x80);
    }
    if (!s_entry.empty()) draw_text(fx + 14, ty, start);
    int cx = fx + 14 + (s_entry.empty() ? 0 : text_width(start));
    t.fill(Rect{(int16_t)cx, (int16_t)(ty + 3), 2, (int16_t)(line_height() - 6)}, Paint::solid(Color::Black));
    if (s_text_password) {
        Rect b{(int16_t)(fx + w - show_w), (int16_t)field_y, (int16_t)show_w, (int16_t)h};
        bool pressed = screen.frame().stateFor(ACT_TEXT_SHOW, 0) & freeink::ui::StateFocused;
        if (pressed) t.fill(b, Paint::solid(Color::Black), 14);
        else t.stroke(b, Paint::solid(Color::Black), 2, 14);
        draw_text_centered(b.x + show_w / 2, ty, s_text_reveal ? "Hide" : "Show", pressed ? Color::White : Color::Black);
        screen.frame().hit(b, ACT_TEXT_SHOW);
    }

    // FreeInk のキーボードを画面の下に（Muse と同じ比率）
    const int kb_w = g_w - 16, kb_h = kb_w * 206 / 384, kb_y = g_h - kb_h - 8;
    freeink::ui::KeyboardProps kb;
    kb.layout = &keyboard_for_frame();
    kb.langAction = ACT_KB_LANG;
    kb.keyAction = ACT_KB_KEY;
    kb.shiftAction = ACT_KB_SHIFT;
    kb.modeAction = ACT_KB_MODE;
    kb.deleteAction = ACT_KB_DEL;
    kb.okAction = ACT_KB_OK;
    kb.inputMask = freeink::ui::InputTouch | freeink::ui::InputLongPress;
    kb.padding = {2, 2, 2, 2};
    kb.gap = 4;
    kb.rowGap = 4;
    kb.keyRadius = 8;
    kb.bottomHitOverflow = 8;
    freeink::ui::keyboard(screen.frame(), Rect{8, (int16_t)kb_y, (int16_t)kb_w, (int16_t)kb_h}, kb);
}

static void settings_screen(Screen &screen)
{
    if (s_page == TEXT) {
        page_text(screen);
        return;
    }
    static const char *const TITLES[PAGE_COUNT] = {"SETTINGS", "WI-FI", "SLEEP", "BATTERY", "POWER OFF", ""};
    title(screen, TITLES[s_page], s_page != HOME);
    Column c{&screen, g_w / 2 - LIST_W / 2, LIST_TOP - s_scroll};
    screen.target().setClipRect(Rect{0, (int16_t)LIST_TOP, (int16_t)g_w, (int16_t)(g_h - LIST_TOP)});
    switch (s_page) {
    case HOME: page_home(c); break;
    case WIFI: page_wifi(c); break;
    case SLEEP: page_sleep(c); break;
    case BATTERY: page_battery(c); break;
    case POWER: page_power(c); break;
    default: break;
    }
    screen.target().setClipRect(Rect{0, 0, (int16_t)g_w, (int16_t)g_h});
    s_content_h = c.y + s_scroll - LIST_TOP;
}

/** ステータス画面（状態行、状態、名前、補足。うっかりタップで消した画像に戻すボタン） */
static void status_screen(Screen &screen)
{
    char power[32] = "";
    if (s_m.usb && !(s_m.battery_ok && s_m.charging)) {
        strlcpy(power, "USB POWER", sizeof(power));
    } else if (s_m.battery_ok) {
        snprintf(power, sizeof(power), "%s %d%%", s_m.charging ? "CHARGING" : "BATTERY", s_m.pct);
    }
    char line[64];
    snprintf(line, sizeof(line), "%s%s%s", s_m.wifi ? "WI-FI" : "", s_m.wifi && power[0] ? "   " : "", power);
    // 縦長（Sticky、480x800）と横長（E1001 / E1002、800x480）で縦の位置を変える
    const bool tall = g_h > g_w;
    draw_text_centered(g_w / 2, 24, line, Color::DarkGray);
    draw_text_centered(g_w / 2, tall ? 330 : 130, s_m.state);
    draw_text_centered(g_w / 2, tall ? 380 : 180, s_m.name, Color::DarkGray);
    draw_wrapped(16, tall ? 450 : 240, g_w - 32, s_m.detail, true);
    if (s_m.can_restore && s_m.touch) {
        Column c{&screen, (g_w - LIST_W) / 2, g_h - (tall ? 200 : 150)};
        button(c, "Show last image", ACT_RESTORE);
    } else if (s_m.can_restore) {
        // タッチのないボード（E1001 / E1002）は左の白いボタン（Up）で戻す。押せないので枠は描かない
        draw_text_centered(g_w / 2, g_h - (tall ? 180 : 130), "Press the left button for the last image", Color::DarkGray);
    }
    draw_text_centered(g_w / 2, g_h - (tall ? 80 : 60), "MCP gadget", Color::DarkGray);
}

/** ページの丸印（Muse の draw_dots） */
static void draw_dots(bool settings)
{
    for (int i = 0; i < 2; i++) {
        int x = g_w / 2 + (i ? 10 : -10), y = g_h - 20;
        if (i == (int)settings) s_t->fill(Rect{(int16_t)(x - 5), (int16_t)(y - 5), 10, 10}, Paint::solid(Color::Black), 5);
        else s_t->stroke(Rect{(int16_t)(x - 5), (int16_t)(y - 5), 10, 10}, Paint::solid(Color::Black), 1, 5);
    }
}

static void root_screen(Screen &screen, void *)
{
    if (s_settings) {
        settings_screen(screen);
        if (s_page == HOME) draw_dots(true); // 下のページでは出さない（Muse と同じ）
    } else {
        status_screen(screen);
        if (s_m.touch) draw_dots(false); // タッチのないボードは設定画面に行けない
    }
}

void pages_setup(App &app, freeink::ui::DisplayTarget &target)
{
    s_t = &target;
    s_app = &app;
    g_w = target.logicalWidth();
    g_h = target.logicalHeight();
    app.setScreen(root_screen, nullptr);
    for (ActionId a = ACT_NAV; a < ACT_LAST; a++) app.on(a, on_action);
    tick_page();
}

} // namespace ui
