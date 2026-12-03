/*
 * MCP gadget firmware
 *
 * 電源の動き（4章）:
 *   USB 給電中           接続を保つ。表示はすぐ描く
 *   電池・使っている     接続を保つ（Wi-Fi はモデムスリープ）。最後の操作から設定画面の Sleep の時間（既定120秒）で
 *                        画面を休ませ（タッチを読まない）、さらに120秒でディープスリープ
 *   定期起床（タイマー） 接続してテレメトリを送り、預けられた表示を描いて、すぐディープスリープに戻る
 *   ボタン / USB で起床  接続して預けられた表示を描き、「使っている」状態になる
 * ディープスリープの前に relay へ sleep{next_wake_s} を送る。
 */
#include "board.h"
#if BOARD_POWER_HOLD
#include <BoardConfig.h>
#endif
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "console.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "link.h"
#include "net.h"
#include "recorder.h"
#include "screen.h"
#include "settings.h"
#include "ui/ui.h"

static const char *TAG = "main";

#define FW_VERSION "0.5.1"
#define WIFI_OFF_AFTER_S 120  // 画面が休んでからこれだけたつと Wi-Fi を切る（Muse の WIFI_NAP_MS）
#define SETTLE_MS 2000        // 定期起床で、最後のメッセージからこれだけ静かなら眠る
#define SCHEDULED_MAX_MS 45000
#define PING_S 30
#define WIFI_TIMEOUT_MS 15000

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

struct App {
    board_wake_t wake;
    bool scheduled;        // 定期起床（用が済んだらすぐ眠る）
    bool have_reading;
    float temp_c, rh;
    int64_t last_activity; // 最後の操作・表示
    int64_t last_msg;
    int64_t last_ping;
    int64_t last_telemetry;
    bool got_config;
    bool screen_awake = true;
    const char *state = "CONNECTING";
    // AI ボタン: 短く押すと画像を消す。0.5秒以上押し続けると、離すまで録音して伝言として送る
    int64_t ai_down;       // 押し始めた時刻（押していなければ 0）
    bool ai_wake_only;     // この押下は画面を起こすだけ（短く離したら何もしない）
    bool ai_ignore;        // 電源を入れたときの長押しや、30秒で止まった後の押しっぱなし。離すまで無視する
    bool ai_boot_hold;     // ボタンで起きたとき、起こしたボタンをまだ押している（短く離したら起こすだけ）
    bool ai_recording;     // この押下で録音を始めた
    bool voice_pending;    // 録った伝言を、まだ送れていない
};
static App s_app;

// ---- 表示 ----

/** ステータス画面の状態を変える。force なら画像や設定画面を閉じてステータス画面を出す */
static void show_status(const char *state, const char *detail = nullptr, bool force = false)
{
    s_app.state = state;
    if (force) {
        ui_show_status(state, detail);
        g_retained.screen_version = 0;
    } else {
        ui_set_state(state, detail);
    }
}

/**
 * つながらなかったときのステータス画面。Wi-Fi が原因なら、設定画面で選べることを書き添える
 * （Web Flasher で Wi-Fi を送らなかった人は、ここで初めて Wi-Fi を選ぶ）
 */
static void show_offline(void)
{
    if (net_connected()) {
        show_status("OFFLINE");
        return;
    }
    net_saved_t saved[NET_SAVED_MAX];
    int n = net_saved(saved, NET_SAVED_MAX);
    show_status("NO WI-FI", n == 0 ? "Swipe left, open Wi-Fi and pick a network." : "Swipe left and open Wi-Fi to pick another network.");
}

// ---- relay へ送る ----

static void send_json(cJSON *j)
{
    char *s = cJSON_PrintUnformatted(j);
    if (s) {
        link_send(s);
        cJSON_free(s);
    }
    cJSON_Delete(j);
}

