# MCP gadget

A small e-paper screen your AI can draw on. Claude, ChatGPT, Gemini, Grok or a coding agent connects over MCP,
draws on a Seeed reTerminal and reads its temperature, humidity and battery. Hold a button to leave a voice message;
the relay transcribes it (Cloudflare Workers AI) so the AI can read it.

| Device | Screen | Notes |
|---|---|---|
| [reTerminal Sticky](https://www.seeedstudio.com/reTerminal-Sticky-p-6861.html) | 480x800, 4 grays | Touch screen: Wi-Fi can be set on the device |
| [reTerminal E1001](https://www.seeedstudio.com/reTerminal-E1001-p-6534.html) | 800x480, 4 grays | No touch: set the Wi-Fi in the Web Flasher. A full redraw takes about 2 seconds |
| [reTerminal E1002](https://www.seeedstudio.com/reTerminal-E1002-p-6533.html) | 800x480, 6 colors (Spectra 6) | No touch: set the Wi-Fi in the Web Flasher. A full redraw takes about 20 seconds |

AI から描ける、机の上の小さな e-paper です。日本語の説明は[下](#日本語)にあります。

```
AI app ──MCP (Streamable HTTP + OAuth 2.1)──▶ relay (Cloudflare Workers) ◀──WebSocket── reTerminal
```

- **firmware/**: ESP-IDF firmware for the reTerminal (draws JPEG or RGB565 on the panel, deep sleep, Wi-Fi settings)
- **relay/**: Cloudflare Workers + Durable Objects. The MCP server, GitHub sign-in, the device WebSocket, a guide page at `/`
  and a Web Flasher at `/flasher/`
- **tools/**: a device simulator, a serial setup script and the CJK font generator

> **Personal project, provided as is.** Not an official Seeed product and not supported by Seeed.
> Issues are welcome, but there is no promise of a reply or a fix.
> Installing the firmware replaces the device's factory firmware.

## Try it

A trial relay runs at **https://relay.mcp-gadget.workers.dev/** (no warranty; it may change or stop without notice).
Its guide page explains how to flash the device in Chrome or Edge and how to add the MCP server to each AI app.
You need a GitHub account to sign in.

If you want to keep using it, run your own relay (below).

## Run your own relay

Everything fits in Cloudflare's free plan, and the browser is all you need:

[![Deploy to Cloudflare](https://deploy.workers.cloudflare.com/button)](https://deploy.workers.cloudflare.com/?url=https://github.com/ytsuboi/mcp-gadget/tree/main/relay)

Create a GitHub OAuth app first (redirect URI `<your relay>/callback`); the button asks for its ID and secret and for
`ALLOWED_USERS` (your GitHub user name). Step by step, deploying from the command line instead, updating and troubleshooting:
**[SELF-HOSTING.md](SELF-HOSTING.md)**.

Details of the relay itself: [relay/README.md](relay/README.md).

## Firmware

`relay/public/flasher/firmware/` holds builds that were tested on a real Sticky, E1001 and E1002, so the Web Flasher works without
building anything. The version is in each `manifest.json`; the checksums are in `SHA256SUMS`. To build it yourself (ESP-IDF v6.0.3):

```sh
cd firmware
idf.py build                  # Sticky
idf.py -B build-e1001 -D SDKCONFIG=build-e1001/sdkconfig -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.e1001" build
idf.py -B build-e1002 -D SDKCONFIG=build-e1002/sdkconfig -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.e1002" build
idf.py -p <port> flash        # or use "Your own build" in the Web Flasher
```

Then send the settings with the Web Flasher ("Send settings") or `tools/sticky_setup.py`. See [firmware/README.md](firmware/README.md).

## Using it in a product

If you want to build on this for a product or a service, fork it and run it on your own repository and Cloudflare account.
Don't point a product at the trial relay.

## License

Apache License 2.0 (see [LICENSE](LICENSE)). Third-party parts and their licenses are listed in [NOTICE](NOTICE).

© 2026 Yoshihiro TSUBOI at Seeed K.K.

---

## 日本語

Claude、ChatGPT、Gemini、Grok やコーディングエージェントから MCP で、Seeed reTerminal の e-paper に絵や文字を描き、
温湿度と電池を読みます。ボタンを押しながら話すと伝言を残せます。relay が文字に起こし（Cloudflare の Workers AI）、AI が読めます。

- **reTerminal Sticky**: 480x800、4階調。タッチがあり、Wi-Fi は本体でも設定できます。
- **reTerminal E1001**: 800x480、4階調。タッチがないので、Wi-Fi は Web Flasher で設定します。全面の書き換えは約2秒です。
- **reTerminal E1002**: 800x480、6色（Spectra 6）。タッチがないので、Wi-Fi は Web Flasher で設定します。全面の書き換えに約20秒かかります。

> **個人のプロジェクトで、現状のまま提供します。** Seeed の公式の製品ではなく、Seeed のサポートもありません。
> Issues は歓迎しますが、返事や対応は約束しません。ファームを書き込むと、デバイスの工場出荷のファームは消えます。

- **試す**: お試し用の relay が **https://relay.mcp-gadget.workers.dev/** にあります（保証なし、予告なく変更・停止することがあります）。
  案内ページに、Chrome か Edge での書き込みと、AI ごとのつなぎ方があります。ログインには GitHub のアカウントが要ります。
- **続けて使う**: 自分の Cloudflare（無料プランで足ります）に relay を立ててください。手順は [SELF-HOSTING.md](SELF-HOSTING.md#自分の-relay-を立てる) にあります。
  Deploy to Cloudflare ボタンで、ブラウザだけで立てられます。`ALLOWED_USERS` に自分の GitHub のユーザー名を入れれば、自分だけが使えます。
- **ファーム**: `relay/public/flasher/firmware/` に、Sticky、E1001、E1002 の実機で確かめたものを置いています。自分でビルドする手順は firmware/README.md にあります。
- **製品で使う**: フォークして、自分たちのリポジトリと Cloudflare で運用してください。お試しの relay を前提にしないでください。
