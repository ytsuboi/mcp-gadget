// 利用者（MCPクライアント、管理API）の認証
//
// ふだんは OAuth 2.1 のアクセストークン（workers-oauth-provider が発行・検証する。src/oauth.ts、src/index.ts）。
// それに加えて開発用に、DEV_API_KEY を Bearer で持つリクエストを DEV_USER_ID のユーザーとして扱う。
// DEV_USER_ID も secret（手元は .dev.vars の dev、本番はテスト用に自分の GitHub のユーザー gh<id>）。
// DEV_API_KEY が設定されているときだけ有効。開発用なので、本番には設定しない。

import type { ResolveExternalTokenInput, ResolveExternalTokenResult } from "@cloudflare/workers-oauth-provider";
import { USER_ID_RE, safeEqual } from "./util";

/** アクセストークンに入れておくもの（completeAuthorization の props） */
export interface AuthProps {
  /** relay のユーザーID。GitHub なら "gh" + GitHub のユーザーID（数字）。デバイストークンにも埋め込む */
  userId: string;
  /** GitHub のログイン名（表示用） */
  login: string;
}

/**
 * 保護リソース（RFC 9728 の resource）。OAuth のトークンはこの URL 向けに発行する。
 * /mcp と /api の両方を守るので、relay のオリジン全体にする（ライブラリは守るパスが resource の下にあることを求める）。
 * メタデータは /.well-known/oauth-protected-resource
 */
export function mcpResource(env: Env): string {
  return publicUrl(env);
}

/**
 * relay の外から見た URL（OAuth の issuer、保護リソース、GitHub の戻り先の元）。
 * 既定は受け取ったリクエストのオリジン（src/index.ts が env.PUBLIC_URL に入れる）。PUBLIC_URL を設定すれば、それで上書きできる
 */
export function publicUrl(env: Env): string {
  return (env.PUBLIC_URL || "").replace(/\/+$/, "");
}

/** ALLOWED_USERS（GitHub のユーザー名、カンマ区切り）に入っているか。空か「*」なら誰でもよい
 * （Deploy to Cloudflare ボタンは .dev.vars.example の項目を secret として聞くので、空にできないときは「*」） */
export function allowedUser(allowed: string | undefined, login: string): boolean {
  const list = (allowed ?? "")
    .split(/[,\s]+/)
    .map((v) => v.trim().toLowerCase())
    .filter(Boolean);
  return list.length === 0 || list.includes("*") || list.includes(login.toLowerCase());
}

/** OAuth のトークンとして見つからなかった Bearer を、DEV_API_KEY として調べる（workers-oauth-provider の resolveExternalToken） */
export async function resolveDevKey({ token, env }: ResolveExternalTokenInput<Env>): Promise<ResolveExternalTokenResult | null> {
  const key = env.DEV_API_KEY;
  const userId = env.DEV_USER_ID;
  if (!key || !userId || !USER_ID_RE.test(userId)) return null; // 未設定なら誰も通さない
  if (!(await safeEqual(token, key))) return null;
  const props: AuthProps = { userId, login: userId };
  return { props, audience: mcpResource(env) };
}
