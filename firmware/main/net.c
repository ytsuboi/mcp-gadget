/*
 * Wi-Fi と、覚えているネットワーク。
 * 覚え方と選び方（8件まで、強いものを選ぶ、探した結果を SSID ごとにまとめる）は
 * Muse SDK の esp32/components/muse/muse_wifi.c の動きに合わせた（コードは書き直し）。
 */
#include "net.h"

#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "net";

#define NS "mgd_wifi"
#define GOT_IP BIT0
#define FAILED BIT1
#define TRY_MS 10000

typedef struct {
    char ssid[NET_SSID_MAX + 1];
    char pass[NET_PASS_MAX + 1];
    uint8_t hidden;
} saved_t;

static EventGroupHandle_t s_events;
static SemaphoreHandle_t s_lock;
static esp_netif_t *s_netif;
static bool s_started, s_keep;   // s_keep: 切れたらつなぎ直す
static saved_t s_saved[NET_SAVED_MAX];
static int s_saved_n;
static net_ap_t s_aps[NET_SCAN_MAX];
static int s_ap_n;
static uint32_t s_scan_gen;
static volatile bool s_scanning, s_join_pending;
static net_status_t s_status = {.state = NET_NOT_SET};

static void lock(void) { xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_lock); }

static void set_state(net_state_t st, const char *ssid, const char *detail)
{
    lock();
    s_status.state = st;
    if (ssid) strlcpy(s_status.ssid, ssid, sizeof(s_status.ssid));
    strlcpy(s_status.detail, detail ? detail : "", sizeof(s_status.detail));
    if (st != NET_CONNECTED) s_status.ip[0] = '\0';
    unlock();
}

static const char *reason_text(uint8_t r)
{
    switch (r) {
    case WIFI_REASON_NO_AP_FOUND: return "Network not found";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT: return "Wrong password?";
    default: return "Connection lost";
    }
}

static void store_scan(void)
{
    uint16_t n = 20;
    wifi_ap_record_t *rec = calloc(n, sizeof(*rec));
    if (!rec) {
        s_scanning = false;
        return;
    }
    if (esp_wifi_scan_get_ap_records(&n, rec) != ESP_OK) n = 0;
    net_ap_t aps[NET_SCAN_MAX];
    int m = 0;
    for (int i = 0; i < n; i++) {
        const char *ssid = (const char *)rec[i].ssid;
        if (!ssid[0]) continue;  // 隠れたネットワークは一覧に出さない（Other から入れる）
        int k;
        for (k = 0; k < m && strcmp(aps[k].ssid, ssid); k++) {}
        if (k < m) {
            if (rec[i].rssi > aps[k].rssi) aps[k].rssi = rec[i].rssi;
            continue;
        }
        if (m == NET_SCAN_MAX) continue;
        strlcpy(aps[m].ssid, ssid, sizeof(aps[m].ssid));
        aps[m].rssi = rec[i].rssi;
        aps[m].secure = rec[i].authmode != WIFI_AUTH_OPEN;
        m++;
    }
    free(rec);
    // 強い順
    for (int i = 1; i < m; i++) {
        net_ap_t t = aps[i];
        int j = i;
        for (; j > 0 && aps[j - 1].rssi < t.rssi; j--) aps[j] = aps[j - 1];
        aps[j] = t;
    }
    lock();
    memcpy(s_aps, aps, sizeof(aps[0]) * m);
    s_ap_n = m;
    s_scan_gen++;
    unlock();
    s_scanning = false;
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        xEventGroupClearBits(s_events, GOT_IP);
        xEventGroupSetBits(s_events, FAILED);
        bool was = s_status.state == NET_CONNECTED;
        set_state(was ? NET_CONNECTING : NET_FAILED, NULL, reason_text(d->reason));
        if (s_keep && s_started) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        store_scan();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        lock();
        s_status.state = NET_CONNECTED;
        s_status.detail[0] = '\0';
        snprintf(s_status.ip, sizeof(s_status.ip), IPSTR, IP2STR(&e->ip_info.ip));
        unlock();
        xEventGroupSetBits(s_events, GOT_IP);
    }
}

static void save_list(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "saved", s_saved, sizeof(s_saved[0]) * s_saved_n);
    nvs_commit(h);
    nvs_close(h);
}

