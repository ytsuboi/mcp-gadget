# relay

Cloudflare Workers + Durable Objects（SQLite）で動く relay。

表示は Muse の Sticky 版と同じ方式（5章）。relay は画像を描かず、変換もしない。
エージェントが渡した JPEG（または RGB565）を預かり、デバイスがそれを取得して、展開・縮小・4階調化して描く。

`/mcp` と `/api` は OAuth 2.1 のアクセストークンで守る（MCP の認可の仕様どおり。`@cloudflare/workers-oauth-provider`）。
ユーザーは GitHub でログインする。手元の開発では `DEV_API_KEY` も使える（下の「認証」）。

## 使い方

```sh
npm install
cp .dev.vars.example .dev.vars   # DEV_API_KEY、GitHub OAuth アプリの ID と secret を入れる
npm test                         # vitest（Workers ランタイム上で実行）
npm run typecheck
npm run dev                      # http://localhost:8787
npm run deploy                   # 本番。secret: GITHUB_CLIENT_ID、GITHUB_CLIENT_SECRET（DEV_API_KEY は本番に設定しない）
```

## 設定

- **relay の URL**: 受け取ったリクエストのオリジンを使う（OAuth の issuer、保護リソース、GitHub の戻り先 `<URL>/callback`）。
  別の URL にしたいときだけ `PUBLIC_URL` を設定する
- **KV**（`OAUTH_KV`）: `wrangler.jsonc` に id を書かない。最初の `wrangler deploy` で作られ、以後はデプロイ済みの Worker のものを引き継ぐ
- **`ALLOWED_USERS`**（secret）: ログインできる GitHub のユーザー名（カンマ区切り）。空か `*` なら誰でも。
  vars に置くとダッシュボードでの変更が次のデプロイで戻るので secret にした。Deploy to Cloudflare ボタンはデプロイのときに聞く（`.dev.vars.example`）
  自分だけで使う relay なら、自分のユーザー名を入れる
- **secret**: `GITHUB_CLIENT_ID`、`GITHUB_CLIENT_SECRET`（GitHub の OAuth アプリ。コールバック URL は `<relay の URL>/callback`）

## AI につなぐ

どの AI でも、`<relay の URL>/mcp` を MCP サーバー（カスタムコネクタ）として足し、relay の同意画面で許可して GitHub でログインする。
AI ごとの手順と、何ができるか（プランごとの違い）は、relay のトップの案内ページ（`public/index.html`）に書いてある。

各クライアントの OAuth の登録の方式（2026-11-30 に確かめた）:

| クライアント | 登録 | 名乗り（User-Agent） |
|---|---|---|
| Claude（claude.ai、デスクトップアプリ） | CIMD（`claude.ai`） | `Claude-User`、`python-httpx` |
| Claude Code | CIMD（`claude.ai`） | `claude-code/…` |
| Codex CLI | CIMD（`chatgpt.com`） | `codex-mcp-client/…`、`openai-mcp/1.0.0 (Codex)` |
| ChatGPT | CIMD（`chatgpt.com`） | `openai-mcp/1.0.0` |
| Gemini | DCR | `Google` |
| Grok | DCR（送り先 `grok.com`、2026-12-02） | 未確認 |

CIMD のクライアントは、同意画面に発行元が出る。DCR のクライアントは名前が本人の申告なので、「確かめられていない」と注意を出す。

## 認証

- **OAuth 2.1**（MCP クライアント、管理 API）: 認可サーバーと保護リソースを relay 1つで兼ねる。保護リソースは relay のオリジン全体
  （relay の URL。`/mcp` と `/api` の両方）。
  - `/.well-known/oauth-authorization-server`、`/.well-known/oauth-protected-resource`: メタデータ
  - `/oauth/register`: クライアント登録（DCR）。URL の client_id（Client ID Metadata Document）にも対応
  - `/authorize`: 同意画面（クライアントの名前、発行元、トークンの送り先）→ 承認なら GitHub へ
  - `/callback`: GitHub から戻る。コードをサーバー側で交換して、ユーザーID `gh<GitHub のユーザーID>` で認可を終える
  - `/oauth/token`: 認可コード（PKCE S256 必須）とリフレッシュトークン。アクセストークン1時間、リフレッシュトークン30日
  - トークンのない `/mcp`・`/api` は 401 と `WWW-Authenticate: Bearer resource_metadata="…"`
  - GitHub に求める権限は公開プロフィールだけ。GitHub のトークンは保存しない
- **DEV_API_KEY**（開発用）: `Authorization: Bearer <DEV_API_KEY>` を `DEV_USER_ID`（既定 `dev`）として通す。secret が設定されているときだけ有効。本番には設定しない（2026-11-30 に消した）
- **デバイス**: `/device`、`/device/image/:v`、`/device/voice` はデバイストークン（`mgd_<userId>_…`）、`/upload/…` は1回限りの URL。OAuth は使わない

## MCP ツール

| ツール | 対応する Muse のコマンド | 内容 |
|---|---|---|
| `list_devices` | なし | デバイス一覧 |
| `draw_url` | `display.draw_url` | URL の画像を描く（`url`、`row`）。relay が呼ばれた時点で取得して預かる |
| `get_upload_url` | なし | 1回限り・10分で失効するアップロード用 URL を発行 |
| `draw_upload` | `display.draw_file` | アップロードした画像を描く（`upload_id`、`row`） |
| `show_status_screen` | `display.show_animation` | 画像を消してステータス画面に戻す |
| `read_sensors` | `sensors.read` | 温度・湿度（補正後の `value` と `raw`、`age_s`） |
| `device_status` | `device.health` | 電池、RSSI、ファーム版数、オンラインか、次の起床予定、画面の中身、未適用の表示 |
| `read_voice_messages` | なし | 伝言（AI ボタンを押している間の録音）を新しい順に。書き起こし（Workers AI の Whisper）と、WAV のダウンロード用 URL |