static void send_hello(void)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "type", "hello");
    cJSON_AddStringToObject(j, "fw", FW_VERSION);
    cJSON_AddStringToObject(j, "board", BOARD_ID);
    cJSON *caps = cJSON_AddArrayToObject(j, "caps");
    for (const char *const *c = BOARD_CAPS; *c; c++) cJSON_AddItemToArray(caps, cJSON_CreateString(*c));
    // 画面の大きさと色（relay が list_devices と device_status で AI に伝える）
    cJSON *scr = cJSON_AddObjectToObject(j, "screen");
    cJSON_AddNumberToObject(scr, "width", BOARD_SCREEN_W);
    cJSON_AddNumberToObject(scr, "height", BOARD_SCREEN_H);
    cJSON_AddStringToObject(scr, "colors", BOARD_COLORS);
    send_json(j);
}

static void send_telemetry(void)
{
    board_power_t p;
    board_read_power(&p);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "type", "telemetry");
    if (s_app.have_reading) {
        cJSON_AddNumberToObject(j, "temp_c_raw", (int)(s_app.temp_c * 100) / 100.0);
        cJSON_AddNumberToObject(j, "rh_raw", (int)(s_app.rh * 100) / 100.0);
    }
    if (p.ok) {
        cJSON_AddNumberToObject(j, "battery_pct", p.pct);
        cJSON_AddNumberToObject(j, "battery_mv", p.mv);
        cJSON_AddBoolToObject(j, "charging", p.charging);
    }
    cJSON_AddBoolToObject(j, "usb_powered", p.usb);
    cJSON_AddNumberToObject(j, "rssi", net_rssi());
    send_json(j);
    s_app.last_telemetry = now_ms();
}

static void send_ack(int version)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "type", "ack");
    cJSON_AddNumberToObject(j, "version", version);
    send_json(j);
}

/** いま画面に出ているもの（ステータス画面か、画像の版）を relay に知らせる */
static void send_screen(void)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "type", "screen");
    if (g_retained.screen_version > 0) cJSON_AddNumberToObject(j, "image_version", g_retained.screen_version);
    else cJSON_AddNullToObject(j, "image_version");
    send_json(j);
}

// ---- relay から受け取る ----

/**
 * 最後に描いた画像（PSRAM）。うっかりタップで消しても「Show last image」ですぐ戻せる。
 * ディープスリープで消えるので、そのときは g_retained.last_image_version で relay から取り直す
 */
static link_image_t s_last;

static void keep_last(link_image_t *img)
{
    free(s_last.data);
    s_last = *img;
    img->data = NULL;
    g_retained.last_image_version = s_last.version;
    ui_set_restorable(true);
}

/** 画像を取って描く。描けたら true */
static bool draw_image(int version, const char *path, bool jpeg, int row)
{
    link_image_t img;
    int current = 0;
    char p[48];
    strlcpy(p, path, sizeof(p));
    esp_err_t err = ESP_FAIL;
    for (int tries = 0; tries < 3; tries++) {
        err = link_fetch_image(p, &img, &current);
        if (err != ESP_ERR_INVALID_VERSION) break;
        ESP_LOGI(TAG, "image v%d is stale; fetching v%d", version, current); // relay が新しい版を持っている
        version = current;
        snprintf(p, sizeof(p), "/device/image/%d", current);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "image fetch failed: %s", esp_err_to_name(err));
        return false; // ack しない。relay は預かったままなので、次の起床で取り直す
    }
    // 版・形式・行はレスポンスヘッダーから。届かなかったときは display メッセージの値を使う
    if (!img.version) {
        img.version = version;
        img.jpeg = jpeg;
        img.row = row;
    }
    const char *why;
    // 描き終えてから ui_image_drawn までの間に、ステータス画面を描くタスクに画面を取られないよう、続けて行う。
    // E1002 は描くのに約20秒かかり、その間に溜まった描き直しで画像が上書きされた（2026-12-01 に実機で起きた）
    screen_lock();
    bool ok = screen_image(&img, &why) == ESP_OK;
    if (ok) ui_image_drawn(img.version);
    screen_unlock();
    if (ok) {
        g_retained.screen_version = img.version;
        send_ack(img.version);
        keep_last(&img);
    } else {
        // 描けない画像（relay の確認をすり抜けたもの）。取り直しても同じなので ack して先へ進む
        ESP_LOGW(TAG, "cannot draw image v%d: %s", img.version, why);
        send_ack(img.version);
    }
    free(img.data);
    s_app.last_activity = now_ms();
    return ok;
}

