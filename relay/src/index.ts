// relay の入口
//   /mcp     MCPサーバー（Streamable HTTP）。OAuth 2.1 のアクセストークンが要る
//   /device  デバイスの WebSocket（Authorization: Bearer mgd_…）
//   /device/image/<version>  デバイスが取りに来る画像（JPEG か RGB565 をそのまま。同じトークンで認証）
//   /upload/<userId>/<uploadId>?k=…  画像アップロード（PUT、get_upload_url で発行した1回限りのURL）
//   /device/voice  デバイスの伝言（AI ボタンを押している間の録音、POST。デバイストークン）
//   /voice/<userId>/<id>?k=…  伝言の音声（WAV。read_voice_messages が返す URL）
//   /api/…   管理API（トークン発行、デバイス一覧・削除、設定、アカウント削除）。OAuth 2.1 のアクセストークンが要る
//   /authorize, /callback  ログイン（GitHub）と同意画面（src/oauth.ts）
//   /flasher/…  Web Flasher（public/flasher/ の静的ファイル）と、そのログイン・トークン発行（src/flasher.ts。GitHub からは /callback に戻る）
//   /.well-known/oauth-authorization-server、/.well-known/oauth-protected-resource/mcp、/oauth/token、/oauth/register
//            OAuth のメタデータ、トークン、クライアント登録（workers-oauth-provider が応える）
//
// /mcp と /api には、開発用に DEV_API_KEY も使える（src/auth.ts。公開前に外す）

import { OAuthProvider } from "@cloudflare/workers-oauth-provider";
import { mcpResource, resolveDevKey, type AuthProps } from "./auth";
import { MAX_IMAGE_BYTES, readLimited } from "./image";
import { handleMcp } from "./mcp";
import { SCOPE, handleAuthorize, handleCallback } from "./oauth";
import { flasherApi, flasherCallback, flasherLogin, isFlasherCallback } from "./flasher";
import type { DeviceConfig, UserStore } from "./user-store";
import { USER_ID_RE, bearer, errorJson, json, parseDeviceToken } from "./util";

export { UserStore } from "./user-store";

const MAX_NAME_CHARS = 40;

function store(env: Env, userId: string): DurableObjectStub<UserStore> {
  return env.USER_STORE.get(env.USER_STORE.idFromName(userId));
}

async function readJson(req: Request): Promise<Record<string, unknown> | null> {
  try {
    const v = await req.json();
    return v && typeof v === "object" && !Array.isArray(v) ? (v as Record<string, unknown>) : null;
  } catch {
    return null;
  }
}

async function handleApi(req: Request, url: URL, s: DurableObjectStub<UserStore>, userId: string): Promise<Response> {
  const path = url.pathname;

  // POST /api/tokens {name} → デバイスを登録してトークンを発行する。トークンはこの応答でしか見られない
  if (path === "/api/tokens" && req.method === "POST") {
    const body = (await readJson(req)) ?? {};
    const name = typeof body.name === "string" ? body.name.trim() : "";
    if (!name || [...name].length > MAX_NAME_CHARS) {
      return errorJson(400, "invalid_name", `name is required (up to ${MAX_NAME_CHARS} characters)`);
    }
    const r = await s.issueToken(userId, name);
    return r.ok ? json(r.value, 201) : errorJson(400, "bad_request", r.error);
  }

  if (path === "/api/devices" && req.method === "GET") {
    const r = await s.listDevices();
    return r.ok ? json({ devices: r.value }) : errorJson(429, "rate_limited", r.error);
  }

  const m = /^\/api\/devices\/([A-Za-z0-9_]+)(\/config)?$/.exec(path);
  if (m) {
    const deviceId = m[1];
    if (!m[2] && req.method === "GET") {
      const r = await s.deviceStatus(deviceId);
      return r.ok ? json(r.value) : errorJson(404, "not_found", r.error);
    }
    if (!m[2] && req.method === "DELETE") {
      return (await s.deleteDevice(deviceId)) ? new Response(null, { status: 204 }) : errorJson(404, "not_found");
    }
    if (m[2] && req.method === "PATCH") {
      const body = await readJson(req);
      if (!body) return errorJson(400, "bad_request", "JSON object expected");
      const patch: Partial<DeviceConfig> = {};
      for (const k of ["wake_interval_s", "temp_offset_c", "rh_offset"] as const) {
        if (body[k] === undefined) continue;
        if (typeof body[k] !== "number") return errorJson(400, "bad_request", `${k} must be a number`);
        patch[k] = body[k];
      }
      const r = await s.setConfig(deviceId, patch);
      return r.ok ? json(r.value) : errorJson(400, "bad_request", r.error);
    }
  }

  // DELETE /api/account → このユーザーのデータをすべて消す
  if (path === "/api/account" && req.method === "DELETE") {
    await s.deleteAccount();
    return new Response(null, { status: 204 });
  }

  return errorJson(404, "not_found");
}

async function handleUpload(req: Request, env: Env, userId: string, uploadId: string, secret: string): Promise<Response> {
  if (req.method !== "PUT") return new Response(null, { status: 405, headers: { Allow: "PUT" } });
  const len = Number(req.headers.get("Content-Length"));
  if (Number.isFinite(len) && len > MAX_IMAGE_BYTES) return errorJson(413, "too_large", `max ${MAX_IMAGE_BYTES} bytes`);
  const data = await readLimited(req.body, MAX_IMAGE_BYTES);
  if (!data) return errorJson(413, "too_large", `max ${MAX_IMAGE_BYTES} bytes`);
  const r = await store(env, userId).putUpload(uploadId, secret, data);
  return json(r.body, r.status);
}

