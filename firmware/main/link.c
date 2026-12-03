#include "link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

static const char *TAG = "link";

#define MAX_IMAGE_BYTES (1536 * 1024) // relay と同じ 1.5MB
#define MAX_MSG_BYTES 4096

static esp_websocket_client_handle_t s_ws;
static QueueHandle_t s_rx;
static volatile link_state_t s_state = LINK_IDLE;
static char s_relay[160], s_auth[128];
static char *s_frag;   // 分割されて届くフレームの組み立て
static int s_frag_len;

static void on_ws(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    (void)arg;
    (void)base;
    esp_websocket_event_data_t *d = event_data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        s_state = LINK_CONNECTED;
        break;
    case WEBSOCKET_EVENT_ERROR:
        if (d->error_handle.esp_ws_handshake_status_code == 401) {
            ESP_LOGW(TAG, "token rejected (401)");
            s_state = LINK_UNAUTHORIZED;
        }
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        if (s_state != LINK_UNAUTHORIZED) s_state = LINK_CLOSED;
        break;
    case WEBSOCKET_EVENT_DATA:
        if (d->op_code == 0x08 && d->data_len >= 2) {
            int code = ((uint8_t)d->data_ptr[0] << 8) | (uint8_t)d->data_ptr[1];
            ESP_LOGI(TAG, "closed by relay: %d", code);
            if (code == 4001) s_state = LINK_UNAUTHORIZED; // デバイスが削除された
            break;
        }
        if (d->op_code != 0x01 && d->op_code != 0x00) break;
        if (d->payload_len <= 0 || d->payload_len > MAX_MSG_BYTES) break;
        if (d->payload_offset == 0) {
            free(s_frag);
            s_frag = malloc(d->payload_len + 1);
            s_frag_len = 0;
        }
        if (!s_frag || d->payload_offset + d->data_len > d->payload_len) break;
        memcpy(s_frag + d->payload_offset, d->data_ptr, d->data_len);
        s_frag_len = d->payload_offset + d->data_len;
        if (s_frag_len == d->payload_len) {
            s_frag[s_frag_len] = '\0';
            if (xQueueSend(s_rx, &s_frag, 0) != pdTRUE) free(s_frag);
            s_frag = NULL;
        }
        break;
    default:
        break;
    }
}

static void ws_url(char *out, size_t size)
{
    // http(s)://host[:port] → ws(s)://host[:port]/device
    const char *rest = s_relay;
    const char *scheme = "ws://";
    if (strncmp(rest, "https://", 8) == 0) {
        rest += 8;
        scheme = "wss://";
    } else if (strncmp(rest, "http://", 7) == 0) {
        rest += 7;
    }
    size_t n = strlen(rest);
    while (n && rest[n - 1] == '/') n--;
    snprintf(out, size, "%s%.*s/device", scheme, (int)n, rest);
}

esp_err_t link_start(const char *relay, const char *token)
{
    strlcpy(s_relay, relay, sizeof(s_relay));
    snprintf(s_auth, sizeof(s_auth), "Bearer %s", token);
    if (!s_rx) s_rx = xQueueCreate(8, sizeof(char *));
    char url[200], headers[160];
    ws_url(url, sizeof(url));
    snprintf(headers, sizeof(headers), "Authorization: %s\r\n", s_auth);
    const esp_websocket_client_config_t cfg = {
        .uri = url,
        .headers = headers,
        .crt_bundle_attach = esp_crt_bundle_attach,
        // 再接続とキープアライブはこちらで行う（アプリの ping は relay が DO を起こさずに返す）
        .disable_auto_reconnect = true,
        .ping_interval_sec = 3600,
        .disable_pingpong_discon = true,
        .network_timeout_ms = 15000,
        .buffer_size = 2048,
    };
    if (s_ws) link_stop();
    s_ws = esp_websocket_client_init(&cfg);
    if (!s_ws) return ESP_ERR_NO_MEM;
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, on_ws, NULL);
    s_state = LINK_CONNECTING;
    ESP_LOGI(TAG, "connecting to %s", url);
    return esp_websocket_client_start(s_ws);
}

link_state_t link_state(void)
{
    return s_state;
}

