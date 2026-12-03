/*
 * 画面の動き: タッチを読むタスクと、ページを描くタスク。ui_env.h の実装（デバイスの状態を画面に渡す）。
 *
 * Muse SDK の esp32/components/muse/eink/muse_eink_ui.cpp（touch_sample、touch_task、handle_touch、ui_task、
 * present、set_page）を元にしている。
 *   Copyright (c) Meta Platforms, Inc. and affiliates. Licensed under the Apache License, Version 2.0.
 * 変更: Muse の顔の画面・マイク・ペアリング表示を外し、ステータス画面（ui_pages.cpp）と設定画面だけにした。
 *       画像は screen_image（メインのタスク）が描き、ここではタップで消すだけにした。
 */
#include "ui.h"

#include <atomic>
#include <stdlib.h>
#include <string.h>

#include "board.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "net.h"
#include "screen.h"
#include "settings.h"
#include "ui_pages.h"

using freeink::ui::InputSnapshot;

static const char *TAG = "ui";

#define CLEAN_EVERY 30   // 速い書き換えをこの回数したら全面の書き換え（Muse と同じ）
#define TOUCH_POLL_MS 15
#define SWIPE_PX 80      // 横に、かつ縦より大きく動いたらスワイプ
#define LONG_PRESS_MS 600
#define POWER_READ_US 10000000

static ui::App *s_app;
static TaskHandle_t s_task, s_touch_task;
static QueueHandle_t s_touch_q;
static std::atomic<bool> s_awake{true}, s_stopped{}, s_image_shown{}, s_dismissed{}, s_sleep_now{}, s_power_off{};
static std::atomic<bool> s_restorable{}, s_restore{};
/** 最初の自動の描画を止めている（ディープスリープからの起床。画面に残っているものを描き直さない） */
static std::atomic<bool> s_hold{};
static std::atomic<bool> s_power_stale{true};
/** ステータス画面の上の行を次に新しくする（速い書き換えのないパネル。ui_env_model） */
static std::atomic<bool> s_top_stale{};
static std::atomic<int64_t> s_last_touch{0};
static std::atomic<uint32_t> s_presented_epoch{0};
static bool s_need_clean = true;
static int s_fast_count;
static char s_state[24] = "CONNECTING", s_detail[160], s_version[16], s_mac[18];
static board_power_t s_power;
static int64_t s_power_us;

// ─── ui_env.h（デバイスの状態） ───

void ui_env_model(UiModel *m)
{
    memset(m, 0, sizeof(*m));
    strlcpy(m->state, s_state, sizeof(m->state));
    strlcpy(m->detail, s_detail, sizeof(m->detail));
    strlcpy(m->name, g_retained.name, sizeof(m->name));
    m->wifi = net_connected();
    int64_t now = esp_timer_get_time();
    if (s_power_stale.exchange(false) || now - s_power_us > POWER_READ_US) {
        board_read_power(&s_power);
        s_power_us = now;
    }
    m->usb = s_power.usb;
    m->charging = s_power.charging;
    m->battery_ok = s_power.ok;
    m->pct = s_power.pct;
    m->mv = s_power.mv;
    net_status_t ns;
    net_status(&ns);
    m->wifi_state = (UiWifiState)ns.state;
    strlcpy(m->wifi_ssid, ns.ssid, sizeof(m->wifi_ssid));
    strlcpy(m->wifi_ip, ns.ip, sizeof(m->wifi_ip));
    strlcpy(m->wifi_detail, ns.detail, sizeof(m->wifi_detail));
    m->scanning = net_scanning();
    net_ap_t aps[NET_SCAN_MAX];
    m->ap_n = net_scan_results(aps, UI_SCAN_MAX, &m->scan_gen);
    for (int i = 0; i < m->ap_n; i++) {
        strlcpy(m->aps[i].ssid, aps[i].ssid, sizeof(m->aps[i].ssid));
        m->aps[i].rssi = aps[i].rssi;
        m->aps[i].secure = aps[i].secure;
    }
    net_saved_t saved[NET_SAVED_MAX];
    m->saved_n = net_saved(saved, UI_SAVED_MAX);
    for (int i = 0; i < m->saved_n; i++) {
        strlcpy(m->saved[i].ssid, saved[i].ssid, sizeof(m->saved[i].ssid));
        m->saved[i].hidden = saved[i].hidden;
    }
    m->sleep_s = g_settings.sleep_s;
    strlcpy(m->version, s_version, sizeof(m->version));
    strlcpy(m->mac, s_mac, sizeof(m->mac));
    const char *host = strstr(g_settings.relay, "://");
    strlcpy(m->relay_host, host ? host + 3 : g_settings.relay, sizeof(m->relay_host));
    m->can_restore = s_restorable;
    m->touch = BOARD_HAS_TOUCH;
#if !BOARD_FAST_REFRESH
    // 速い書き換えのないパネル（E1001 / E1002）は、書き換えのたびに全面が点滅する（E1002 は約20秒）。
    // ステータス画面の上の行（Wi-Fi、給電、電池）は、状態の文字が変わったときと USB の抜き差しのときだけ新しくする。
    // つながるまでの Wi-Fi の表示や、電池の読みの揺れで書き換え続けないため（2026-12-01 に E1002 の実機で確かめた）
    static UiModel top;
    static bool have_top;
    if (!have_top || s_top_stale.exchange(false) || strcmp(top.state, m->state) || strcmp(top.detail, m->detail)) {
        strlcpy(top.state, m->state, sizeof(top.state));
        strlcpy(top.detail, m->detail, sizeof(top.detail));
        top.wifi = m->wifi;
        top.usb = m->usb;
        top.charging = m->charging;
        top.battery_ok = m->battery_ok;
        top.pct = m->pct;
        top.mv = m->mv;
        have_top = true;
    } else {
        m->wifi = top.wifi;
        m->usb = top.usb;
        m->charging = top.charging;
        m->battery_ok = top.battery_ok;
        m->pct = top.pct;
        m->mv = top.mv;
    }
#endif
}