/** ステータス画面の「Show last image」。PSRAM にあればすぐ、なければ relay から取り直す。描けたら true */
static bool restore_last_image(void)
{
    if (s_last.data) {
        const char *why;
        screen_lock(); // draw_image と同じ
        bool ok = screen_image(&s_last, &why) == ESP_OK;
        if (ok) ui_image_drawn(s_last.version);
        screen_unlock();
        if (!ok) return false;
        g_retained.screen_version = s_last.version;
    } else {
        if (g_retained.last_image_version <= 0 || link_state() != LINK_CONNECTED) return false;
        char path[48];
        snprintf(path, sizeof(path), "/device/image/%d", (int)g_retained.last_image_version);
        // relay は最後の画像を1枚だけ持つ。新しい画像に置き換わっていたら 410 で最新の版が返り、それを描く
        if (!draw_image(g_retained.last_image_version, path, true, -1)) {
            g_retained.last_image_version = 0; // relay にもない（デバイスを登録し直したなど）
            ui_set_restorable(false);
            return false;
        }
    }
    send_screen();
    s_app.last_activity = now_ms();
    return true;
}

static void handle(const char *raw)
{
    cJSON *j = cJSON_Parse(raw);
    if (!j) return;
    const cJSON *type = cJSON_GetObjectItem(j, "type");
    const char *t = cJSON_IsString(type) ? type->valuestring : "";
    if (!strcmp(t, "config")) {
        const cJSON *name = cJSON_GetObjectItem(j, "name");
        if (cJSON_IsString(name)) strlcpy(g_retained.name, name->valuestring, sizeof(g_retained.name));
        const cJSON *wi = cJSON_GetObjectItem(j, "wake_interval_s");
        if (cJSON_IsNumber(wi) && wi->valueint >= 60) g_retained.wake_interval_s = (uint32_t)wi->valueint;
        const cJSON *to = cJSON_GetObjectItem(j, "temp_offset_c");
        if (cJSON_IsNumber(to)) g_retained.temp_offset_c = (float)to->valuedouble;
        const cJSON *ro = cJSON_GetObjectItem(j, "rh_offset");
        if (cJSON_IsNumber(ro)) g_retained.rh_offset = (float)ro->valuedouble;
        s_app.got_config = true;
        // ステータス画面を出しているなら、名前と状態を描き直す（定期起床では描かない。電池と画面の書き換えを節約）
        if (!s_app.scheduled && g_retained.screen_version == 0) show_status("READY");
    } else if (!strcmp(t, "display")) {
        const cJSON *v = cJSON_GetObjectItem(j, "version");
        const cJSON *url = cJSON_GetObjectItem(j, "image_url");
        const cJSON *fmt = cJSON_GetObjectItem(j, "format");
        const cJSON *row = cJSON_GetObjectItem(j, "row");
        bool jpeg = !(cJSON_IsString(fmt) && !strcmp(fmt->valuestring, "rgb565"));
        if (cJSON_IsNumber(v) && cJSON_IsString(url)) {
            draw_image(v->valueint, url->valuestring, jpeg, cJSON_IsNumber(row) ? row->valueint : -1);
        }
    } else if (!strcmp(t, "show_status_screen")) {
        const cJSON *v = cJSON_GetObjectItem(j, "version");
        show_status("READY", nullptr, true);
        if (cJSON_IsNumber(v)) send_ack(v->valueint);
        s_app.last_activity = now_ms();
    } else if (!strcmp(t, "error")) {
        const cJSON *e = cJSON_GetObjectItem(j, "error");
        ESP_LOGW(TAG, "relay error: %s", cJSON_IsString(e) ? e->valuestring : "?");
    }
    cJSON_Delete(j);
}

// ---- 眠る ----

[[noreturn]] static void go_to_sleep(void)
{
    uint32_t interval = g_retained.wake_interval_s ? g_retained.wake_interval_s : 900;
    if (link_state() == LINK_CONNECTED) {
        char msg[64];
        snprintf(msg, sizeof(msg), "{\"type\":\"sleep\",\"next_wake_s\":%lu}", (unsigned long)interval);
        link_send(msg);
    }
    link_stop();
    net_stop();
    ui_stop();
    screen_sleep();
    board_deep_sleep(interval);
}

