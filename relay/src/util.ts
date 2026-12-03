// トークン、ID、ハッシュ、JSONレスポンスの小物

const TOKEN_PREFIX = "mgd_";

/** ユーザーIDに使える文字。トークンに埋め込むので `_` は使わない */
export const USER_ID_RE = /^[a-z0-9]{1,32}$/;

export function randomHex(bytes: number): string {
  const buf = crypto.getRandomValues(new Uint8Array(bytes));
  return Array.from(buf, (b) => b.toString(16).padStart(2, "0")).join("");
}

/**
 * デバイス用トークン: `mgd_<userId>_<64桁の16進>`。
 * userId を含めるのは、/device への接続をグローバルな索引なしでユーザーの Durable Object に振り分けるため。
 * 秘密部分は 256bit。relay はハッシュだけを保存する。
 */
export function newDeviceToken(userId: string): string {
  if (!USER_ID_RE.test(userId)) throw new Error(`invalid user id: ${userId}`);
  return `${TOKEN_PREFIX}${userId}_${randomHex(32)}`;
}

/** トークンから userId を取り出す。形式が違えば null */
export function parseDeviceToken(token: string): { userId: string } | null {
  const m = /^mgd_([a-z0-9]{1,32})_([0-9a-f]{64})$/.exec(token);
  return m ? { userId: m[1] } : null;
}

export function newUploadId(): string {
  return `up_${randomHex(8)}`;
}

export function newDeviceId(): string {
  return `d_${randomHex(6)}`;
}

export async function sha256Hex(s: string): Promise<string> {
  const digest = await crypto.subtle.digest("SHA-256", new TextEncoder().encode(s));
  return Array.from(new Uint8Array(digest), (b) => b.toString(16).padStart(2, "0")).join("");
}

/** 長さが違っても時間が変わらない比較（DEV_API_KEY の照合用） */
export async function safeEqual(a: string, b: string): Promise<boolean> {
  const [ha, hb] = await Promise.all([sha256Hex(a), sha256Hex(b)]);
  let diff = 0;
  for (let i = 0; i < ha.length; i++) diff |= ha.charCodeAt(i) ^ hb.charCodeAt(i);
  return diff === 0;
}

export function bearer(req: Request): string | null {
  const h = req.headers.get("Authorization");
  const m = h ? /^Bearer\s+(\S+)$/i.exec(h) : null;
  return m ? m[1] : null;
}

export function json(data: unknown, status = 200, headers: HeadersInit = {}): Response {
  return new Response(JSON.stringify(data), {
    status,
    headers: { "Content-Type": "application/json; charset=utf-8", ...headers },
  });
}

export function errorJson(status: number, error: string, message?: string): Response {
  return json(message ? { error, message } : { error }, status);
}

export function nowSec(): number {
  return Math.floor(Date.now() / 1000);
}

/** 固定ウィンドウのレート制限（Durable Object のメモリ上。退避されたらリセットされるが、目的は暴走の抑止なので十分） */
export class RateLimiter {
  private windows = new Map<string, { start: number; count: number }>();
  constructor(
    private limit: number,
    private windowMs: number,
  ) {}

  allow(key: string): boolean {
    const now = Date.now();
    const w = this.windows.get(key);
    if (!w || now - w.start >= this.windowMs) {
      this.windows.set(key, { start: now, count: 1 });
      return true;
    }
    w.count++;
    return w.count <= this.limit;
  }
}
