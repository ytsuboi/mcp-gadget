# firmware

Seeed reTerminal Sticky 用のファーム。ESP-IDF v6.0.3。
reTerminal E1001 / E1002 向けにもビルドできる（E1002 は 2026-12-01、E1001 は 2026-12-06 に実機で確認。下の「ボード」）。

Muse の Sticky 版ファームと同じ動きをする（画面はデバイスが描き、画像は JPEG / RGB565 を取得してデバイスで4階調にする）。
Muse との通信の代わりに relay と WebSocket で話す（relay/README.md）。

**実機ではまだ動かしていない。** ビルドが通ることまで確かめている。

## ビルドと書き込み

```sh
. ~/esp/esp-idf-v6/export.sh
idf.py build
idf.py -p /dev/cu.usbserial-XXXX flash monitor
```

### ボード

既定は Sticky。E1001 と E1002 は、ボードごとの設定を重ねて、別のディレクトリにビルドする:

```sh
idf.py -B build-e1001 -D SDKCONFIG=build-e1001/sdkconfig -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.e1001" build
idf.py -B build-e1002 -D SDKCONFIG=build-e1002/sdkconfig -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.e1002" build
```

| | Sticky | E1001 | E1002 |
|---|---|---|---|
| 画面 | 480x800 の縦長、4階調（FreeInk） | 800x480 の横長、4階調（UC8179、`epd_uc8179.c`） | 800x480 の横長、6色（Spectra 6、`epd_spectra6.c`、書き換え約20秒、全面が点滅する） |
| AI ボタン | AI | 緑 | 緑 |
| 最後の画像に戻す | 画面の「Show last image」 | Up（左の白）のボタン | Up（左の白）のボタン |
| 伝言の録音中・送信 | 画面に出す | LED（背面）とブザー | LED（背面）とブザー |
| 電池 | BQ27220 | 電圧から見積もる | 電圧から見積もる |

E1001 / E1002 にはタッチがないので、設定画面は出せない。Wi-Fi は Flasher かシリアル（`>wifi=`）で設定する
（Flasher では「すべてのシリアルポートを出す」にチェックを入れ、CH340 の `USB Serial` を選ぶ）。
速い書き換えがないので、書き換えを減らしている: 同じ絵なら書き換えない、ステータス画面の上の行（Wi-Fi、電池）は状態が変わったときだけ新しくする、
起床後は眠る前と同じ状態なら描き直さない、伝言の録音中は画面を書き換えない（録り始めに「ピッ」、送れたら「ピピッ」、送れなかったら低い音）。
E1002 のディザの6色は、実機のパネルを写真で測った値（`screen.cpp` の `INKS`）。
ステータス画面の配置は `tools/uirender` で Mac で描いて確かめられる。

書き込むと Seeed の工場出荷ファームが消える。先にバックアップを取る:

```sh
python -m esptool --chip esp32s3 -p PORT read-flash 0 ALL sticky-factory.bin
```

## 設定（シリアル、115200bps）

Web Flasher が送るのと同じ行を、シリアルモニターから送っても設定できる。保存すると再起動する。

```
>relay=https://relay.example.com      → @relay ok
>wifi=<SSID><TAB><パスワード>          → @wifi ok
>gadget_token=mgd_…                   → @gadget_token ok
```

トークンは relay の `POST /api/tokens` で発行する（relay/README.md）。`idf.py menuconfig` の MCP gadget で relay の URL の既定値も決められる。

## 動き

| 状態 | 動き |
|---|---|
| USB 給電中 | 接続を保つ。表示はすぐ描く |
| 電池・使っている | 接続を保つ（Wi-Fi はモデムスリープ）。最後の操作から120秒で画面を休ませ（タッチを読まない）、さらに120秒で `sleep` を送ってディープスリープ |
| 定期起床 | 接続して `hello` とテレメトリを送り、預けられた表示を描いて、静かになったらすぐ眠る |
| ボタン / USB で起床 | 接続して預けられた表示を描き、「使っている」状態になる |

「使っている」間に画面を休ませるまでの時間は、設定画面の Sleep（既定2分、Never なら休ませない）。

