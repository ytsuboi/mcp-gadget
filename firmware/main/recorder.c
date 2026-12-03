#include "recorder.h"

#include <stdatomic.h>
#include "board.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "recorder";

#define MAX_SAMPLES (RECORDER_MAX_SECONDS * BOARD_MIC_RATE)
#define CHUNK 512                     // 32ms
#define SKIP_SAMPLES (BOARD_MIC_RATE / 10) // マイクを入れた直後の 0.1 秒は捨てる（電源が落ち着くまでの雑音）

static int16_t *s_buf;
static size_t s_len;
static atomic_bool s_run, s_active, s_full, s_until_release;
static bool s_normalized; // 今の録音を整えたか（recorder_stop で1回だけ）
static SemaphoreHandle_t s_done;

static void record_task(void *arg)
{
    (void)arg;
    static int16_t chunk[CHUNK];
    size_t skipped = 0;
    while (atomic_load(&s_run)) {
        if (atomic_load(&s_until_release) && !(board_buttons() & BOARD_BTN_AI)) break;
        size_t n = board_mic_read(chunk, CHUNK, 200);
        if (!n) continue;
        size_t from = 0;
        if (skipped < SKIP_SAMPLES) {
            size_t k = SKIP_SAMPLES - skipped < n ? SKIP_SAMPLES - skipped : n;
            skipped += k;
            from = k;
        }
        for (size_t i = from; i < n && s_len < MAX_SAMPLES; i++) s_buf[s_len++] = chunk[i];
        if (s_len >= MAX_SAMPLES) {
            atomic_store(&s_full, true);
            break;
        }
    }
    board_mic_stop();
    atomic_store(&s_active, false);
    xSemaphoreGive(s_done);
    vTaskDelete(NULL);
}

static esp_err_t start(bool until_release)
{
    if (atomic_load(&s_active)) return ESP_ERR_INVALID_STATE;
    atomic_store(&s_until_release, until_release);
    if (!s_buf) {
        s_buf = heap_caps_malloc(MAX_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        s_done = xSemaphoreCreateBinary();
        if (!s_buf || !s_done) return ESP_ERR_NO_MEM;
    }
    s_len = 0;
    s_normalized = false;
    atomic_store(&s_full, false);
    xSemaphoreTake(s_done, 0); // 30秒で自分で止まったときの合図が残っていれば捨てる
    esp_err_t err = board_mic_start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mic: %s", esp_err_to_name(err));
        return err;
    }
    atomic_store(&s_run, true);
    atomic_store(&s_active, true);
    if (xTaskCreatePinnedToCore(record_task, "rec", 4096, NULL, 6, NULL, 1) != pdPASS) {
        atomic_store(&s_run, false);
        atomic_store(&s_active, false);
        board_mic_stop();
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "recording%s", until_release ? " until the AI button is released" : "");
    return ESP_OK;
}

esp_err_t recorder_start(void)
{
    return start(false);
}

esp_err_t recorder_start_held(void)
{
    return start(true);
}

/**
 * 録った音を整える。PDM マイクの音は一定のずれ（DC、約1500）の上に小さく乗っている（2026-12-01 に実機で約 -32 dBFS）。
 * ずれを引き、ピークが -3 dBFS になるまで上げる（最大16倍。雑音だけのときに上げすぎない）
 */
static void normalize(void)
{
    if (!s_len) return;
    int64_t sum = 0;
    for (size_t i = 0; i < s_len; i++) sum += s_buf[i];
    const int32_t dc = (int32_t)(sum / (int64_t)s_len);
    int32_t peak = 1;
    for (size_t i = 0; i < s_len; i++) {
        int32_t v = s_buf[i] - dc;
        if (v < 0) v = -v;
        if (v > peak) peak = v;
    }
    const int32_t target = 23197; // -3 dBFS
    int32_t gain_q8 = target * 256 / peak; // 8bit の小数
    if (gain_q8 > 16 * 256) gain_q8 = 16 * 256;
    for (size_t i = 0; i < s_len; i++) {
        int32_t v = ((s_buf[i] - dc) * gain_q8) >> 8;
        s_buf[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    ESP_LOGI(TAG, "dc %ld, peak %ld, gain x%.1f", (long)dc, (long)peak, gain_q8 / 256.0);
}

void recorder_stop(void)
{
    if (atomic_load(&s_active)) {
        atomic_store(&s_run, false);
        xSemaphoreTake(s_done, pdMS_TO_TICKS(1000));
    } else if (!s_len) {
        return;
    }
    // 30秒で自分で止まったときも、ここで整える
    if (!s_normalized) {
        normalize();
        s_normalized = true;
    }
    ESP_LOGI(TAG, "recorded %u ms", (unsigned)(s_len * 1000 / BOARD_MIC_RATE));
}

bool recorder_active(void)
{
    return atomic_load(&s_active);
}

bool recorder_full(void)
{
    return atomic_load(&s_full);
}

const int16_t *recorder_data(void)
{
    return s_buf;
}

size_t recorder_samples(void)
{
    return s_len;
}
