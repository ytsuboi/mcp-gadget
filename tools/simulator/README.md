# デバイスシミュレーター

実機（reTerminal Sticky）の代わりに relay と話す Python のプログラム。
手順は実機のファームと同じ（relay/README.md）。

- 電池モード（既定）: 起きる → 接続 → `hello` → `telemetry` → `config` を受け取る → 未適用の画像やステータス画面があれば処理して `ack`
  → `--stay` 秒は接続を保つ（使っている間。届いたものはすぐ処理する）→ `sleep {next_wake_s}` を送って切断（ディープスリープ）→ 起床間隔だけ眠る
- USB モード（`--usb`）: 接続を保ち、届くたびに処理して `ack`。30秒ごとに `ping`
- relay は画像を変換しないので、届いた画像をそのまま保存する。JPEG は `.jpg`、RGB565 は `row` の位置に置いた PNG（実機はここで展開・4階調化して描く）
- 画像が古い版なら（410）最新の版を取り直す。接続の失敗は指数バックオフで再試行し、401 なら止まる（終了コード 2）
- センサー値は作り物。USB 給電中は温度を高め・湿度を低めにする（自己発熱の再現）

## 使い方

```sh
cd tools/simulator
python3 -m venv .venv
.venv/bin/pip install -e '.[dev]'

# relay（別の端末で cd relay && npm run dev）にデバイスを登録してトークンを得る
curl -s localhost:8787/api/tokens -H "Authorization: Bearer $DEV_API_KEY" -d '{"name":"sim"}'

MGD_TOKEN=mgd_… .venv/bin/mcp-gadget-sim --once            # 1回だけ起床
MGD_TOKEN=mgd_… .venv/bin/mcp-gadget-sim --wake-interval 30 # 30秒ごとに起床
MGD_TOKEN=mgd_… .venv/bin/mcp-gadget-sim --usb --ack-delay 3
```

画像は `./out/latest.jpg`（RGB565 なら `latest.png`）と `./out/display-v<版>.jpg` に保存される（`--out` で変更）。

| オプション | 内容 |
|---|---|
| `--url` | relay の URL（既定 `http://localhost:8787`、環境変数 `MGD_RELAY_URL`） |
| `--token` | デバイストークン（環境変数 `MGD_TOKEN`） |
| `--usb` | USB 給電として接続を保つ |
| `--wake-interval` | 定期起床の間隔（秒）。relay の設定より優先 |
| `--stay` | 電池モードで、起きてから接続を保つ秒数（使っている間） |
| `--once` / `--wakes N` | 電池モードで起床する回数 |
| `--ack-delay` | `ack` までの秒数（展開と e-paper の書き換えにかかる時間の代わり） |
| `--no-ack` | `ack` を返さない |

## 試験

```sh
.venv/bin/pytest
```

`relay/` で `wrangler dev` を空いているポートで起動し（状態は一時ディレクトリ）、シミュレーターをつないで確かめる。
`draw_url` の取得先として、ローカルの HTTP サーバーも立てる。
Node.js と `relay/node_modules` が必要。relay は画像を展開しないので、試験用の JPEG はマーカーと大きさだけのもので足りる。
