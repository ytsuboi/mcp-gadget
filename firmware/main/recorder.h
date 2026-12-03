// 伝言の録音（AI ボタンを押している間）。PSRAM に 16kHz・16bit・モノラルで最大30秒ためる
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RECORDER_MAX_SECONDS 30

/** マイクを入れて録り始める（前に録ったものは捨てる） */
esp_err_t recorder_start(void);
/** recorder_start と同じだが、AI ボタンが離されたら自分で止まる（起動直後、ボタンを読めない間に使う） */
esp_err_t recorder_start_held(void);
/** 録るのをやめてマイクを切る */
void recorder_stop(void);
/** 録っている最中か */
bool recorder_active(void);
/** 30秒に達して自分で止まったか */
bool recorder_full(void);
/** 録った音（recorder_stop の後に読む） */
const int16_t *recorder_data(void);
size_t recorder_samples(void);

#ifdef __cplusplus
}
#endif