結果の `status` は `applied`（描き終えた）/ `sent`（送ったが ack なし）/ `queued`（寝ている。`expected_apply_at` に目安）。

## 画像

- **ベースラインのカラー JPEG**（プログレッシブ不可、グレースケール不可。白黒の絵でも RGB で保存する）か、**加工していない RGB565**（上位バイトが先、1行960バイト）。PNG は断る
- 先頭が `FF D8` なら JPEG、それ以外は RGB565 とみなす（Muse と同じ）
- JPEG はデバイスが、幅480以内かつ描き始める行から下に収まるまで 1/2・1/4・1/8 と縮め（切り捨て）、横方向の中央に置く。8分の1でも収まらないものは断る（Muse の `draw_jpeg` と同じ判定）。結果の `image.scale` に倍率を返す
- `row` は描き始める行。省略時は JPEG を縦方向の中央、RGB565 は0行目。RGB565 が画面の下にはみ出すものは断る
- 1.5MB まで（Durable Object の SQLite の1行2MBより下げている）
- `draw_url`: http / https のみ。リダイレクトは3回まで、http と https をまたがない。20秒で打ち切る
- アップロード: PUT の時点で形式を確かめ、だめなら 415 と理由を返す。未使用のアップロードは1ユーザー5件まで、期限切れはアラームで消す

## 伝言（録音）

- Sticky の AI ボタンを0.5秒以上押し続けると録音し、離すと送る（30秒まで）。短く押すと、今までどおり画像を消す
- relay は WAV にして預かり、Workers AI の Whisper（`@cf/openai/whisper-large-v3-turbo`）で書き起こす。`wrangler.jsonc` の `ai` バインディングが要る
- 書き起こしを文字で返すのは、AI のアプリの多くがツールの結果の音声をモデルに渡さず、聞けないまま作り話をすることがあるため。
  結果には「機械の書き起こしで誤りがありうる。書き起こしがなければ推測しないこと」と書き添える
- Workers AI の無料の枠は1日 10,000 Neuron（Whisper は音声1分あたり約47）。超えると書き起こしが失敗し、`transcript_status` が `failed` になる
- 試験では Workers AI を呼ばず、`STT_FAKE_TEXT`（`vitest.config.ts`）の文を返す

## エンドポイント

| パス | 内容 |
|---|---|
| `POST /mcp` | MCP（Streamable HTTP、JSON 応答のみ・セッションなし）。`GET` は 405。OAuth のアクセストークンが要る |
| `GET /device` | デバイスの WebSocket。`Authorization: Bearer mgd_…` |
| `GET /device/image/:version` | デバイスが画像を取得（同じトークン）。預かったものをそのまま返す。古い版は 410 と `current_version` |
| `PUT /upload/:userId/:uploadId?k=…` | 画像アップロード（`get_upload_url` が発行した URL） |
| `POST /device/voice` | デバイスが伝言を送る（同じトークン）。16kHz・16bit・モノラルの PCM、`X-Sample-Rate: 16000`、0.3〜30秒。デバイスごとに新しい5件を残す |
| `GET /voice/:userId/:id?k=…` | 伝言の音声（WAV）。`read_voice_messages` が返す URL |
| `GET/POST /authorize`、`GET /callback` | ログイン（同意画面と GitHub） |
| `POST /oauth/register`、`POST /oauth/token` | OAuth のクライアント登録とトークン |
| `POST /api/tokens` `{name}` | デバイスを登録してトークンを発行（トークンはこの応答でしか見られない）。以下 `/api` は OAuth のアクセストークンが要る |
| `GET /api/devices` | デバイス一覧 |
| `GET /api/devices/:id` | デバイスの状態 |
| `PATCH /api/devices/:id/config` | `wake_interval_s`、`temp_offset_c`、`rh_offset` |
| `DELETE /api/devices/:id` | デバイス削除（トークン無効化、接続中なら切断） |
| `DELETE /api/account` | このユーザーのデータをすべて削除 |

## デバイスとのメッセージ

デバイス → relay

- `hello {fw, board, caps}`
- `telemetry {temp_c_raw, rh_raw, battery_pct, battery_mv, charging, usb_powered, rssi, ts}`
- `ack {version}`: 画像を描き終えた / ステータス画面に戻した
- `screen {image_version | null}`: 画面の中身が変わった（タップで画像を消したなど）
- `sleep {next_wake_s}`: Wi-Fi を切ってディープスリープに入る。次の定期起床までの秒数
- `ping`（`pong` が返る。DO を起こさない）

relay → デバイス

- `config {name, wake_interval_s, temp_offset_c, rh_offset}`（`name` はステータス画面に出すデバイス名）
- `display {version, image_url, format, row}`: `image_url` は `/device/image/<version>`。`format` は `jpeg` / `rgb565`
- `show_status_screen {version}`
- `error {error}`

動き

- `hello` を受けると `config` を返し、未適用のものがあれば `display` か `show_status_screen` を送る
- 接続中のデバイスにはすぐ送り、`ACK_WAIT_MS`（既定30秒。Muse の `draw_url` は60秒待つ）だけ `ack` を待つ
- 同じデバイスが再接続すると古い接続は 4000 で閉じる。削除されたら 4001、レート超過は 4008

## 制限（仮の値）

- デバイス: 1ユーザー10台、1台あたり1分30メッセージ・10分20接続、1メッセージ 2KB
- ツール呼び出し: 1ユーザー1分60回
- レート制限は DO のメモリ上なので、DO が退避されるとリセットされる
- Durable Object の中ではタイマーを残さない（`AbortSignal.timeout` などが残っていると DO が休めない）
