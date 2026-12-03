import { cloudflareTest } from "@cloudflare/vitest-plugin";
import { defineConfig } from "vitest/config";
import { githubServer, imageServer } from "./test/fixtures";

export default defineConfig({
  plugins: [
    cloudflareTest({
      wrangler: { configPath: "./wrangler.jsonc" },
      // Workers AI（伝言の書き起こし）は本物を呼ばない。試験では STT_FAKE_TEXT の決まった文を返す（src/voice.ts）
      remoteBindings: false,
      miniflare: {
        bindings: { DEV_USER_ID: "dev",
          DEV_API_KEY: "test-key",
          ACK_WAIT_MS: "300",
          // PUBLIC_URL は空にする（.dev.vars の値を消す）: relay の URL をリクエスト（https://relay.test）から割り出すのを試す
          PUBLIC_URL: "",
          GITHUB_CLIENT_ID: "test-gh-client",
          GITHUB_CLIENT_SECRET: "test-gh-secret",
          STT_FAKE_TEXT: "明日の朝七時に、加湿器の水を足しておいてください。",
        },
        // GitHub（OAuth のログイン）と、draw_url が取りに行く外部の画像（images.test）
        outboundService: async (req: Request) => (await githubServer(req)) ?? imageServer(req),
      },
    }),
  ],
});