- ディープスリープから起こすもの: タイマー（`config.wake_interval_s`）、ボタン（GPIO4/5/6、ext1 の Low）、USB 給電（GPIO9、ext0 の High）
- 温湿度は無線をオンにする前に測る（自己発熱を避ける）
- 画像は画面のどこかをタップするか AI ボタンで消え、ステータス画面に戻る（relay に `screen {image_version: null}` を送る）
- ステータス画面を左へスワイプすると設定画面（Muse と同じ。右へスワイプか戻るボタンで戻る）
  - Wi-Fi: 周りを探して一覧から選ぶ、パスワードは画面のキーボード、隠れた SSID は「Other network...」。
    覚えるのは8件まで（2回タップで忘れる）。参加すると再起動せずに Wi-Fi と relay の接続をつなぎ直す
  - Sleep: 画面を休ませるまでの時間（Never / 30秒 / 1分 / 2分 / 5分 / 10分）と「Sleep now」
  - Battery: 残量、電圧、充電中か、給電
  - Power off: 電源を切る（USB 給電中は切れない）。電源ボタン（AI）を約3秒押すと入る（ファームが電源保持のラッチを立てるまで押し続ける必要がある）
- Wi-Fi は、最後に使ったネットワークを先に試し、だめなら周りにある覚えているものを強い順に試す。シリアルの `>wifi=` は覚えているものの先頭に足す
- 画面が休んでいるときの最初のボタンは起こすだけ

## ファイル

| ファイル | 内容 |
|---|---|
| `main/app_main.cpp` | 起動、電源の状態遷移、メッセージの処理 |
| `main/board_sticky.c` | Sticky: ピン、ボタン、USB 検出、電池（BQ27220）、SHT40、タッチ（GT911）、マイク、ディープスリープ |
| `main/board_e100x.c` | E1001 / E1002: ピン、ボタン、電池（ADC）、SHT4x、マイク、ディープスリープ |
| `main/epd_uc8179.c`、`main/epd_spectra6.c` | E1001 / E1002 のパネル（Muse SDK から） |
| `main/recorder.c` | 伝言の録音（AI ボタンを押している間） |
| `main/screen.cpp` | パネルとフレームバッファ、JPEG の展開（ROM の TJpgDec）、ディザリング、4階調表示（FreeInk） |
| `main/link.c` | relay との WebSocket と画像の取得 |
| `main/net.c` | Wi-Fi と覚えているネットワーク（8件、NVS） |
| `main/ui/ui_pages.cpp` | ステータス画面と設定画面（FreeInk だけに依存し、ホストでも描ける） |
| `main/ui/ui.cpp` | タッチのタスクと画面のタスク、ページと本体の間の窓口（`ui_env.h` の実装） |
| `main/settings.c` | NVS（トークン、relay の URL、Sleep）と RTC メモリ（relay からの設定、画面の状態） |
| `main/console.c` | シリアルからの設定 |
| `main/fonts/` | CJK フォント（Noto Sans CJK JP を 24px のビットマップにしたもの）と、それを FreeInk で読む部分（fonts/README.md） |

ステータス画面の英数字は FreeInk 内蔵の Noto Sans（24px）で、それにない文字（かな、漢字、全角、ハングル、Latin-1、記号）は
Noto Sans CJK JP の 24px で描く。日本語・中国語・韓国語を表示できる。フォントは `tools/fontgen/build.sh` で作る。
Muse は Unifont 16px を使っているが、見た目を優先してこちらにした。

Muse SDK（Apache-2.0）から流用した部分と、FreeInk（MIT）については NOTICE を参照。

## 未対応・未確認

- 実機での動作（パネル、タッチ、電池ゲージ、ディープスリープからの起床、電流）
- 設定画面は実機で未確認（ホストで描いた画面のみ確認）。タッチの座標、速い書き換えの見え方、Wi-Fi の参加とつなぎ直し
- USB 給電中の GPIO9 は約2.5V で、High の判定の下限に近い
- E1002 は 2026-12-01 に実機で確かめた: ボタンの割り当て（緑 GPIO3、左の白 GPIO5、右の白 GPIO4）、パネルの向き、6色、
  マイクと伝言、SHT4x、電池の電圧、ボタンでのディープスリープからの起床。
- E1001 は 2026-12-06 に実機で確かめた: 4階調の画像（全面の書き換え約2.2秒）、ステータス画面、Flasher からの設定、温湿度、
  緑のボタンでの伝言（ブザーと LED）、Up のボタンで最後の画像に戻す。録音の知らせ方は E1002 と同じ（画面に出さない）。
  CH340 は 921600bps の読み出しで崩れた（esptool の read-flash は 115200bps で通った）
  USB 給電を知るピンが分からないので、常に電池とみなして眠る（USB でつないでいても眠る）
- 「最後の画像」はデバイスの RTC メモリで覚えるので、書き込みや電源の入れ直しの後は戻せない（Sticky も同じ）。
  relay が hello への返事で最後の画像の版を伝えれば戻せる