int64_t ui_env_now_us(void)
{
    return esp_timer_get_time();
}

void ui_env_scan(void)
{
    if (net_scan_start() != ESP_OK) ESP_LOGW(TAG, "scan not started");
}

void ui_env_join(const char *ssid, const char *pass, bool hidden)
{
    ESP_LOGI(TAG, "join %s requested", ssid);
    net_request_join(ssid, pass, hidden); // メインのタスクが relay の接続ごとつなぎ直す
}

void ui_env_forget(const char *ssid)
{
    net_forget(ssid);
}

void ui_env_set_sleep(int sleep_s)
{
    settings_save_sleep(sleep_s);
}

void ui_env_sleep_now(void)
{
    s_sleep_now = true;
}

void ui_env_power_off(void)
{
    s_power_off = true;
}

void ui_env_restore_image(void)
{
    s_restore = true;
}

// ─── 描く ───

/** ページを描いて出す（screen_lock の中で）。Muse の draw と present */
static void draw_locked(void)
{
    if (!s_app || s_stopped || s_image_shown) return;
    uint32_t epoch = ui::pages_epoch();
    ui::pages_tick();
    screen_clear();
    s_app->render(InputSnapshot{});
    bool clean = s_need_clean || ++s_fast_count >= CLEAN_EVERY;
    screen_present(clean);
    if (clean) {
        s_need_clean = false;
        s_fast_count = 0;
    }
    // 書き換えの間に読んだタッチは前の画面のもの
    if (epoch == ui::pages_epoch()) s_presented_epoch = epoch;
}

/** ステータス画面と設定画面の行き来（Muse の set_page） */
static void set_page(bool settings)
{
    if (settings == ui::pages_settings_shown()) return;
    ui::pages_show_settings(settings);
    s_need_clean = true;
}

// ─── タッチ ───

struct TouchEvent {
    int16_t x, y;
    bool down;
    int64_t time_us;
    uint32_t epoch;
};

static void touch_task(void *arg)
{
    (void)arg;
    bool was_down = false;
    int16_t x = 0, y = 0;
    uint32_t epoch = 0;
    for (;;) {
        if (!s_awake || s_stopped) {
            // 画面が休んでいる間はタッチを読まない（Muse の display_pause）
            was_down = false;
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
        int16_t nx, ny;
        bool down = board_touch_read(&nx, &ny);
        if (down) {
            x = nx;
            y = ny;
        }
        if (down && !was_down) {
            s_hold = false; // 触ったら描いてよい
            epoch = s_presented_epoch.load();
            s_last_touch = esp_timer_get_time();
        }
        if (down != was_down) {
            TouchEvent e = {x, y, down, esp_timer_get_time(), epoch};
            if (xQueueSend(s_touch_q, &e, 0) == pdTRUE && !down && s_task) xTaskNotifyGive(s_task);
        }
        was_down = down;
    }
}

/** 前回からのタッチを FreeInk の入力にする: 押して、離したらタップ・長押し・スワイプ（Muse の handle_touch） */
static void handle_touch(void)
{
    static int16_t down_x, down_y;
    static int64_t down_us;
    static bool down;
    TouchEvent e;
    while (xQueueReceive(s_touch_q, &e, 0) == pdTRUE) {
        if (!s_image_shown && e.epoch != ui::pages_epoch()) {
            down = false;
            continue;
        }
        if (e.down && !down) {
            down = true;
            down_x = e.x;
            down_y = e.y;
            down_us = e.time_us;
            continue;
        }
        if (e.down || !down) continue; // 離したときだけ。対になる押下がなければ捨てる
        down = false;
        if (s_image_shown) {
            // 画面のどこかをタップすると画像が消えてステータス画面に戻る（Muse の on_image）
            s_image_shown = false;
            s_dismissed = true;
            set_page(false);
            s_need_clean = true;
            draw_locked();
            break;
        }
        int dx = e.x - down_x, dy = e.y - down_y;
        if (abs(dy) >= SWIPE_PX && abs(dy) > abs(dx)) {
            // 縦は長い設定のページを動かす
            if (ui::pages_settings_shown() && !ui::pages_typing()) {
                ui::pages_scroll(dy);
                draw_locked();
                break; // 当たり判定を作り直してから次のタップを処理する
            }
            continue;
        }
        if (abs(dx) >= SWIPE_PX && abs(dx) > abs(dy)) {
            // 横はステータス画面と設定画面の行き来（Muse のタイルビュー）
            if (dx < 0 && !ui::pages_settings_shown()) set_page(true);
            else if (dx > 0 && ui::pages_settings_shown() && !ui::pages_typing() && !ui::pages_back()) set_page(false);
            draw_locked();
            break;
        }
        InputSnapshot in;
        in.touchX = down_x;
        in.touchY = down_y;
        in.touchReleased = true;
        in.longPress = e.time_us - down_us >= LONG_PRESS_MS * 1000;
        uint32_t epoch = ui::pages_epoch();
        if (s_app->route(in).action) {
            draw_locked();
            if (epoch != ui::pages_epoch() || ui::pages_keyboard_changed()) break;
        }
    }
}

static void ui_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        if (s_stopped) continue;
        screen_lock();
        handle_touch();
        // 画面が休んでいる間と画像を出している間は描かない（Muse と同じ）
        if (s_awake && !s_hold && !s_image_shown && (ui::pages_tick() || s_app->invalidated())) draw_locked();
        screen_unlock();
    }
}

