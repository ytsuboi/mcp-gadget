#include "console.h"

#include <stdio.h>
#include <string.h>
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "net.h"
#include "settings.h"

static const char *TAG = "console";

static void reply(const char *name, const char *result)
{
    char line[96];
    int n = snprintf(line, sizeof(line), "\n@%s %s\n", name, result);
    uart_write_bytes(UART_NUM_0, line, n);
}

static bool valid_token(const char *t)
{
    // mgd_<userId>_<64桁の16進>（relay/src/util.ts）
    if (strncmp(t, "mgd_", 4) != 0) return false;
    const char *sep = strrchr(t, '_');
    if (!sep || sep == t + 3 || strlen(sep + 1) != 64) return false;
    for (const char *p = sep + 1; *p; p++) {
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) return false;
    }
    return strlen(t) < sizeof(g_settings.token);
}

static void handle(char *line)
{
    if (strncmp(line, ">gadget_token=", 14) == 0) {
        const char *t = line + 14;
        if (!valid_token(t)) return reply("gadget_token", "error malformed");
        if (settings_save_token(t) != ESP_OK) return reply("gadget_token", "error nvs");
        reply("gadget_token", "ok");
    } else if (strncmp(line, ">wifi=", 6) == 0) {
        char *ssid = line + 6;
        char *tab = strchr(ssid, '\t');
        const char *pass = "";
        if (tab) {
            *tab = '\0';
            pass = tab + 1;
        }
        if (!*ssid || strlen(ssid) > 32 || strlen(pass) > 64) return reply("wifi", "error malformed");
        // 覚えているネットワークに足して先頭に置く（最初に試される）
        if (net_saved_add(ssid, pass, false) != ESP_OK) return reply("wifi", "error nvs");
        reply("wifi", "ok");
    } else if (strncmp(line, ">relay=", 7) == 0) {
        const char *url = line + 7;
        if ((strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) || strlen(url) >= sizeof(g_settings.relay)) {
            return reply("relay", "error malformed");
        }
        if (settings_save_relay(url) != ESP_OK) return reply("relay", "error nvs");
        reply("relay", "ok");
    } else {
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
}

static void console_task(void *arg)
{
    (void)arg;
    char line[256];
    size_t len = 0;
    for (;;) {
        uint8_t c;
        if (uart_read_bytes(UART_NUM_0, &c, 1, portMAX_DELAY) != 1) continue;
        if (c == '\r' || c == '\n') {
            line[len] = '\0';
            if (len && line[0] == '>') handle(line);
            len = 0;
        } else if (len < sizeof(line) - 1) {
            line[len++] = (char)c;
        } else {
            len = 0;  // 長すぎる行は捨てる
        }
    }
}

void console_start(void)
{
    if (!uart_is_driver_installed(UART_NUM_0) && uart_driver_install(UART_NUM_0, 1024, 0, 0, NULL, 0) != ESP_OK) {
        ESP_LOGE(TAG, "UART driver");
        return;
    }
    xTaskCreate(console_task, "console", 4096, NULL, 3, NULL);
}