// ---- 入力 ----

#define VOICE_HOLD_MS 500

static bool s_btn_restore; // ボタンで「Show last image」を頼まれた（タッチのないボード）

/*
 * 伝言の進み具合の知らせ方。速い書き換えのあるパネル（Sticky）は画面に出す。ないパネル（E1001 / E1002）は画面に出さない:
 * 書き換えに時間がかかり（E1002 は約20秒）、その間はボタンを読めず、話している途中で全面が点滅したため（2026-12-01）。
 * 代わりに LED（録っている間と送っている間は点け、送れなかったら3回点滅）とブザー（録り始めに1回、送れたら2回、
 * 送れなかったら低い音で長く1回）で知らせる。LED もブザーもないボードでは board_led / board_beep は何もしない
 */
#define VOICE_ON_SCREEN BOARD_FAST_REFRESH

static void voice_status(const char *state, const char *detail)
{
#if VOICE_ON_SCREEN
    show_status(state, detail);
#else
    ESP_LOGI(TAG, "voice: %s", state);
    (void)detail;
#endif
}

/** 録り始めの音。マイクに入らないよう、録り始める前に鳴らす */
static void voice_beep_start(void)
{
    board_beep(2000, 80);
}

static void voice_beep_sent(void)
{
#if BOARD_HAS_BUZZER
    board_beep(2000, 60);
    vTaskDelay(pdMS_TO_TICKS(60));
    board_beep(2000, 60);
#endif
}

static void voice_failed_blink(void)
{
    board_beep(400, 400);
#if BOARD_HAS_LED
    for (int i = 0; i < 3; i++) {
        board_led(false);
        vTaskDelay(pdMS_TO_TICKS(150));
        board_led(true);
        vTaskDelay(pdMS_TO_TICKS(150));
    }
#endif
    board_led(false);
}

/** 録った伝言を送る。つながっていなければ、つながってから送る（voice_pending） */
static void send_voice(void)
{
    if (link_state() != LINK_CONNECTED) {
        s_app.voice_pending = true;
        voice_status("NOT SENT YET", "The voice message will be sent when the relay is connected.");
        voice_failed_blink();
        return;
    }
    board_led(true);
    voice_status("SENDING", "Sending the voice message...");
    esp_err_t err = link_post_voice(recorder_data(), recorder_samples(), BOARD_MIC_RATE);
    s_app.voice_pending = err != ESP_OK && err != ESP_ERR_INVALID_STATE;
    if (err == ESP_OK) {
        voice_status("SENT", "Ask your AI to read the voice message.");
        board_led(false);
        voice_beep_sent();
    } else {
        voice_status("NOT SENT", s_app.voice_pending ? "It will be sent again when the relay is connected." : "The relay refused it.");
        voice_failed_blink();
    }
    s_app.last_activity = now_ms();
}

static void stop_recording(void)
{
    recorder_stop();
    if (recorder_samples() < BOARD_MIC_RATE / 2) { // 0.5 秒もなければ送らない
        board_led(false);
        voice_status("READY", "Hold the AI button a little longer to leave a voice message.");
        return;
    }
    send_voice();
}

static unsigned prev_buttons; // poll_input が前に読んだボタン

/**
 * ボタンで起きて、そのまま AI ボタンを押し続けている: つながるのを待たずに録り始める。
 * Wi-Fi と relay につながるまで（5〜10秒）ボタンを読めないので、離したら録音のタスクが自分で止まる。送るのはつながってから
 */