// ─── メインのタスクとの窓口 ───

esp_err_t ui_start(const char *version, bool image_on_screen, bool hold)
{
    strlcpy(s_version, version, sizeof(s_version));
    s_image_shown = image_on_screen;
    s_hold = hold;
    if (hold) strlcpy(s_state, "READY", sizeof(s_state)); // 起床後に描き直すときは CONNECTING ではなく READY
    board_mac(s_mac);
    s_touch_q = xQueueCreate(32, sizeof(TouchEvent));
    if (!s_touch_q) return ESP_ERR_NO_MEM;
    static ui::App app(screen_target(), screen_target().deviceContext());
    s_app = &app;
    ui::pages_setup(app, screen_target());
    // 設定画面の操作は NVS に書く（キャッシュが止まる）ので、スタックは内部 RAM（xTaskCreate の既定）
    if (xTaskCreatePinnedToCore(ui_task, "ui", 16384, NULL, 4, &s_task, 1) != pdPASS ||
        xTaskCreatePinnedToCore(touch_task, "touch", 3072, NULL, 5, &s_touch_task, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "UI up");
    return ESP_OK;
}

void ui_set_state(const char *state, const char *detail)
{
    screen_lock();
#if !BOARD_FAST_REFRESH
    // 速い書き換えのないパネル: 起床後、眠る前と同じ状態なら描き直さない。パネルには前のステータス画面が残っていて、
    // 描き直すと同じ絵のために全面が点滅する（E1002 は約20秒）
    if (s_hold && !strcmp(s_state, state) && !strcmp(s_detail, detail ? detail : "")) {
        screen_unlock();
        return;
    }
#endif
    strlcpy(s_state, state, sizeof(s_state));
    strlcpy(s_detail, detail ? detail : "", sizeof(s_detail));
    s_hold = false;
    if (!ui::pages_settings_shown()) draw_locked();
    screen_unlock();
}

void ui_show_status(const char *state, const char *detail)
{
    screen_lock();
    strlcpy(s_state, state, sizeof(s_state));
    strlcpy(s_detail, detail ? detail : "", sizeof(s_detail));
    s_image_shown = false;
    s_hold = false;
    set_page(false);
    s_need_clean = true;
    draw_locked();
    screen_unlock();
}

void ui_image_drawn(int version)
{
    (void)version;
    screen_lock();
    s_image_shown = true;
    s_need_clean = true; // 画像の後は全面の書き換えで戻す
    screen_unlock();
}

bool ui_take_image_dismissed(void)
{
    return s_dismissed.exchange(false);
}

void ui_set_awake(bool awake)
{
    if (s_awake.exchange(awake) == awake) return;
    if (awake) {
        if (s_touch_task) xTaskNotifyGive(s_touch_task);
        if (s_task) xTaskNotifyGive(s_task);
    }
}

int64_t ui_last_touch_us(void)
{
    return s_last_touch.load();
}

void ui_power_changed(void)
{
    s_power_stale = true;
    s_top_stale = true;
    s_hold = false;
    screen_lock();
    if (!ui::pages_settings_shown()) draw_locked();
    screen_unlock();
}

bool ui_take_sleep_now(void)
{
    return s_sleep_now.exchange(false);
}

bool ui_take_power_off(void)
{
    return s_power_off.exchange(false);
}

void ui_set_restorable(bool on)
{
    if (s_restorable.exchange(on) == on) return;
    if (s_task) xTaskNotifyGive(s_task); // ボタンを出す・消すために描き直す
}

bool ui_take_restore(void)
{
    return s_restore.exchange(false);
}

void ui_stop(void)
{
    screen_lock();
    s_stopped = true;
    screen_unlock();
}
