// 試験用の画像。relay は画像を展開しないので、マーカーと大きさだけを持つ JPEG で足りる。
// vitest.config.ts（Node 側の outboundService）とテスト（Workers 側）の両方から使う。

/** SOI、SOF（既定はベースライン SOF0）、EOI だけの JPEG */
export function fakeJpeg(width: number, height: number, sof = 0xc0, padding = 0, components = 3): Uint8Array {
  const app = padding > 0 ? [0xff, 0xe0, ((padding + 2) >> 8) & 0xff, (padding + 2) & 0xff, ...new Array(padding).fill(0)] : [];
  return new Uint8Array([
    0xff, 0xd8,
    ...app,
    0xff, sof, 0x00, 0x11, 0x08, height >> 8, height & 0xff, width >> 8, width & 0xff, components,
    0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01,
    0xff, 0xd9,
  ]);
}

export const PNG_HEADER = new Uint8Array([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 0]);

/** 加工していない RGB565（480画素 × rows 行） */
export function rgb565(rows: number): Uint8Array {
  return new Uint8Array(rows * 960).fill(0xff);
}

/** テスト用の外部サーバー（images.test）。miniflare の outboundService から呼ぶ */
export function imageServer(req: Request): Response {
  const u = new URL(req.url);
  if (u.hostname !== "images.test") return new Response("no network in tests", { status: 502 });
  // Wikimedia などは User-Agent のないリクエストを 403 で断る。それに合わせる
  if (!req.headers.get("User-Agent")) return new Response("forbidden: set a User-Agent", { status: 403 });
  switch (u.pathname) {
    case "/screen.jpg":
      return new Response(fakeJpeg(480, 800), { headers: { "Content-Type": "image/jpeg" } });
    case "/wide.jpg":
      return new Response(fakeJpeg(4000, 100), { headers: { "Content-Type": "image/jpeg" } });
    case "/progressive.jpg":
      return new Response(fakeJpeg(480, 800, 0xc2), { headers: { "Content-Type": "image/jpeg" } });
    case "/gray.jpg":
      return new Response(fakeJpeg(480, 800, 0xc0, 0, 1), { headers: { "Content-Type": "image/jpeg" } });
    case "/image.png":
      return new Response(PNG_HEADER, { headers: { "Content-Type": "image/png" } });
    case "/raw.rgb565":
      return new Response(rgb565(100));
    case "/big.jpg":
      return new Response(fakeJpeg(480, 800, 0xc0, 60000).slice(0, 10) as unknown as BodyInit, {
        headers: { "Content-Length": String(2 * 1024 * 1024) },
      });
    case "/redirect":
      return new Response(null, { status: 302, headers: { Location: "/screen.jpg" } });
    case "/redirect-https":
      return new Response(null, { status: 302, headers: { Location: "https://images.test/screen.jpg" } });
    case "/loop":
      return new Response(null, { status: 302, headers: { Location: "/loop" } });
    default:
      return new Response("not found", { status: 404 });
  }
}

/**
 * テスト用の GitHub（OAuth のトークン交換と /user）。miniflare の outboundService から呼ぶ。
 * 認可コード "gh-code-<数字>" をアクセストークン "gho_<数字>" に替え、/user はその数字をユーザーIDとして返す
 */
export async function githubServer(req: Request): Promise<Response | null> {
  const u = new URL(req.url);
  if (u.hostname === "github.com" && u.pathname === "/login/oauth/access_token" && req.method === "POST") {
    const form = new URLSearchParams(await req.text());
    const m = /^gh-code-(\d+)$/.exec(form.get("code") ?? "");
    const ok =
      form.get("client_id") === "test-gh-client" &&
      form.get("client_secret") === "test-gh-secret" &&
      form.get("redirect_uri") === "https://relay.test/callback" &&
      (form.get("code_verifier") ?? "").length >= 43;
    if (!m || !ok) return Response.json({ error: "bad_verification_code" });
    return Response.json({ access_token: `gho_${m[1]}`, token_type: "bearer", scope: "" });
  }
  if (u.hostname === "api.github.com" && u.pathname === "/user") {
    const m = /^Bearer gho_(\d+)$/.exec(req.headers.get("Authorization") ?? "");
    if (!m || !req.headers.get("User-Agent")) return new Response("unauthorized", { status: 401 });
    return Response.json({ id: Number(m[1]), login: `user${m[1]}` });
  }
  return null;
}