esp_err_t net_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    nvs_handle_t h;
    size_t len = sizeof(s_saved);
    s_saved_n = 0;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "saved", s_saved, &len) == ESP_OK) s_saved_n = (int)(len / sizeof(s_saved[0]));
        nvs_close(h);
    }
    // 以前の形式（ssid / pass が1件だけ）から移す
    if (!s_saved_n && nvs_open("mgd", NVS_READONLY, &h) == ESP_OK) {
        char ssid[NET_SSID_MAX + 1] = "", pass[NET_PASS_MAX + 1] = "";
        size_t l1 = sizeof(ssid), l2 = sizeof(pass);
        if (nvs_get_str(h, "ssid", ssid, &l1) == ESP_OK && ssid[0]) {
            nvs_get_str(h, "pass", pass, &l2);
            nvs_close(h);
            return net_saved_add(ssid, pass, false);
        }
        nvs_close(h);
    }
    set_state(s_saved_n ? NET_CONNECTING : NET_NOT_SET, s_saved_n ? s_saved[0].ssid : "", NULL);
    return ESP_OK;
}

static void start(void)
{
    if (!s_events) {
        s_events = xEventGroupCreate();
        ESP_ERROR_CHECK(esp_netif_init());
        ESP_ERROR_CHECK(esp_event_loop_create_default());
        s_netif = esp_netif_create_default_wifi_sta();
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&cfg));
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL));
        ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    }
    if (!s_started) {
        ESP_ERROR_CHECK(esp_wifi_start());
        s_started = true;
    }
}