char *link_recv(int timeout_ms)
{
    char *msg = NULL;
    if (s_rx && xQueueReceive(s_rx, &msg, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) return msg;
    return NULL;
}

esp_err_t link_send(const char *json)
{
    if (!s_ws || s_state != LINK_CONNECTED) return ESP_ERR_INVALID_STATE;
    int n = esp_websocket_client_send_text(s_ws, json, strlen(json), pdMS_TO_TICKS(5000));
    return n < 0 ? ESP_FAIL : ESP_OK;
}

void link_stop(void)
{
    if (!s_ws) return;
    if (esp_websocket_client_is_connected(s_ws)) esp_websocket_client_close(s_ws, pdMS_TO_TICKS(2000));
    esp_websocket_client_destroy(s_ws);
    s_ws = NULL;
    if (s_state != LINK_UNAUTHORIZED) s_state = LINK_IDLE;
    char *msg;
    while (s_rx && xQueueReceive(s_rx, &msg, 0) == pdTRUE) free(msg);
}

typedef struct {
    char format[8];
    int row;
    int version;
} image_headers_t;

/** esp_http_client はレスポンスヘッダーを保持しないので、届いたときに拾う */
static esp_err_t on_http(esp_http_client_event_t *e)
{
    image_headers_t *h = e->user_data;
    if (e->event_id != HTTP_EVENT_ON_HEADER || !h) return ESP_OK;
    if (!strcasecmp(e->header_key, "X-Image-Format")) strlcpy(h->format, e->header_value, sizeof(h->format));
    else if (!strcasecmp(e->header_key, "X-Image-Row")) h->row = atoi(e->header_value);
    else if (!strcasecmp(e->header_key, "X-Image-Version")) h->version = atoi(e->header_value);
    return ESP_OK;
}

esp_err_t link_fetch_image(const char *path, link_image_t *out, int *current)
{
    memset(out, 0, sizeof(*out));
    image_headers_t hdr = {.row = -1};
    char url[256];
    size_t n = strlen(s_relay);
    while (n && s_relay[n - 1] == '/') n--;
    snprintf(url, sizeof(url), "%.*s%s", (int)n, s_relay, path);
    const esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
        .buffer_size = 4096,
        .event_handler = on_http,
        .user_data = &hdr,
    };
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) return ESP_ERR_NO_MEM;
    esp_http_client_set_header(http, "Authorization", s_auth);
    esp_err_t err = esp_http_client_open(http, 0);
    if (err != ESP_OK) goto done;
    int64_t len = esp_http_client_fetch_headers(http);
    int status = esp_http_client_get_status_code(http);
    if (status == 410) {
        // {"error":"gone","current_version":N}
        char body[128] = {0};
        esp_http_client_read(http, body, sizeof(body) - 1);
        cJSON *j = cJSON_Parse(body);
        cJSON *v = j ? cJSON_GetObjectItem(j, "current_version") : NULL;
        *current = cJSON_IsNumber(v) ? v->valueint : 0;
        cJSON_Delete(j);
        err = ESP_ERR_INVALID_VERSION;
        goto done;
    }
    if (status == 401) {
        err = ESP_ERR_INVALID_STATE;
        goto done;
    }
    if (status != 200 || len <= 0 || len > MAX_IMAGE_BYTES) {
        ESP_LOGW(TAG, "image: HTTP %d, %lld bytes", status, (long long)len);
        err = ESP_FAIL;
        goto done;
    }
    out->data = heap_caps_malloc((size_t)len, MALLOC_CAP_SPIRAM);
    if (!out->data) {
        err = ESP_ERR_NO_MEM;
        goto done;
    }
    size_t got = 0;
    while (got < (size_t)len) {
        int r = esp_http_client_read(http, (char *)out->data + got, (int)((size_t)len - got));
        if (r <= 0) break;
        got += (size_t)r;
    }
    if (got != (size_t)len) {
        err = ESP_FAIL;
        goto done;
    }
    out->len = got;
    out->jpeg = strcmp(hdr.format, "rgb565") != 0;
    out->row = hdr.row;
    out->version = hdr.version;
    if (!hdr.version || !hdr.format[0]) ESP_LOGW(TAG, "image: X-Image-* headers missing");
done:
    if (err != ESP_OK && out->data) {
        free(out->data);
        out->data = NULL;
    }
    esp_http_client_cleanup(http);
    return err;
}

esp_err_t link_post_voice(const int16_t *pcm, size_t samples, int sample_rate)
{
    char url[192];
    size_t n = strlen(s_relay);
    while (n && s_relay[n - 1] == '/') n--;
    snprintf(url, sizeof(url), "%.*s/device/voice", (int)n, s_relay);
    const esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 20000,
        .buffer_size = 1024,
    };
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) return ESP_ERR_NO_MEM;
    char rate[12];
    snprintf(rate, sizeof(rate), "%d", sample_rate);
    esp_http_client_set_header(http, "Authorization", s_auth);
    esp_http_client_set_header(http, "Content-Type", "application/octet-stream");
    esp_http_client_set_header(http, "X-Sample-Rate", rate);
    const int len = (int)(samples * sizeof(int16_t));
    esp_err_t err = esp_http_client_open(http, len);
    if (err == ESP_OK) {
        // 少しずつ書く（30秒で約 1MB）
        const char *p = (const char *)pcm;
        for (int sent = 0; sent < len;) {
            int w = esp_http_client_write(http, p + sent, len - sent > 16384 ? 16384 : len - sent);
            if (w <= 0) {
                err = ESP_FAIL;
                break;
            }
            sent += w;
        }
    }
    if (err == ESP_OK) {
        esp_http_client_fetch_headers(http);
        int status = esp_http_client_get_status_code(http);
        if (status != 201) {
            ESP_LOGW(TAG, "voice: HTTP %d", status);
            err = status == 401 ? ESP_ERR_INVALID_STATE : ESP_FAIL;
        }
    }
    esp_http_client_cleanup(http);
    return err;
}