/** アクセストークンが確かめられた /mcp と /api のリクエスト。ctx.props はトークンに入れた AuthProps */
const apiHandler = {
  async fetch(req: Request, env: Env, ctx: ExecutionContext): Promise<Response> {
    const props = (ctx as ExecutionContext & { props?: AuthProps }).props;
    if (!props || typeof props.userId !== "string" || !USER_ID_RE.test(props.userId)) return errorJson(401, "unauthorized");
    const url = new URL(req.url);
    const s = store(env, props.userId);
    return url.pathname === "/mcp" ? handleMcp(req, s, { origin: url.origin, userId: props.userId }) : handleApi(req, url, s, props.userId);
  },
};

/** お試しの relay。ここだけ案内ページを検索エンジンに載せる（入口のファイルから export すると workerd が起動しないので export しない） */
const TRIAL_HOST = "relay.mcp-gadget.workers.dev";

/**
 * 検索エンジン向け。お試しの relay は案内ページ（/ と写真）だけを許し、ログインや Flasher、API は断る。
 * 自分で立てた relay は個人のものなので、全部断る（ボタンで作った写しもそのまま断る側になる）
 */
function robotsTxt(host: string): Response {
  const body =
    host === TRIAL_HOST
      ? "User-agent: *\nAllow: /$\nAllow: /images/\nDisallow: /\n"
      : "User-agent: *\nDisallow: /\n";
  return new Response(body, { headers: { "Content-Type": "text/plain; charset=utf-8", "Cache-Control": "public, max-age=3600" } });
}

/** OAuth の外のリクエスト: デバイス、アップロード、ログイン */
const defaultHandler = {
  async fetch(req: Request, env: Env): Promise<Response> {
    const url = new URL(req.url);

    if (url.pathname === "/device" || url.pathname.startsWith("/device/")) {
      // トークンに埋め込んだ userId でそのユーザーの DO に渡す。照合（ハッシュ比較）は DO が行う
      const token = bearer(req);
      const parsed = token ? parseDeviceToken(token) : null;
      if (!parsed) return errorJson(401, "unauthorized");
      return store(env, parsed.userId).fetch(req);
    }

    const up = /^\/upload\/([a-z0-9]{1,32})\/(up_[0-9a-f]{16})$/.exec(url.pathname);
    if (up) {
      const secret = url.searchParams.get("k");
      if (!secret || !/^[0-9a-f]{64}$/.test(secret)) return errorJson(404, "not_found");
      return handleUpload(req, env, up[1], up[2], secret);
    }

    const voice = /^\/voice\/([a-z0-9]{1,32})\/(\d{1,12})$/.exec(url.pathname);
    if (voice) {
      const key = url.searchParams.get("k");
      if (req.method !== "GET") return new Response(null, { status: 405, headers: { Allow: "GET" } });
      if (!key || !/^[0-9a-f]{48}$/.test(key) || !USER_ID_RE.test(voice[1])) return errorJson(404, "not_found");
      const audio = await store(env, voice[1]).voiceAudio(Number(voice[2]), key);
      if (!audio) return errorJson(404, "not_found");
      return new Response(audio, { headers: { "Content-Type": "audio/wav", "Cache-Control": "no-store" } });
    }

    if (url.pathname === "/robots.txt") return robotsTxt(url.host);

    if (url.pathname === "/authorize") return handleAuthorize(req, env);
    if (url.pathname === "/callback") return isFlasherCallback(req) ? flasherCallback(req, env) : handleCallback(req, env);

    // Web Flasher。ページとファームは静的ファイル（Worker より先に配られる）、ここに来るのはログインと API だけ
    if (url.pathname === "/flasher/login" && req.method === "GET") return flasherLogin(env);
    if (url.pathname.startsWith("/flasher/api/")) return flasherApi(req, url, env, (userId) => store(env, userId));

    // "/" は案内ページ（public/index.html、静的ファイルなのでここには来ない）
    return errorJson(404, "not_found");
  },
};

/** relay の URL ごとに1つ作る（issuer と保護リソースの URL が環境で違う: 本番、wrangler dev、テスト、自分で立てた relay） */
let cached: { url: string; provider: OAuthProvider<Env> } | null = null;
function provider(env: Env): OAuthProvider<Env> {
  const resource = mcpResource(env);
  if (cached?.url === resource) return cached.provider;
  const p = new OAuthProvider<Env>({
    apiRoute: ["/mcp", "/api/"],
    apiHandler,
    defaultHandler,
    authorizeEndpoint: "/authorize",
    tokenEndpoint: "/oauth/token",
    clientRegistrationEndpoint: "/oauth/register",
    scopesSupported: [SCOPE, "offline_access"],
    requiredScopes: [SCOPE],
    resourceMetadata: { resource, resource_name: "MCP gadget" },
    clientIdMetadataDocumentEnabled: true,
    accessTokenTTL: 3600,
    refreshTokenTTL: 30 * 86_400,
    // 開発用: DEV_API_KEY を持つリクエストを DEV_USER_ID として通す（secret が設定されているときだけ）
    resolveExternalToken: resolveDevKey,
  });
  cached = { url: resource, provider: p };
  return p;
}

export default {
  fetch(req: Request, env: Env, ctx: ExecutionContext): Promise<Response> {
    // relay の URL は、設定がなければ受け取ったリクエストのオリジン（自分で立てた relay でも設定が要らない）
    const e: Env = env.PUBLIC_URL ? env : { ...env, PUBLIC_URL: new URL(req.url).origin };
    return provider(e).fetch(req, e, ctx);
  },
} satisfies ExportedHandler<Env>;
