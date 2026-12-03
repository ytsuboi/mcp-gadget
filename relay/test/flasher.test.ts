// Web Flasher のログインと API（src/flasher.ts）。GitHub は test/fixtures.ts の githubServer が代わりに応える
import { exports } from "cloudflare:workers";
import { describe, expect, it } from "vitest";

const BASE = "https://relay.test";

function fetchRelay(path: string, init: RequestInit = {}): Promise<Response> {
  return exports.default.fetch(new Request(BASE + path, { redirect: "manual", ...init }));
}

function cookiesOf(res: Response): string {
  return res.headers
    .getSetCookie()
    .map((c) => c.split(";")[0])
    .join("; ");
}

/** GitHub でログインして、Flasher のセッションの cookie を返す */
async function signIn(githubId = 7001): Promise<string> {
  const login = await fetchRelay("/flasher/login");
  expect(login.status).toBe(302);
  const gh = new URL(login.headers.get("Location")!);
  expect(gh.origin + gh.pathname).toBe("https://github.com/login/oauth/authorize");
  expect(gh.searchParams.get("redirect_uri")).toBe("https://relay.test/callback");
  expect(gh.searchParams.get("code_challenge_method")).toBe("S256");
  expect(gh.searchParams.has("scope")).toBe(false);
  const state = gh.searchParams.get("state")!;
  const back = await fetchRelay(`/callback?code=gh-code-${githubId}&state=${state}`, { headers: { Cookie: cookiesOf(login) } });
  expect(back.status).toBe(302);
  expect(back.headers.get("Location")).toBe("/flasher/");
  const set = back.headers.getSetCookie().join("\n");
  expect(set).toMatch(/mgd_flasher=[0-9a-f]{48}; Path=\/flasher; HttpOnly; Secure; SameSite=Strict/);
  return cookiesOf(back)
    .split("; ")
    .filter((c) => c.startsWith("mgd_flasher="))
    .join("; ");
}

function post(path: string, cookie: string, body?: unknown, extra: Record<string, string> = {}): Promise<Response> {
  return fetchRelay(path, {
    method: "POST",
    headers: { Cookie: cookie, Origin: BASE, "X-MGD-Flasher": "1", "Content-Type": "application/json", ...extra },
    body: body === undefined ? undefined : JSON.stringify(body),
  });
}

