// Web Flasher のログインと API
//
// Flasher のページは relay が静的ファイルとして配る（public/flasher/）。ページと同じオリジンなので、ログインは
// relay の cookie でよい。MCP の OAuth（src/oauth.ts）とは別で、GitHub でログインした人に Sticky 用のトークンを発行するだけ。
//
//   GET  /flasher/login                GitHub へ送る（state と PKCE の verifier は KV に置き、state は cookie でブラウザに結び付ける）
//   GET  /callback?state=…             GitHub から戻る（MCP のログインと同じ戻り先。state の cookie が合えば Flasher の分）。
//                                      セッションを作って cookie を渡し、/flasher/ に戻す
//   GET  /flasher/api/me               ログインしている GitHub のユーザーと、デバイスに送る relay の URL
//   GET  /flasher/api/devices          登録済みのデバイス
//   POST /flasher/api/tokens {name}    デバイスを登録してトークンを発行する
//   POST /flasher/api/devices/<id>/token  登録済みのデバイスのトークンを発行し直す（古いトークンは無効になる）
//   POST /flasher/api/devices/<id>/delete デバイスを消す（預かった画像やセンサー値も消え、トークンは無効になる）
//   POST /flasher/api/logout
//
// GitHub の OAuth アプリのコールバック URL は <relay>/callback の1つだけ（その下のパスは断られた、2026-11-30）。
// なので戻り先は MCP のログインと共有し、Flasher が渡した state の cookie と一致するかで振り分ける。
// cookie は HttpOnly、Secure、SameSite=Strict、Path=/flasher。POST は Origin が relay 自身で、X-MGD-Flasher ヘッダーがあるときだけ受ける（CSRF）。

import { allowedUser, publicUrl } from "./auth";
import { GITHUB_AUTHORIZE, githubUser, randomVerifier, s256 } from "./oauth";
import type { UserStore } from "./user-store";
import { USER_ID_RE, errorJson, json } from "./util";

const SESSION_COOKIE = "mgd_flasher";
const STATE_COOKIE = "mgd_flasher_state";
const SESSION_TTL_S = 3600;
const STATE_TTL_S = 600;
const MAX_NAME_CHARS = 40;

interface Session {
  userId: string;
  login: string;
}

function randomId(): string {
  const b = crypto.getRandomValues(new Uint8Array(24));
  return [...b].map((x) => x.toString(16).padStart(2, "0")).join("");
}

function cookie(req: Request, name: string): string | null {
  for (const part of (req.headers.get("Cookie") ?? "").split(";")) {
    const [k, ...v] = part.trim().split("=");
    if (k === name) return v.join("=");
  }
  return null;
}

function setCookie(name: string, value: string, maxAge: number): string {
  return `${name}=${value}; Path=/flasher; HttpOnly; Secure; SameSite=Strict; Max-Age=${maxAge}`;
}
// state の cookie は GitHub から戻るとき（よそのサイトからの遷移）にも送られる必要があるので Lax、Path は /callback
function setStateCookie(value: string, maxAge: number): string {
  return `${STATE_COOKIE}=${value}; Path=/callback; HttpOnly; Secure; SameSite=Lax; Max-Age=${maxAge}`;
}

async function session(req: Request, env: Env): Promise<{ id: string; s: Session } | null> {
  const id = cookie(req, SESSION_COOKIE);
  if (!id || !/^[0-9a-f]{48}$/.test(id)) return null;
  const s = await env.OAUTH_KV.get<Session>(`flasher:session:${id}`, "json");
  return s ? { id, s } : null;
}

