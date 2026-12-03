// GitHub でのログインと、MCP クライアントへの同意画面
//
// relay は MCP クライアント（claude.ai など）にとっての OAuth 2.1 の認可サーバー。メタデータ、トークン、
// クライアント登録（DCR）、PKCE は workers-oauth-provider が受け持ち、ここは /authorize と /callback だけを持つ。
//
//   GET  /authorize  クライアントの要求を確かめて、同意画面を出す（どのアプリが、どこへトークンを送るか）
//   POST /authorize  承認なら GitHub へ送る（state はサーバー側に保存し、HttpOnly の cookie でブラウザに結び付ける）。
//                    拒否ならクライアントに access_denied を返す
//   GET  /callback   GitHub から戻ってきたら、コードをサーバー側で交換し、ユーザーを確かめて認可を終える
//
// GitHub のアクセストークンはユーザーIDを確かめるのに1回使うだけで、保存しない。求める権限は公開プロフィールだけ。
// 同意画面の偽造・埋め込み防止、state の使い捨て、cookie での結び付けはライブラリのヘルパーによる
// （node_modules/@cloudflare/workers-oauth-provider/docs/consent-page.md、upstream-sign-in.md）。

import {
  AuthorizationError,
  CimdFetchError,
  authorizationErrorRedirect,
  type ConsentDescription,
  type OAuthHelpers,
} from "@cloudflare/workers-oauth-provider";
import { allowedUser, publicUrl, type AuthProps } from "./auth";
import { USER_ID_RE } from "./util";

/** relay が発行するスコープ。いまは1種類だけ（ツールをすべて使える） */
export const SCOPE = "mcp";

export const GITHUB_AUTHORIZE = "https://github.com/login/oauth/authorize";
const GITHUB_TOKEN = "https://github.com/login/oauth/access_token";
const GITHUB_USER = "https://api.github.com/user";

type EnvWithOAuth = Env & { OAUTH_PROVIDER: OAuthHelpers };

const escape = (v: string) => v.replace(/[&<>"']/g, (c) => `&#${c.charCodeAt(0)};`);

function page(title: string, body: string, status = 200, headers = new Headers()): Response {
  headers.set("Content-Type", "text/html; charset=utf-8");
  headers.set("Cache-Control", "no-store");
  return new Response(
    `<!doctype html><html lang="ja"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">` +
      `<title>${escape(title)}</title>` +
      `<style>body{font-family:system-ui,sans-serif;max-width:32rem;margin:3rem auto;padding:0 1rem;line-height:1.6}` +
      `button{font-size:1rem;padding:.5rem 1.2rem;margin-right:.5rem}.warn{color:#a40}</style>` +
      `<body>${body}</body></html>`,
    { status, headers },
  );
}

/** 同意画面。クライアントから来た値（名前、URL）はすべてエスケープする */
function consentPage(d: ConsentDescription, handle: string, headers: Headers): Response {
  const name = escape(d.clientName);
  const origin = d.clientDomain
    ? `<p>発行元 / Published by: <strong>${escape(d.clientDomain)}</strong></p>`
    : `<p class="warn">このアプリの名前は本人の申告で、確かめられていません。<br>This app registered itself; its name is not verified.</p>`;
  const loopback = d.redirectIsLoopback
    ? `<p class="warn"><strong>このパソコン上のアプリにアクセス権を渡します。</strong>自分でログインを始めたときだけ続けてください。<br>` +
      `This sends access to an app on your computer. Continue only if you just started signing in from it.</p>`
    : "";
  return page(
    `${d.clientName} — MCP gadget`,
    `<h1>MCP gadget</h1>` +
      `<p><strong>${name}</strong> が、あなたの MCP gadget（デバイスの一覧、画面への表示、センサーの読み取り）を使えるようにしてほしいと言っています。<br>` +
      `<strong>${name}</strong> wants to use your MCP gadgets (list devices, draw on their screens, read sensors).</p>` +
      origin +
      `<p>アクセス権の送り先 / Access will be sent to: <strong>${escape(d.redirectHost)}</strong></p>` +
      loopback +
      `<p>許可すると GitHub でログインします（公開プロフィールだけを読みます）。<br>If you allow it, you will sign in with GitHub (public profile only).</p>` +
      `<form method="post" action="/authorize">` +
      `<input type="hidden" name="handle" value="${escape(handle)}">` +
      `<button name="decision" value="approve">許可 / Allow</button>` +
      `<button name="decision" value="deny">拒否 / Deny</button>` +
      `</form>`,
    200,
    headers,
  );
}

/** 戻り先が確かめられていないエラーは、リダイレクトせずにこの画面に出す */
function errorPage(message: string, status = 400): Response {
  return page(
    "MCP gadget",
    `<h1>MCP gadget</h1><p>${escape(message)}</p><p>アプリからもう一度ログインし直してください。<br>Please start signing in again from the app.</p>`,
    status,
  );
}

export async function s256(verifier: string): Promise<string> {
  const digest = new Uint8Array(await crypto.subtle.digest("SHA-256", new TextEncoder().encode(verifier)));
  return btoa(String.fromCharCode(...digest)).replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/, "");
}

export function randomVerifier(): string {
  const b = crypto.getRandomValues(new Uint8Array(32));
  return btoa(String.fromCharCode(...b)).replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/, "");
}