/** 1つのネットワークに参加を試す */
static esp_err_t try_join(const saved_t *n, int timeout_ms)
{
    s_keep = false;
    if (xEventGroupGetBits(s_events) & GOT_IP) {
        // つないでいたものを切る。切断のイベントが来てから印を消さないと、新しい参加の失敗と取り違える
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, n->ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, n->pass, sizeof(wc.sta.password));
    wc.sta.threshold.authmode = n->pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;  // 同じ SSID の中で強いアクセスポイントを選ぶ
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    xEventGroupClearBits(s_events, GOT_IP | FAILED);
    set_state(NET_CONNECTING, n->ssid, NULL);
    esp_wifi_connect();
    EventBits_t bits = xEventGroupWaitBits(s_events, GOT_IP | FAILED, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    if (bits & GOT_IP) {
        s_keep = true;
        ESP_LOGI(TAG, "connected to %s", n->ssid);
        return ESP_OK;
    }
    // 失敗の理由は切断のイベントが入れている。時間切れなら書いておく
    if (!(bits & FAILED)) set_state(NET_FAILED, n->ssid, "No answer");
    ESP_LOGW(TAG, "could not join %s", n->ssid);
    esp_wifi_disconnect();
    return ESP_FAIL;
}

/** 参加できたネットワークを先頭に移す（最後に使ったもの） */
static void make_first(const char *ssid)
{
    lock();
    int i;
    for (i = 0; i < s_saved_n && strcmp(s_saved[i].ssid, ssid); i++) {}
    bool moved = i > 0 && i < s_saved_n;
    if (moved) {
        saved_t t = s_saved[i];
        memmove(&s_saved[1], &s_saved[0], sizeof(saved_t) * i);
        s_saved[0] = t;
    }
    unlock();
    if (moved) save_list();
}

esp_err_t net_connect_auto(int timeout_ms)
{
    start();
    lock();
    int n = s_saved_n;
    saved_t list[NET_SAVED_MAX];
    memcpy(list, s_saved, sizeof(saved_t) * n);
    unlock();
    if (!n) {
        set_state(NET_NOT_SET, "", NULL);
        return ESP_ERR_NOT_FOUND;
    }
    // まず最後に使ったもの（探す時間を省く。定期起床ではほとんどこれで済む）
    if (try_join(&list[0], timeout_ms < TRY_MS ? timeout_ms : TRY_MS) == ESP_OK) return ESP_OK;
    if (n == 1) return ESP_FAIL;
    // 周りを探し、見つかった覚えているものを強い順に試す
    s_scanning = true;
    if (esp_wifi_scan_start(NULL, true) == ESP_OK) store_scan();
    else s_scanning = false;
    net_ap_t aps[NET_SCAN_MAX];
    uint32_t gen;
    int m = net_scan_results(aps, NET_SCAN_MAX, &gen);
    bool seen_any = false;
    for (int k = 0; k < m; k++) {
        for (int i = 1; i < n; i++) {
            if (strcmp(aps[k].ssid, list[i].ssid)) continue;
            seen_any = true;
            if (try_join(&list[i], TRY_MS) == ESP_OK) {
                make_first(list[i].ssid);
                return ESP_OK;
            }
        }
    }
    // 隠れたネットワークは一覧に出ないので、そのまま試す
    for (int i = 1; i < n; i++) {
        if (list[i].hidden && try_join(&list[i], TRY_MS) == ESP_OK) {
            make_first(list[i].ssid);
            return ESP_OK;
        }
    }
    if (!seen_any) set_state(NET_NOT_NEARBY, list[0].ssid, NULL);
    return ESP_FAIL;
}

bool net_connected(void)
{
    return s_events && (xEventGroupGetBits(s_events) & GOT_IP);
}

int net_rssi(void)
{
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

void net_status(net_status_t *out)
{
    lock();
    *out = s_status;
    unlock();
}

void net_power_save(bool on)
{
    if (s_started) esp_wifi_set_ps(on ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
}

void net_stop(void)
{
    if (!s_started) return;
    s_keep = false;
    s_started = false;
    esp_wifi_disconnect();
    esp_wifi_stop();
}

int net_saved(net_saved_t *out, int max)
{
    lock();
    int n = s_saved_n < max ? s_saved_n : max;
    for (int i = 0; i < n; i++) {
        strlcpy(out[i].ssid, s_saved[i].ssid, sizeof(out[i].ssid));
        out[i].hidden = s_saved[i].hidden;
    }
    unlock();
    return n;
}

esp_err_t net_saved_add(const char *ssid, const char *pass, bool hidden)
{
    if (!ssid || !ssid[0] || strlen(ssid) > NET_SSID_MAX || strlen(pass) > NET_PASS_MAX) return ESP_ERR_INVALID_ARG;
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    lock();
    int i;
    for (i = 0; i < s_saved_n && strcmp(s_saved[i].ssid, ssid); i++) {}
    if (i == s_saved_n) i = s_saved_n < NET_SAVED_MAX ? s_saved_n++ : NET_SAVED_MAX - 1;  // いっぱいなら最も古いものを置き換える
    memmove(&s_saved[1], &s_saved[0], sizeof(saved_t) * i);
    memset(&s_saved[0], 0, sizeof(saved_t));
    strlcpy(s_saved[0].ssid, ssid, sizeof(s_saved[0].ssid));
    strlcpy(s_saved[0].pass, pass, sizeof(s_saved[0].pass));
    s_saved[0].hidden = hidden;
    unlock();
    save_list();
    return ESP_OK;
}

esp_err_t net_forget(const char *ssid)
{
    lock();
    int i;
    for (i = 0; i < s_saved_n && strcmp(s_saved[i].ssid, ssid); i++) {}
    if (i == s_saved_n) {
        unlock();
        return ESP_ERR_NOT_FOUND;
    }
    memmove(&s_saved[i], &s_saved[i + 1], sizeof(saved_t) * (s_saved_n - i - 1));
    s_saved_n--;
    memset(&s_saved[s_saved_n], 0, sizeof(saved_t));
    unlock();
    save_list();
    return ESP_OK;
}

esp_err_t net_scan_start(void)
{
    if (!s_started || s_scanning) return ESP_ERR_INVALID_STATE;
    s_scanning = true;
    esp_err_t err = esp_wifi_scan_start(NULL, false);
    if (err != ESP_OK) s_scanning = false;
    return err;
}

bool net_scanning(void)
{
    return s_scanning;
}

int net_scan_results(net_ap_t *out, int max, uint32_t *gen)
{
    lock();
    int n = s_ap_n < max ? s_ap_n : max;
    memcpy(out, s_aps, sizeof(net_ap_t) * n);
    *gen = s_scan_gen;
    unlock();
    return n;
}

void net_request_join(const char *ssid, const char *pass, bool hidden)
{
    if (net_saved_add(ssid, pass, hidden) == ESP_OK) s_join_pending = true;
}

bool net_take_join(void)
{
    bool p = s_join_pending;
    s_join_pending = false;
    return p;
}
