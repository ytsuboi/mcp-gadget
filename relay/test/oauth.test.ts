// OAuth 2.1（MCP の認可）と GitHub でのログイン。GitHub は test/fixtures.ts の githubServer が代わりに応える
import { exports } from "cloudflare:workers";
import { describe, expect, it } from "vitest";

const BASE = "https://relay.test";
const CLIENT_REDIRECT = "https://client.example/cb";

function fetchRelay(path: string, init: RequestInit = {}): Promise<Response> {
  // リダイレクトは追わない（追うと GitHub やクライアントの URL のパスが relay に届いてしまう）
  return exports.default.fetch(new Request(path.startsWith("http") ? path : BASE + path, { redirect: "manual", ...init }));
}

/** レスポンスの Set-Cookie を、次のリクエストの Cookie にする */
function cookiesOf(res: Response): string {
  return res.headers
    .getSetCookie()
    .map((c) => c.split(";")[0])
    .join("; ");
}

function b64url(bytes: Uint8Array): string {
  return btoa(String.fromCharCode(...bytes)).replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/, "");
}

async function pkce(): Promise<{ verifier: string; challenge: string }> {
  const verifier = b64url(crypto.getRandomValues(new Uint8Array(32)));
  const challenge = b64url(new Uint8Array(await crypto.subtle.digest("SHA-256", new TextEncoder().encode(verifier))));
  return { verifier, challenge };
}

async function register(): Promise<string> {
  const res = await fetchRelay("/oauth/register", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({
      client_name: "Test <client>",
      redirect_uris: [CLIENT_REDIRECT],
      token_endpoint_auth_method: "none",
      grant_types: ["authorization_code", "refresh_token"],
      response_types: ["code"],
    }),
  });
  expect(res.status).toBe(201);
  return ((await res.json()) as { client_id: string }).client_id;
}

function authorizeUrl(clientId: string, challenge: string, state = "client-state"): string {
  const u = new URL("/authorize", BASE);
  u.searchParams.set("response_type", "code");
  u.searchParams.set("client_id", clientId);
  u.searchParams.set("redirect_uri", CLIENT_REDIRECT);
  u.searchParams.set("code_challenge", challenge);
  u.searchParams.set("code_challenge_method", "S256");
  u.searchParams.set("state", state);
  u.searchParams.set("scope", "mcp");
  u.searchParams.set("resource", BASE);
  return u.toString();
}

/** 同意画面を出す。handle と cookie を返す */
async function openConsent(clientId: string, challenge: string): Promise<{ html: string; handle: string; cookie: string }> {
  const res = await fetchRelay(authorizeUrl(clientId, challenge));
  expect(res.status).toBe(200);
  expect(res.headers.get("X-Frame-Options")).toBe("DENY");
  const html = await res.text();
  const handle = /name="handle" value="([^"]+)"/.exec(html)?.[1];
  expect(handle).toBeTruthy();
  return { html, handle: handle!, cookie: cookiesOf(res) };
}

function postConsent(handle: string, cookie: string, decision = "approve"): Promise<Response> {
  return fetchRelay("/authorize", {
    method: "POST",
    headers: { "Content-Type": "application/x-www-form-urlencoded", Cookie: cookie },
    body: new URLSearchParams({ handle, decision }),
  });
}

/** 同意 → GitHub → /callback まで進め、クライアントへの戻り先（認可コード入り）を返す */
async function signIn(clientId: string, challenge: string, githubId = 12345): Promise<URL> {
  const { handle, cookie } = await openConsent(clientId, challenge);
  const toGithub = await postConsent(handle, cookie);
  expect(toGithub.status).toBe(302);
  const gh = new URL(toGithub.headers.get("Location")!);
  expect(gh.origin + gh.pathname).toBe("https://github.com/login/oauth/authorize");
  expect(gh.searchParams.get("client_id")).toBe("test-gh-client");
  expect(gh.searchParams.get("redirect_uri")).toBe("https://relay.test/callback");
  expect(gh.searchParams.get("code_challenge_method")).toBe("S256");
  expect(gh.searchParams.get("scope")).toBeNull(); // 公開プロフィールだけ
  const state = gh.searchParams.get("state")!;
  const back = await fetchRelay(`/callback?code=gh-code-${githubId}&state=${encodeURIComponent(state)}`, {
    headers: { Cookie: cookiesOf(toGithub) },
  });
  expect(back.status).toBe(302);
  const to = new URL(back.headers.get("Location")!);
  expect(to.origin + to.pathname).toBe(CLIENT_REDIRECT);
  expect(to.searchParams.get("state")).toBe("client-state");
  return to;
}

async function exchange(params: Record<string, string>): Promise<{ status: number; body: any }> {
  const res = await fetchRelay("/oauth/token", {
    method: "POST",
    headers: { "Content-Type": "application/x-www-form-urlencoded" },
    body: new URLSearchParams(params),
  });
  return { status: res.status, body: await res.json() };
}

