// 預かる画像の確認
// relay は画像を変換しない。Muse の Sticky 版と同じく、デバイスが展開・縮小・4階調化して描く。
// ここでは、デバイスが扱える形式かと大きさだけを確かめる。
//
//   JPEG: ベースライン（SOF0）でカラー（YCbCr の3成分）のみ。プログレッシブ（SOF2）やグレースケールはデバイスの ROM デコーダ（TJpgDec）が扱えない。
//         デバイスが 1/2・1/4・1/8 に縮小して横方向の中央に置く。8分の1にしても収まらないものは断る（jpegScale）
//   RGB565: 加工していない画素。上位バイトが先、1行は画面の幅×2バイト。先頭2バイトが FF D8 でなければこちらとみなす（Muse と同じ）
//
// 画面の大きさと色はデバイスごとに違う。デバイスが hello で知らせる（知らせない古いファームは Sticky とみなす）

/** 画面（論理の向き）。colors: gray4 は4階調、color6 は Spectra 6 の6色 */
export interface Screen {
  width: number;
  height: number;
  colors: "gray4" | "color6";
}

/** reTerminal Sticky（hello に screen がないときの既定） */
export const STICKY_SCREEN: Screen = { width: 480, height: 800, colors: "gray4" };
export const MAX_IMAGE_BYTES = 1.5 * 1024 * 1024;

/** hello の screen を確かめる。おかしければ null */
export function parseScreen(v: unknown): Screen | null {
  if (!v || typeof v !== "object") return null;
  const o = v as Record<string, unknown>;
  const ok = (n: unknown) => typeof n === "number" && Number.isInteger(n) && n >= 64 && n <= 2048;
  if (!ok(o.width) || !ok(o.height) || (o.colors !== "gray4" && o.colors !== "color6")) return null;
  return { width: o.width as number, height: o.height as number, colors: o.colors };
}

export type ImageInfo =
  | { format: "jpeg"; width: number; height: number; /** デバイスが縮小する倍率（1, 2, 4, 8） */ scale: number }
  | { format: "rgb565"; rows: number };

export class ImageError extends Error {}

const isJpeg = (b: Uint8Array) => b.length >= 2 && b[0] === 0xff && b[1] === 0xd8;
const isPng = (b: Uint8Array) => b.length >= 4 && b[0] === 0x89 && b[1] === 0x50 && b[2] === 0x4e && b[3] === 0x47;

/**
 * デバイスが選ぶ縮小倍率（Muse の image_fetch.c の draw_jpeg と同じ）。
 * 幅480以内、かつ描き始める行から下（row 省略時は画面全体）に収まるまで 1/2・1/4・1/8 と縮める。収まらなければ null
 */
export function jpegScale(width: number, height: number, row: number | undefined, screen: Screen = STICKY_SCREEN): number | null {
  const avail = screen.height - (row ?? 0);
  for (let s = 0; s <= 3; s++) {
    if (width >> s <= screen.width && height >> s <= avail) return 1 << s;
  }
  return null;
}

/** JPEG のマーカーを読んで、フレームの種類と大きさを取り出す */
function jpegInfo(b: Uint8Array, row: number | undefined, screen: Screen): ImageInfo {
  const { width: WIDTH, height: HEIGHT } = screen;
  const dv = new DataView(b.buffer, b.byteOffset, b.byteLength);
  let p = 2;
  while (p + 4 <= b.length) {
    if (b[p] !== 0xff) throw new ImageError("JPEG is corrupt (bad marker)");
    const m = b[p + 1];
    if (m === 0xff) {
      p++;
      continue;
    }
    if (m === 0x01 || (m >= 0xd0 && m <= 0xd8)) {
      p += 2;
      continue;
    }
    if (m === 0xd9 || m === 0xda) break; // EOI / SOS の前に SOF があるはず
    const len = dv.getUint16(p + 2);
    if (len < 2 || p + 2 + len > b.length) throw new ImageError("JPEG is truncated");
    if (m >= 0xc0 && m <= 0xcf && m !== 0xc4 && m !== 0xc8 && m !== 0xcc) {
      if (m !== 0xc0) {
        const kind = m === 0xc2 ? "progressive" : m === 0xc1 ? "extended sequential" : "non-baseline";
        throw new ImageError(`only baseline JPEG is supported, this one is ${kind}; re-encode it as baseline (not progressive)`);
      }
      if (len < 9) throw new ImageError("JPEG is truncated");
      const height = dv.getUint16(p + 5);
      const width = dv.getUint16(p + 7);
      // 本体の ROM の JPEG デコーダは YCbCr の3成分だけを扱う（Muse の tools/image_for_display.py も RGB にしてから保存する）
      const components = b[p + 9];
      if (components !== 3) {
        throw new ImageError(
          `only color (3-component YCbCr) JPEG is supported, this one has ${components} component${components === 1 ? " (grayscale)" : "s"}; save it as an RGB JPEG`,
        );
      }
      if (width === 0 || height === 0) throw new ImageError("JPEG has no size");
      const scale = jpegScale(width, height, row, screen);
      if (scale === null) {
        const avail = HEIGHT - (row ?? 0);
        throw new ImageError(
          `JPEG is too large even at 1/8 scale (${width}x${height}; it must shrink to within ${WIDTH}x${avail}` +
            `${row ? ` below row ${row}` : ""}). ${WIDTH}x${HEIGHT} is best`,
        );
      }
      return { format: "jpeg", width, height, scale };
    }
    p += 2 + len;
  }
  throw new ImageError("JPEG has no frame header");
}

