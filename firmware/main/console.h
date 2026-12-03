// シリアルからの設定（Muse SDK の >sdk_token=… と同じ方式）
//   >gadget_token=mgd_…        → NVS に保存、@gadget_token ok を返して再起動
//   >wifi=<ssid>\t<pass>       → 覚えているネットワーク（8件まで）に足して先頭に置く、@wifi ok を返して再起動
//   >relay=<http(s)://…>       → NVS に保存、@relay ok を返して再起動
// 不正な行には @<名前> error <理由> を返す。Web Flasher はこの応答を待つ。
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void console_start(void);

#ifdef __cplusplus
}
#endif