async function mcp(token: string, method: string, params?: unknown): Promise<Response> {
  return fetchRelay("/mcp", {
    method: "POST",
    headers: { Authorization: `Bearer ${token}`, "Content-Type": "application/json", Accept: "application/json, text/event-stream" },
    body: JSON.stringify({ jsonrpc: "2.0", id: 1, method, params }),
  });
}

describe("OAuth metadata", () => {
  it("publishes authorization server metadata with DCR and PKCE S256", async () => {
    const res = await fetchRelay("/.well-known/oauth-authorization-server");
    expect(res.status).toBe(200);
    const m = (await res.json()) as any;
    expect(m.issuer).toBe(BASE);
    expect(m.authorization_endpoint).toBe(`${BASE}/authorize`);
    expect(m.token_endpoint).toBe(`${BASE}/oauth/token`);
    expect(m.registration_endpoint).toBe(`${BASE}/oauth/register`);
    expect(m.code_challenge_methods_supported).toEqual(["S256"]);
    expect(m.grant_types_supported).toContain("refresh_token");
    expect(m.scopes_supported).toContain("mcp");
  });

  it("publishes protected resource metadata", async () => {
    const res = await fetchRelay("/.well-known/oauth-protected-resource");
    expect(res.status).toBe(200);
    const m = (await res.json()) as any;
    expect(m.resource).toBe(BASE);
    expect(m.authorization_servers).toEqual([BASE]);
  });

  it("answers /mcp and /api without a token with 401 and a resource_metadata challenge", async () => {
    for (const path of ["/mcp", "/api/devices"]) {
      const res = await fetchRelay(path, { method: path === "/mcp" ? "POST" : "GET", body: path === "/mcp" ? "{}" : undefined });
      expect(res.status, path).toBe(401);
      const www = res.headers.get("WWW-Authenticate") ?? "";
      expect(www, path).toContain("Bearer");
      expect(www, path).toContain(`resource_metadata="${BASE}/.well-known/oauth-protected-resource"`);
      await res.arrayBuffer();
    }
  });

  it("rejects unknown bearer tokens", async () => {
    const res = await mcp("not-a-token", "tools/list");
    expect(res.status).toBe(401);
    await res.arrayBuffer();
  });
});

