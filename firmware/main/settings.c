#include "settings.h"

#include "net.h"

#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#define NS "mgd"
#define RETAINED_MAGIC 0x6d676432  // "mgd2"（last_image_version を足した）

static const char *TAG = "settings";

settings_t g_settings;
RTC_DATA_ATTR retained_t g_retained;

static void get_str(nvs_handle_t h, const char *key, char *out, size_t size)
{
    size_t len = size;
    if (nvs_get_str(h, key, out, &len) != ESP_OK) out[0] = '\0';
}

esp_err_t settings_load(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) return err;
    memset(&g_settings, 0, sizeof(g_settings));
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        get_str(h, "token", g_settings.token, sizeof(g_settings.token));
        get_str(h, "relay", g_settings.relay, sizeof(g_settings.relay));
        int32_t sleep_s;
        g_settings.sleep_s = nvs_get_i32(h, "sleep_s", &sleep_s) == ESP_OK ? sleep_s : 120;
        nvs_close(h);
    } else {
        g_settings.sleep_s = 120;
    }
    net_init();
    if (!g_settings.relay[0]) strlcpy(g_settings.relay, CONFIG_MGD_RELAY_URL, sizeof(g_settings.relay));
    if (g_retained.magic != RETAINED_MAGIC) {
        memset(&g_retained, 0, sizeof(g_retained));
        g_retained.magic = RETAINED_MAGIC;
        g_retained.wake_interval_s = 900;
    }
    net_saved_t first;
    ESP_LOGI(TAG, "token %s, wifi %s, relay %s", g_settings.token[0] ? "set" : "missing",
             net_saved(&first, 1) ? first.ssid : "missing", g_settings.relay[0] ? g_settings.relay : "missing");
    return ESP_OK;
}

static esp_err_t set_strs(const char *k1, const char *v1, const char *k2, const char *v2)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, k1, v1);
    if (err == ESP_OK && k2) err = nvs_set_str(h, k2, v2);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t settings_save_token(const char *token)
{
    return set_strs("token", token, NULL, NULL);
}

esp_err_t settings_save_sleep(int sleep_s)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_i32(h, "sleep_s", sleep_s);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) g_settings.sleep_s = sleep_s;
    return err;
}

esp_err_t settings_save_relay(const char *url)
{
    return set_strs("relay", url, NULL, NULL);
}

bool settings_ready(void)
{
    // Wi-Fi は要らない。覚えていなければ、ステータス画面で設定画面から選ぶよう案内する
    return g_settings.token[0] && g_settings.relay[0];
}