static void start_boot_recording(void)
{
    int64_t until = now_ms() + VOICE_HOLD_MS;
    while (now_ms() < until) {
        if (!(board_buttons() & BOARD_BTN_AI)) return; // 短く押した: 起こすだけ
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    voice_beep_start();
    if (recorder_start_held() != ESP_OK) return;
    s_app.ai_boot_hold = false;
    s_app.ai_recording = true;
    s_app.ai_down = now_ms();
    prev_buttons = BOARD_BTN_AI; // 離したことを poll_input が見つける
#if VOICE_ON_SCREEN
    show_status("RECORDING", "Release the AI button to send.", true); // relay には connect_all の send_screen で伝わる
#else
    board_led(true);
    ESP_LOGI(TAG, "voice: RECORDING");
#endif
}

static void poll_input(void)
{
    unsigned b = board_buttons();
    unsigned pressed = b & ~prev_buttons;
    unsigned released = prev_buttons & ~b;
    prev_buttons = b;
    int64_t now = now_ms();
    if (pressed) {
        s_app.last_activity = now;
        s_app.scheduled = false; // 人が触った: 「使っている」状態にする
        bool woke = false;
        if (!s_app.screen_awake) {
            s_app.screen_awake = true; // 最初の1回は起こすだけ（Muse と同じ）
            ui_set_awake(true);
            woke = true;
        }
#if !BOARD_HAS_TOUCH
        // タッチのないボード（E1001 / E1002）: Up のボタンでステータス画面の「Show last image」
        if ((pressed & BOARD_BTN_UP) && !woke && g_retained.screen_version == 0) s_btn_restore = true;
#endif
        if ((pressed & BOARD_BTN_AI) && !s_app.ai_ignore) {
            s_app.ai_down = now;
            s_app.ai_wake_only = woke || s_app.ai_boot_hold;
            s_app.ai_recording = false;
        }
        s_app.ai_boot_hold = false;
    }
    // AI ボタンを押し続けている: 録音を始める
    if ((b & BOARD_BTN_AI) && s_app.ai_down && !s_app.ai_recording && now - s_app.ai_down >= VOICE_HOLD_MS) {
        voice_beep_start();
        if (recorder_start() == ESP_OK) {
            s_app.ai_recording = true;
#if VOICE_ON_SCREEN
            show_status("RECORDING", "Release the AI button to send.", true); // 画像を出していれば消す
            send_screen();
#else
            board_led(true);
            ESP_LOGI(TAG, "voice: RECORDING");
#endif
        } else {
            s_app.ai_down = 0;
        }
    }
    // 30秒に達して録音が自分で止まった: 離すのを待たずに送り、離されるまで次の録音はしない
    if (s_app.ai_recording && !recorder_active() && (b & BOARD_BTN_AI)) {
        s_app.ai_recording = false;
        s_app.ai_down = 0;
        s_app.ai_ignore = true;
        stop_recording();
    }
    if (released & BOARD_BTN_AI) {
        if (s_app.ai_ignore) {
            s_app.ai_ignore = false;
        } else if (s_app.ai_recording) {
            s_app.ai_recording = false;
            stop_recording();
        } else if (s_app.ai_down && !s_app.ai_wake_only && g_retained.screen_version != 0) {
            show_status(s_app.state, nullptr, true); // 短く押した: 画像を消す（Muse と同じ）
            send_screen();
        }
        s_app.ai_down = 0;
        s_app.last_activity = now;
    }
    if (recorder_active()) s_app.last_activity = now; // 録音中は眠らない
    // 画面のタッチは ui/ のタスクが読む。触れたら操作とみなす
    static int64_t seen_touch;
    int64_t t = ui_last_touch_us();
    if (t != seen_touch) {
        seen_touch = t;
        s_app.last_activity = now_ms();
        s_app.scheduled = false;
    }
    // タップで画像が消えた
    if (ui_take_image_dismissed()) {
        g_retained.screen_version = 0;
        send_screen();
    }
}

// ---- 起動 ----

/**
 * 先へ進めない状態で待つ（セットアップ待ち、トークンが拒否された）。
 * 設定はシリアルで受け取る（console が受け取ったら再起動する）。電池駆動なら5分で眠り、ボタンで起きるまで待つ
 */
[[noreturn]] static void wait_here(const char *state, const char *detail)
{
    show_status(state, detail, true);
    int64_t since = now_ms();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (board_usb_powered()) since = now_ms();
        if (now_ms() - since > 300000) {
            link_stop();
            net_stop();
            ui_stop();
            screen_sleep();
            board_deep_sleep(7 * 86400); // ボタンか USB 給電で起きる
        }
    }
}