function handleError(e: unknown): Response {
  if (e instanceof AuthorizationError && e.redirectTo) return Response.redirect(e.redirectTo, 302);
  if (e instanceof AuthorizationError) return errorPage(e.description || e.code);
  if (e instanceof CimdFetchError) return errorPage("このアプリを確かめられませんでした。This app could not be verified.");
  throw e;
}

/** GET / POST /authorize */
export async function handleAuthorize(req: Request, env: Env): Promise<Response> {
  const oauth = (env as EnvWithOAuth).OAUTH_PROVIDER;
  try {
    if (req.method === "GET") {
      const request = await oauth.parseAuthRequest(req);
      const details = await oauth.describeConsent(request); // 先に。失敗しても KV に何も残らない
      const consent = await oauth.beginConsent(request);
      return consentPage(details, consent.handle, consent.headers);
    }
    if (req.method !== "POST") return new Response(null, { status: 405, headers: { Allow: "GET, POST" } });

    const form = await req.formData();
    const handle = String(form.get("handle") ?? "");
    if (form.get("decision") !== "approve") {
      const denied = await oauth.denyConsent(req, handle);
      return new Response(null, { status: 302, headers: denied.headers });
    }
    if (!env.GITHUB_CLIENT_ID || !env.GITHUB_CLIENT_SECRET) return errorPage("GitHub login is not configured.", 500);
    const approved = await oauth.approveConsent(req, handle, { scope: [SCOPE] });
    // 同意のあとで初めて GitHub へ送る。PKCE の verifier はサーバー側（暗号化して KV）に置き、GitHub には渡さない
    const verifier = randomVerifier();
    const { state, headers } = await oauth.beginUpstream(approved.request, { data: { verifier }, headers: approved.headers });
    const gh = new URL(GITHUB_AUTHORIZE);
    gh.searchParams.set("client_id", env.GITHUB_CLIENT_ID);
    gh.searchParams.set("redirect_uri", `${publicUrl(env)}/callback`);
    gh.searchParams.set("state", state);
    gh.searchParams.set("code_challenge", await s256(verifier));
    gh.searchParams.set("code_challenge_method", "S256");
    gh.searchParams.set("allow_signup", "true");
    // scope は付けない: 公開プロフィールだけを読む
    headers.set("Location", gh.toString());
    return new Response(null, { status: 302, headers });
  } catch (e) {
    return handleError(e);
  }
}

interface GithubUser {
  id: number;
  login: string;
}

/** GitHub の認可コードをサーバー側で交換し、ユーザーを返す。トークンは返さない（保存しない） */
export async function githubUser(env: Env, code: string, verifier: string, redirectUri: string): Promise<GithubUser | null> {
  const res = await fetch(GITHUB_TOKEN, {
    method: "POST",
    headers: { Accept: "application/json", "Content-Type": "application/x-www-form-urlencoded" },
    body: new URLSearchParams({
      client_id: env.GITHUB_CLIENT_ID,
      client_secret: env.GITHUB_CLIENT_SECRET,
      code,
      redirect_uri: redirectUri,
      code_verifier: verifier,
    }),
  });
  const tok = (await res.json().catch(() => null)) as { access_token?: string } | null;
  if (!res.ok || !tok?.access_token) return null;
  const u = await fetch(GITHUB_USER, {
    headers: { Authorization: `Bearer ${tok.access_token}`, Accept: "application/vnd.github+json", "User-Agent": "mcp-gadget-relay" },
  });
  const user = (await u.json().catch(() => null)) as GithubUser | null;
  if (!u.ok || !user || typeof user.id !== "number" || typeof user.login !== "string") return null;
  return user;
}

/** GET /callback */
export async function handleCallback(req: Request, env: Env): Promise<Response> {
  const oauth = (env as EnvWithOAuth).OAUTH_PROVIDER;
  try {
    // state と cookie が合わなければここで AuthorizationError（戻り先が分からないので画面に出す）
    const { request: original, data, headers } = await oauth.finishUpstream<{ verifier: string }>(req);
    const params = new URL(req.url).searchParams;
    const code = params.get("code");
    if (params.get("error") || !code) {
      headers.set("Location", authorizationErrorRedirect(original, "access_denied"));
      return new Response(null, { status: 302, headers });
    }
    const user = await githubUser(env, code, data.verifier, `${publicUrl(env)}/callback`);
    if (!user) return errorPage("GitHub でのログインに失敗しました。GitHub sign-in failed.", 502);
    const userId = `gh${user.id}`;
    if (!USER_ID_RE.test(userId)) return errorPage("Unexpected GitHub user id.", 502);
    if (!allowedUser(env.ALLOWED_USERS, user.login)) {
      return errorPage(`この relay は、決められた GitHub アカウントだけが使えます（${user.login} は使えません）。This relay only accepts certain GitHub accounts.`, 403);
    }
    const props: AuthProps = { userId, login: user.login };
    const { redirectTo } = await oauth.completeAuthorization({
      request: original,
      userId,
      metadata: { login: user.login },
      scope: [SCOPE], // 発行するのは relay のスコープだけ。クライアントが別のものを求めても付けない
      props,
    });
    headers.set("Location", redirectTo);
    return new Response(null, { status: 302, headers });
  } catch (e) {
    return handleError(e);
  }
}