function page(title: string, message: string, status: number): Response {
  const esc = (v: string) => v.replace(/[&<>"']/g, (c) => `&#${c.charCodeAt(0)};`);
  return new Response(
    `<!doctype html><meta charset="utf-8"><title>${esc(title)}</title>` +
      `<body style="font-family:system-ui,sans-serif;max-width:32rem;margin:3rem auto;padding:0 1rem">` +
      `<h1>${esc(title)}</h1><p>${esc(message)}</p><p><a href="/flasher/">Back to the Web Flasher</a></p></body>`,
    { status, headers: { "Content-Type": "text/html; charset=utf-8", "Cache-Control": "no-store" } },
  );
}

/** GET /flasher/login */
export async function flasherLogin(env: Env): Promise<Response> {
  if (!env.GITHUB_CLIENT_ID || !env.GITHUB_CLIENT_SECRET) return page("MCP gadget", "GitHub login is not configured.", 500);
  const state = randomId();
  const verifier = randomVerifier();
  await env.OAUTH_KV.put(`flasher:state:${state}`, JSON.stringify({ verifier }), { expirationTtl: STATE_TTL_S });
  const gh = new URL(GITHUB_AUTHORIZE);
  gh.searchParams.set("client_id", env.GITHUB_CLIENT_ID);
  gh.searchParams.set("redirect_uri", `${publicUrl(env)}/callback`);
  gh.searchParams.set("state", state);
  gh.searchParams.set("code_challenge", await s256(verifier));
  gh.searchParams.set("code_challenge_method", "S256");
  gh.searchParams.set("allow_signup", "true");
  // scope は付けない: 公開プロフィールだけを読む
  return new Response(null, { status: 302, headers: { Location: gh.toString(), "Set-Cookie": setStateCookie(state, STATE_TTL_S) } });
}

/** /callback が Flasher のログインから戻ってきたものか（state がこのブラウザの state の cookie と同じ） */
export function isFlasherCallback(req: Request): boolean {
  const state = new URL(req.url).searchParams.get("state");
  return !!state && /^[0-9a-f]{48}$/.test(state) && cookie(req, STATE_COOKIE) === state;
}

/** GET /callback（Flasher の分） */
export async function flasherCallback(req: Request, env: Env): Promise<Response> {
  const params = new URL(req.url).searchParams;
  const state = params.get("state");
  const code = params.get("code");
  // state は KV にあり、かつこのブラウザの cookie と同じでなければならない（使い捨て）
  if (!state || !/^[0-9a-f]{48}$/.test(state) || cookie(req, STATE_COOKIE) !== state) {
    return page("MCP gadget", "This sign-in link is not valid. Please sign in again.", 400);
  }
  const saved = await env.OAUTH_KV.get<{ verifier: string }>(`flasher:state:${state}`, "json");
  await env.OAUTH_KV.delete(`flasher:state:${state}`);
  if (!saved) return page("MCP gadget", "This sign-in link has expired. Please sign in again.", 400);
  if (params.get("error") || !code) return page("MCP gadget", "GitHub sign-in was cancelled.", 400);

  const user = await githubUser(env, code, saved.verifier, `${publicUrl(env)}/callback`);
  if (!user) return page("MCP gadget", "GitHub sign-in failed.", 502);
  const userId = `gh${user.id}`;
  if (!USER_ID_RE.test(userId)) return page("MCP gadget", "Unexpected GitHub user id.", 502);
  if (!allowedUser(env.ALLOWED_USERS, user.login)) {
    return page("MCP gadget", `この relay は、決められた GitHub アカウントだけが使えます（${user.login} は使えません）。This relay only accepts certain GitHub accounts.`, 403);
  }

  const id = randomId();
  const s: Session = { userId, login: user.login };
  await env.OAUTH_KV.put(`flasher:session:${id}`, JSON.stringify(s), { expirationTtl: SESSION_TTL_S });
  const headers = new Headers({ Location: "/flasher/", "Cache-Control": "no-store" });
  headers.append("Set-Cookie", setCookie(SESSION_COOKIE, id, SESSION_TTL_S));
  headers.append("Set-Cookie", setStateCookie("", 0));
  return new Response(null, { status: 302, headers });
}

/** POST はこのオリジンのページからだけ受ける */
function sameOrigin(req: Request): boolean {
  const origin = req.headers.get("Origin");
  return origin === new URL(req.url).origin && req.headers.get("X-MGD-Flasher") === "1";
}

async function readName(req: Request): Promise<string | null> {
  try {
    const body = (await req.json()) as { name?: unknown };
    const name = typeof body?.name === "string" ? body.name.trim() : "";
    return name && [...name].length <= MAX_NAME_CHARS ? name : null;
  } catch {
    return null;
  }
}

/** /flasher/api/… */
export async function flasherApi(
  req: Request,
  url: URL,
  env: Env,
  store: (userId: string) => DurableObjectStub<UserStore>,
): Promise<Response> {
  const noStore = { "Cache-Control": "no-store" };
  if (req.method === "POST" && !sameOrigin(req)) return errorJson(403, "forbidden", "cross-origin request");
  const sess = await session(req, env);
  const path = url.pathname;

  if (path === "/flasher/api/logout" && req.method === "POST") {
    if (sess) await env.OAUTH_KV.delete(`flasher:session:${sess.id}`);
    return new Response(null, { status: 204, headers: { "Set-Cookie": setCookie(SESSION_COOKIE, "", 0) } });
  }
  if (!sess) return errorJson(401, "unauthorized", "sign in with GitHub first");
  const s = store(sess.s.userId);

  if (path === "/flasher/api/me" && req.method === "GET") {
    return json({ login: sess.s.login, relay: publicUrl(env) }, 200, noStore);
  }
  if (path === "/flasher/api/devices" && req.method === "GET") {
    const r = await s.listDevices();
    return r.ok ? json({ devices: r.value }, 200, noStore) : errorJson(429, "rate_limited", r.error);
  }
  if (path === "/flasher/api/tokens" && req.method === "POST") {
    const name = await readName(req);
    if (!name) return errorJson(400, "invalid_name", `name is required (up to ${MAX_NAME_CHARS} characters)`);
    const r = await s.issueToken(sess.s.userId, name);
    return r.ok ? json(r.value, 201, noStore) : errorJson(400, "bad_request", r.error);
  }
  const m = /^\/flasher\/api\/devices\/([A-Za-z0-9_]+)\/(token|delete)$/.exec(path);
  if (m && req.method === "POST" && m[2] === "token") {
    const r = await s.rotateToken(sess.s.userId, m[1]);
    return r.ok ? json(r.value, 200, noStore) : errorJson(404, "not_found", r.error);
  }
  // 返したり手放したりしたデバイスを消す（/api/devices/:id の DELETE と同じ。トークンは無効になり、接続中なら切る）
  if (m && req.method === "POST" && m[2] === "delete") {
    return (await s.deleteDevice(m[1])) ? new Response(null, { status: 204, headers: noStore }) : errorJson(404, "not_found");
  }
  return errorJson(404, "not_found");
}