[[noreturn]] static void setup_mode(void)
{
    wait_here("SET UP", "Open the Web Flasher and press Send settings.");
}

static bool connect_all(void)
{
    if (!net_connected() && net_connect_auto(WIFI_TIMEOUT_MS) != ESP_OK) return false;
    net_power_save(!board_usb_powered());
    if (link_state() != LINK_CONNECTED && link_state() != LINK_CONNECTING) link_start(g_settings.relay, g_settings.token);
    int64_t until = now_ms() + 15000;
    while (link_state() == LINK_CONNECTING && now_ms() < until) vTaskDelay(pdMS_TO_TICKS(50));
    if (link_state() != LINK_CONNECTED) return false;
    send_hello();
    send_telemetry();
    send_screen(); // 起動時にステータス画面を描いた、ディープスリープ中も画像が残っている、などを relay に合わせる
    s_app.last_msg = s_app.last_ping = now_ms();
    return true;
}

extern "C" void app_main(void)
{
#if BOARD_POWER_HOLD
    BoardConfig::holdPowerRails(); // 電源保持（PWR_HOLD / PWR_LOCK）と充電の有効化。最初に行う
#endif
    board_init();
    settings_load();
    console_start();

    s_app.wake = board_wake_cause();
    bool usb = board_usb_powered();
    // 電源を入れたときの AI ボタンの長押し（3秒）は、録音にしない。ボタンで起きたときは、押し続ければ録音する
    if (board_buttons() & BOARD_BTN_AI) {
        if (s_app.wake == BOARD_WAKE_POWER_ON) s_app.ai_ignore = true;
        else s_app.ai_boot_hold = true;
    }
    s_app.scheduled = s_app.wake == BOARD_WAKE_TIMER && !usb;
    s_app.last_activity = now_ms();
    ESP_LOGI(TAG, "MCP gadget %s, wake %d, %s", FW_VERSION, s_app.wake, usb ? "USB" : "battery");

    // 無線をオンにする前に測る（自己発熱を避ける）
    s_app.have_reading = board_sht40_read(&s_app.temp_c, &s_app.rh) == ESP_OK;

    // ディープスリープからの起床では、画面に残っているもの（画像かステータス画面）をそのまま残す。
    // 定期起床で毎回描き直すと、画面がちらつき、画像も消えてしまう
    bool from_sleep = s_app.wake != BOARD_WAKE_POWER_ON;
    if (screen_init() != ESP_OK || ui_start(FW_VERSION, from_sleep && g_retained.screen_version != 0, from_sleep) != ESP_OK) {
        ESP_LOGE(TAG, "no display");
    }
    ui_set_restorable(g_retained.last_image_version > 0);
    if (!settings_ready()) setup_mode();

    // 電源投入時はステータス画面を出す。ディープスリープからの起床では、画面に残っているものをそのままにする
    if (!from_sleep) show_status("CONNECTING", nullptr, true);
    if (s_app.ai_boot_hold) start_boot_recording();

    if (!connect_all()) {
        if (link_state() == LINK_UNAUTHORIZED) {
            wait_here("NOT REGISTERED", "The relay rejected this device's token. Set it up again with the Web Flasher.");
        }
        if (s_app.scheduled) go_to_sleep(); // 次の定期起床でまた試す
        if (g_retained.screen_version == 0) show_offline();
    }

    int backoff_s = 1;
    int64_t next_retry = now_ms();
    for (;;) {
        char *msg = link_recv(20);
        if (msg) {
            handle(msg);
            free(msg);
            s_app.last_msg = now_ms();
        }
        poll_input();
        int64_t now = now_ms();
        // 給電の変化（GPIO9 は給電中で約2.5V と判定の境目に近いので、0.5秒続いたら変わったとみなす）
        static bool usb_candidate = usb;
        static int64_t usb_since = now;
        bool raw_usb = board_usb_powered();
        if (raw_usb != usb_candidate) {
            usb_candidate = raw_usb;
            usb_since = now;
        } else if (raw_usb != usb && now - usb_since > 500) {
            usb = raw_usb;
            ESP_LOGI(TAG, "%s", usb ? "USB power" : "battery");
            s_app.last_activity = now; // 抜き差しは操作とみなす
            s_app.scheduled = false;
            net_power_save(!usb);
            // relay にすぐ知らせ、ステータス画面なら上の行（給電・電池）を描き直す
            if (link_state() == LINK_CONNECTED) send_telemetry();
            ui_power_changed();
        }

        // 設定画面から頼まれたこと
        if (net_take_join()) {
            // 新しいネットワークにつなぎ直す（覚えたものの先頭に入っている）。relay の接続も張り直す
            link_stop();
            net_stop();
            show_status("CONNECTING");
            if (!connect_all()) show_offline();
            else show_status("READY");
            s_app.last_activity = now_ms();
        }
        // ステータス画面の「Show last image」。つながる前に押されたら、つながってから取り直す
        static bool restore_pending;
        if (ui_take_restore() || s_btn_restore) restore_pending = true;
        s_btn_restore = false;
        if (restore_pending && (s_last.data || link_state() == LINK_CONNECTED || g_retained.last_image_version <= 0)) {
            restore_pending = false;
            if (!restore_last_image()) ESP_LOGW(TAG, "could not show the last image");
        }
        if (ui_take_sleep_now()) {
            if (!usb) go_to_sleep();
            s_app.last_activity = 0; // USB 給電中は眠れないので、画面だけ休ませる
        }
        if (ui_take_power_off() && !usb) {
            if (link_state() == LINK_CONNECTED) link_send("{\"type\":\"screen\",\"image_version\":null}");
            show_status("POWERED OFF", "Press the AI button to turn it on.", true);
            link_stop();
            net_stop();
            ui_stop();
            screen_sleep();
            board_power_off();
            ESP_LOGW(TAG, "power off failed");
        }

        if (link_state() == LINK_UNAUTHORIZED) {
            wait_here("NOT REGISTERED", "This device was removed from the relay. Set it up again with the Web Flasher.");
        }

        // 定期起床: config を受け取り、静かになったら眠る
        if (s_app.scheduled) {
            if ((s_app.got_config && now - s_app.last_msg > SETTLE_MS) || now - s_app.last_activity > SCHEDULED_MAX_MS) {
                go_to_sleep();
            }
            continue;
        }

        // 切れていたら間隔を延ばしながらつなぎ直す
        if (link_state() != LINK_CONNECTED && link_state() != LINK_CONNECTING && now >= next_retry) {
            if (connect_all()) {
                backoff_s = 1;
            } else {
                next_retry = now + backoff_s * 1000LL;
                backoff_s = backoff_s < 300 ? backoff_s * 2 : 300;
            }
        }
        if (link_state() == LINK_CONNECTED) {
            if (s_app.voice_pending && !recorder_active()) send_voice(); // つながる前に録った伝言
            if (now - s_app.last_ping > PING_S * 1000) {
                link_send("{\"type\":\"ping\"}"); // relay が DO を起こさずに pong を返す
                s_app.last_ping = now;
            }
            if (now - s_app.last_telemetry > (int64_t)g_retained.wake_interval_s * 1000) {
                s_app.have_reading = board_sht40_read(&s_app.temp_c, &s_app.rh) == ESP_OK;
                send_telemetry();
            }
        }

        if (usb) {
            if (!s_app.screen_awake) {
                s_app.screen_awake = true;
                ui_set_awake(true);
            }
            s_app.last_activity = now; // USB 給電中は眠らない
            continue;
        }
        // 電池駆動で使っている: 設定画面の Sleep の時間（0 は休ませない）で画面を休ませ、さらに120秒で眠る
        int sleep_s = g_settings.sleep_s;
        if (sleep_s <= 0) continue;
        int64_t idle = now - s_app.last_activity;
        if (s_app.screen_awake && idle > sleep_s * 1000LL) {
            s_app.screen_awake = false;
            ui_set_awake(false);
            ESP_LOGI(TAG, "screen idle");
        }
        if (idle > (sleep_s + WIFI_OFF_AFTER_S) * 1000LL) go_to_sleep();
    }
}