describe("authorization code flow with GitHub sign-in", () => {
  it("shows an escaped consent page, signs in with GitHub, issues tokens, and serves MCP and the API", async () => {
    const clientId = await register();
    const { verifier, challenge } = await pkce();

    const consent = await openConsent(clientId, challenge);
    expect(consent.html).toContain("Test &#60;client&#62;"); // クライアントの名前はエスケープする
    expect(consent.html).not.toContain("Test <client>");
    expect(consent.html).toContain("client.example"); // トークンの送り先
    expect(consent.cookie).toMatch(/__Host-/);

    const back = await signIn(clientId, challenge);
    const code = back.searchParams.get("code")!;
    expect(back.searchParams.get("iss")).toBe(BASE);

    const tok = await exchange({
      grant_type: "authorization_code",
      code,
      redirect_uri: CLIENT_REDIRECT,
      client_id: clientId,
      code_verifier: verifier,
      resource: BASE,
    });
    expect(tok.status).toBe(200);
    expect(tok.body.token_type.toLowerCase()).toBe("bearer");
    expect(tok.body.access_token).toBeTruthy();
    expect(tok.body.refresh_token).toBeTruthy();

    const list = await mcp(tok.body.access_token, "tools/list");
    expect(list.status).toBe(200);
    expect(((await list.json()) as any).result.tools.map((t: any) => t.name)).toContain("draw_url");

    // デバイストークンには GitHub のユーザーID から作ったユーザーIDが入る
    const issued = await fetchRelay("/api/tokens", {
      method: "POST",
      headers: { Authorization: `Bearer ${tok.body.access_token}`, "Content-Type": "application/json" },
      body: JSON.stringify({ name: "oauth sticky" }),
    });
    expect(issued.status).toBe(201);
    const device = (await issued.json()) as { device_id: string; token: string };
    expect(device.token).toMatch(/^mgd_gh12345_[0-9a-f]{64}$/);
    const devices = await fetchRelay("/api/devices", { headers: { Authorization: `Bearer ${tok.body.access_token}` } });
    expect(((await devices.json()) as any).devices.map((d: any) => d.device_id)).toEqual([device.device_id]);

    // 別の GitHub ユーザーには見えない
    const { verifier: v2, challenge: c2 } = await pkce();
    const back2 = await signIn(clientId, c2, 777);
    const tok2 = await exchange({
      grant_type: "authorization_code",
      code: back2.searchParams.get("code")!,
      redirect_uri: CLIENT_REDIRECT,
      client_id: clientId,
      code_verifier: v2,
    });
    const other = await fetchRelay("/api/devices", { headers: { Authorization: `Bearer ${tok2.body.access_token}` } });
    expect(((await other.json()) as any).devices).toEqual([]);

    // リフレッシュトークンで新しいアクセストークン
    const refreshed = await exchange({ grant_type: "refresh_token", refresh_token: tok.body.refresh_token, client_id: clientId });
    expect(refreshed.status).toBe(200);
    expect(refreshed.body.access_token).not.toBe(tok.body.access_token);
    const again = await mcp(refreshed.body.access_token, "tools/list");
    expect(again.status).toBe(200);
    await again.arrayBuffer();
  });

  it("rejects a wrong PKCE verifier and a reused code", async () => {
    const clientId = await register();
    const { verifier, challenge } = await pkce();
    const code = (await signIn(clientId, challenge)).searchParams.get("code")!;
    const bad = await exchange({
      grant_type: "authorization_code",
      code,
      redirect_uri: CLIENT_REDIRECT,
      client_id: clientId,
      code_verifier: (await pkce()).verifier,
    });
    expect(bad.status).toBe(400);
    expect(bad.body.error).toBe("invalid_grant");
    // 正しい verifier なら交換でき（ライブラリは失敗した交換ではコードを消さない）、2回目は使えない（コードは1回限り）
    const ok = await exchange({ grant_type: "authorization_code", code, redirect_uri: CLIENT_REDIRECT, client_id: clientId, code_verifier: verifier });
    expect(ok.status).toBe(200);
    const reuse = await exchange({ grant_type: "authorization_code", code, redirect_uri: CLIENT_REDIRECT, client_id: clientId, code_verifier: verifier });
    expect(reuse.status).toBe(400);
  });

  it("requires PKCE", async () => {
    const clientId = await register();
    const u = new URL(authorizeUrl(clientId, "x"));
    u.searchParams.delete("code_challenge");
    u.searchParams.delete("code_challenge_method");
    const res = await fetchRelay(u.toString());
    // 戻り先は確かめられているので、クライアントにエラーを返す
    expect(res.status).toBe(302);
    expect(new URL(res.headers.get("Location")!).searchParams.get("error")).toBe("invalid_request");
  });

  it("refuses the consent form without its cookie", async () => {
    const clientId = await register();
    const { handle } = await openConsent(clientId, (await pkce()).challenge);
    const res = await postConsent(handle, "");
    expect(res.status).toBe(400);
    expect(res.headers.get("Location")).toBeNull();
    await res.arrayBuffer();
  });

  it("returns access_denied when the user declines", async () => {
    const clientId = await register();
    const { handle, cookie } = await openConsent(clientId, (await pkce()).challenge);
    const res = await postConsent(handle, cookie, "deny");
    expect(res.status).toBe(302);
    const to = new URL(res.headers.get("Location")!);
    expect(to.origin + to.pathname).toBe(CLIENT_REDIRECT);
    expect(to.searchParams.get("error")).toBe("access_denied");
  });

  it("refuses a GitHub callback with a bad state or without the cookie", async () => {
    const clientId = await register();
    const { handle, cookie } = await openConsent(clientId, (await pkce()).challenge);
    const toGithub = await postConsent(handle, cookie);
    const state = new URL(toGithub.headers.get("Location")!).searchParams.get("state")!;

    const badState = await fetchRelay(`/callback?code=gh-code-1&state=nope`, { headers: { Cookie: cookiesOf(toGithub) } });
    expect(badState.status).toBe(400);
    expect(badState.headers.get("Location")).toBeNull();
    await badState.arrayBuffer();

    const noCookie = await fetchRelay(`/callback?code=gh-code-1&state=${encodeURIComponent(state)}`);
    expect(noCookie.status).toBe(400);
    expect(noCookie.headers.get("Location")).toBeNull();
    await noCookie.arrayBuffer();
  });

  it("sends access_denied to the client when GitHub sign-in is declined", async () => {
    const clientId = await register();
    const { handle, cookie } = await openConsent(clientId, (await pkce()).challenge);
    const toGithub = await postConsent(handle, cookie);
    const state = new URL(toGithub.headers.get("Location")!).searchParams.get("state")!;
    const res = await fetchRelay(`/callback?error=access_denied&state=${encodeURIComponent(state)}`, {
      headers: { Cookie: cookiesOf(toGithub) },
    });
    expect(res.status).toBe(302);
    expect(new URL(res.headers.get("Location")!).searchParams.get("error")).toBe("access_denied");
  });

  it("shows an error page when the GitHub code exchange fails", async () => {
    const clientId = await register();
    const { handle, cookie } = await openConsent(clientId, (await pkce()).challenge);
    const toGithub = await postConsent(handle, cookie);
    const state = new URL(toGithub.headers.get("Location")!).searchParams.get("state")!;
    const res = await fetchRelay(`/callback?code=wrong&state=${encodeURIComponent(state)}`, { headers: { Cookie: cookiesOf(toGithub) } });
    expect(res.status).toBe(502);
    await res.arrayBuffer();
  });
});

describe("development key", () => {
  it("still lets DEV_API_KEY act as the dev user", async () => {
    const res = await mcp("test-key", "tools/list");
    expect(res.status).toBe(200);
    await res.arrayBuffer();
  });
});