describe("web flasher", () => {
  it("signs in with GitHub and tells who and which relay", async () => {
    const c = await signIn(7001);
    const me = await fetchRelay("/flasher/api/me", { headers: { Cookie: c } });
    expect(me.status).toBe(200);
    expect(await me.json()).toEqual({ login: "user7001", relay: "https://relay.test" });
    expect(me.headers.get("Cache-Control")).toBe("no-store");
  });

  it("refuses the API without a session", async () => {
    expect((await fetchRelay("/flasher/api/me")).status).toBe(401);
    expect((await fetchRelay("/flasher/api/me", { headers: { Cookie: "mgd_flasher=" + "0".repeat(48) } })).status).toBe(401);
  });

  it("refuses a callback with a bad or reused state", async () => {
    const login = await fetchRelay("/flasher/login");
    const state = new URL(login.headers.get("Location")!).searchParams.get("state")!;
    // cookie がない（別のブラウザ）
    expect((await fetchRelay(`/callback?code=gh-code-1&state=${state}`)).status).toBe(400);
    const ok = await fetchRelay(`/callback?code=gh-code-1&state=${state}`, { headers: { Cookie: cookiesOf(login) } });
    expect(ok.status).toBe(302);
    // 使い捨て
    expect((await fetchRelay(`/callback?code=gh-code-1&state=${state}`, { headers: { Cookie: cookiesOf(login) } })).status).toBe(400);
  });

  it("issues a token for a new device and lists it", async () => {
    const c = await signIn(7002);
    const res = await post("/flasher/api/tokens", c, { name: "Sticky 台所" });
    expect(res.status).toBe(201);
    const t = (await res.json()) as any;
    expect(t.token).toMatch(/^mgd_gh7002_/);
    const list = (await (await fetchRelay("/flasher/api/devices", { headers: { Cookie: c } })).json()) as any;
    expect(list.devices.map((d: any) => d.name)).toEqual(["Sticky 台所"]);
    expect((await post("/flasher/api/tokens", c, { name: "" })).status).toBe(400);
  });

  it("issues a new token for a registered device and the old one stops working", async () => {
    const c = await signIn(7003);
    const first = (await (await post("/flasher/api/tokens", c, { name: "Sticky" })).json()) as any;
    const rotated = await post(`/flasher/api/devices/${first.device_id}/token`, c);
    expect(rotated.status).toBe(200);
    const second = (await rotated.json()) as any;
    expect(second.device_id).toBe(first.device_id);
    expect(second.token).not.toBe(first.token);
    const img = (token: string) => fetchRelay("/device/image/1", { headers: { Authorization: `Bearer ${token}` } });
    expect((await img(first.token)).status).toBe(401);
    expect((await img(second.token)).status).not.toBe(401);
    expect((await post("/flasher/api/devices/d_nope/token", c)).status).toBe(404);
  });

  it("removes a registered device and its token stops working", async () => {
    const c = await signIn(7005);
    const t = (await (await post("/flasher/api/tokens", c, { name: "E1002" })).json()) as any;
    expect((await post(`/flasher/api/devices/${t.device_id}/delete`, c)).status).toBe(204);
    const list = (await (await fetchRelay("/flasher/api/devices", { headers: { Cookie: c } })).json()) as any;
    expect(list.devices).toEqual([]);
    expect((await fetchRelay("/device/image/1", { headers: { Authorization: `Bearer ${t.token}` } })).status).toBe(401);
    expect((await post(`/flasher/api/devices/${t.device_id}/delete`, c)).status).toBe(404);
    // 別の人のデバイスは消せない
    const other = await signIn(7006);
    const t2 = (await (await post("/flasher/api/tokens", other, { name: "Sticky" })).json()) as any;
    expect((await post(`/flasher/api/devices/${t2.device_id}/delete`, c)).status).toBe(404);
    expect((await post(`/flasher/api/devices/${t2.device_id}/delete`, c, undefined, { Origin: "https://evil.example" })).status).toBe(403);
  });

  it("refuses POSTs from other origins or without the header", async () => {
    const c = await signIn(7004);
    expect((await post("/flasher/api/tokens", c, { name: "x" }, { Origin: "https://evil.example" })).status).toBe(403);
    const noHeader = await fetchRelay("/flasher/api/tokens", {
      method: "POST",
      headers: { Cookie: c, Origin: BASE, "Content-Type": "application/json" },
      body: JSON.stringify({ name: "x" }),
    });
    expect(noHeader.status).toBe(403);
  });

  it("signs out", async () => {
    const c = await signIn(7005);
    const out = await post("/flasher/api/logout", c);
    expect(out.status).toBe(204);
    expect(out.headers.getSetCookie()[0]).toMatch(/^mgd_flasher=; .*Max-Age=0/);
    expect((await fetchRelay("/flasher/api/me", { headers: { Cookie: c } })).status).toBe(401);
  });
});

describe("ALLOWED_USERS", () => {
  it("lets anyone in when empty, and only the listed GitHub users otherwise", async () => {
    const { allowedUser } = await import("../src/auth");
    expect(allowedUser("", "anyone")).toBe(true);
    expect(allowedUser(undefined, "anyone")).toBe(true);
    expect(allowedUser("alice", "Alice")).toBe(true);
    expect(allowedUser("alice, bob", "bob")).toBe(true);
    expect(allowedUser("alice bob", "carol")).toBe(false);
    expect(allowedUser("*", "anyone")).toBe(true);
  });
});