/** デバイスが描けるかを確かめる。row は描き始める行（省略時は JPEG を縦方向の中央に置く） */
export function inspectImage(b: Uint8Array, row: number | undefined, screen: Screen = STICKY_SCREEN): ImageInfo {
  const { width: WIDTH, height: HEIGHT } = screen;
  const RGB565_ROW_BYTES = WIDTH * 2;
  if (row !== undefined && row >= HEIGHT) throw new ImageError(`row must be an integer from 0 to ${HEIGHT - 1}`);
  if (b.length === 0) throw new ImageError("image is empty");
  if (b.length > MAX_IMAGE_BYTES) throw new ImageError(`image is too large (${b.length} bytes, max ${MAX_IMAGE_BYTES})`);
  if (isPng(b)) throw new ImageError("PNG is not supported; send a baseline JPEG (or raw RGB565)");
  if (isJpeg(b)) return jpegInfo(b, row, screen);
  if (b.length % RGB565_ROW_BYTES !== 0) {
    throw new ImageError(
      `not a JPEG, and not raw RGB565 either: raw data must be whole rows of ${RGB565_ROW_BYTES} bytes (${WIDTH} px, high byte first), got ${b.length} bytes`,
    );
  }
  const rows = b.length / RGB565_ROW_BYTES;
  if ((row ?? 0) + rows > HEIGHT) {
    throw new ImageError(`raw RGB565 has ${rows} rows; from row ${row ?? 0} it runs past the ${HEIGHT}-row screen`);
  }
  return { format: "rgb565", rows };
}

export function checkRow(v: unknown): number | undefined {
  if (v === undefined || v === null) return undefined;
  // 上限は画面の高さで、描くデバイスが決まってから inspectImage で確かめる
  if (typeof v !== "number" || !Number.isInteger(v) || v < 0 || v >= 2048) {
    throw new ImageError("row must be a non-negative integer");
  }
  return v;
}

// Workers の fetch は User-Agent を付けない。Wikimedia などはそれを 403 で断るので名乗る（2026-11-30、Gemini からの draw_url で判明）。
// 連絡先は入れない（立てた人ごとに違うため）
const FETCH_HEADERS = { "User-Agent": "mcp-gadget-relay/1.0", Accept: "image/jpeg, application/octet-stream;q=0.8, */*;q=0.5" };

/** URL から画像を取得する。http / https のみ、リダイレクトは3回まで（スキームは変えない。Muse と同じ）、サイズと時間に上限 */
export async function fetchImage(url: string, timeoutMs = 20_000): Promise<Uint8Array> {
  let u: URL;
  try {
    u = new URL(url);
  } catch {
    throw new ImageError("url is not a valid URL");
  }
  if (u.protocol !== "http:" && u.protocol !== "https:") throw new ImageError("url must be http:// or https://");
  const scheme = u.protocol;
  // AbortSignal.timeout はタイマーが残り続けて Durable Object が休めないので、終わったら止める
  const ctrl = new AbortController();
  const timer = setTimeout(() => ctrl.abort(new Error("timed out")), timeoutMs);
  try {
    return await fetchFollowing(u, scheme, ctrl.signal);
  } finally {
    clearTimeout(timer);
  }
}

async function fetchFollowing(start: URL, scheme: string, signal: AbortSignal): Promise<Uint8Array> {
  let u = start;
  let res: Response;
  for (let hop = 0; ; hop++) {
    try {
      res = await fetch(u, { redirect: "manual", signal, headers: FETCH_HEADERS });
    } catch (e) {
      throw new ImageError(`could not fetch the image: ${e instanceof Error ? e.message : String(e)}`);
    }
    const location = res.headers.get("Location");
    if (res.status >= 300 && res.status < 400 && location) {
      await res.body?.cancel();
      if (hop >= 3) throw new ImageError("too many redirects");
      u = new URL(location, u);
      if (u.protocol !== scheme) throw new ImageError("a redirect may not change http/https");
      continue;
    }
    break;
  }
  if (res.status !== 200) {
    await res.body?.cancel();
    throw new ImageError(`could not fetch the image: HTTP ${res.status}`);
  }
  const len = Number(res.headers.get("Content-Length"));
  if (Number.isFinite(len) && len > MAX_IMAGE_BYTES) {
    await res.body?.cancel();
    throw new ImageError(`image is too large (${len} bytes, max ${MAX_IMAGE_BYTES})`);
  }
  const data = await readLimited(res.body, MAX_IMAGE_BYTES);
  if (!data) throw new ImageError(`image is too large (max ${MAX_IMAGE_BYTES} bytes)`);
  return data;
}

/** ストリームを上限付きで読む。超えたら null */
export async function readLimited(body: ReadableStream<Uint8Array> | null, max: number): Promise<Uint8Array | null> {
  if (!body) return new Uint8Array();
  const chunks: Uint8Array[] = [];
  let total = 0;
  const reader = body.getReader();
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    total += value.length;
    if (total > max) {
      await reader.cancel();
      return null;
    }
    chunks.push(value);
  }
  const out = new Uint8Array(total);
  let off = 0;
  for (const c of chunks) {
    out.set(c, off);
    off += c.length;
  }
  return out;
}
