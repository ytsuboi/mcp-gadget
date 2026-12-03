// ユーザーごとの Durable Object。そのユーザーのデバイス、トークン（ハッシュ）、預かった画像、テレメトリを持つ。
// 保存するのは最新の画像とテレメトリだけで、履歴は持たない。画像は変換せず、デバイスが描く（5章）。

import { DurableObject } from "cloudflare:workers";
import { ImageError, MAX_IMAGE_BYTES, STICKY_SCREEN, fetchImage, inspectImage, type ImageInfo, type Screen } from "./image";
import {
  MAX_DEVICE_MSG_BYTES,
  PING,
  PONG,
  parseDeviceMsg,
  type ConfigMsg,
  type RelayMsg,
  type TelemetryMsg,
} from "./protocol";
import { RateLimiter, bearer, errorJson, newDeviceId, newDeviceToken, newUploadId, nowSec, randomHex, safeEqual, sha256Hex } from "./util";
import { KEEP_VOICES, MAX_VOICE_PCM_BYTES, MAX_VOICE_SECONDS, MIN_VOICE_PCM_BYTES, VOICE_SAMPLE_RATE, pcmToWav, transcribe } from "./voice";

export const MAX_DEVICES_PER_USER = 10;
const DEFAULT_WAKE_INTERVAL_S = 900;
const DEFAULT_ACK_WAIT_MS = 30_000;
const UPLOAD_TTL_S = 600;
const MAX_PENDING_UPLOADS = 5;

/** 表示の指示。draw_url / draw_upload / show_status_screen に対応する */
export type DisplaySource =
  | { kind: "url"; url: string; row: number | undefined }
  | { kind: "upload"; uploadId: string; row: number | undefined }
  | { kind: "status" };

export interface UploadTicket {
  upload_id: string;
  upload_url: string;
  method: "PUT";
  accepted_types: string[];
  max_bytes: number;
  expires_at: string;
  device_id: string | null;
}

/** 画像アップロード（PUT）の結果。Worker がそのまま HTTP 応答にする */
export interface PutResult {
  status: number;
  body: { error?: string; message?: string; upload_id?: string; format?: string; bytes?: number; max_bytes?: number };
}

/** デバイスが画像を取りに来るパス。WebSocket の接続先と同じホスト */
export const imagePath = (version: number) => `/device/image/${version}`;

/** 伝言（録音）の音声を取りに行く URL。鍵を知っていれば取れる（伝言が残っている間） */
export const voicePath = (userId: string, id: number, key: string) => `/voice/${userId}/${id}?k=${key}`;

export interface VoiceMessage {
  id: number;
  device_id: string;
  device_name: string;
  recorded_at: string;
  duration_s: number;
  transcript: string | null;
  transcript_status: "pending" | "done" | "failed";
  audio_url: string;
}

/** 利用者側の誤り。メッセージはそのまま API / MCP クライアント（LLM）に返す */
export class UserError extends Error {}

/** DO の RPC 越しでは例外のクラスが保たれないので、利用者向けのエラーは値で返す */
export type Result<T> = { ok: true; value: T } | { ok: false; error: string };

async function result<T>(fn: () => T | Promise<T>): Promise<Result<T>> {
  try {
    return { ok: true, value: await fn() };
  } catch (e) {
    if (e instanceof UserError) return { ok: false, error: e.message };
    if (e instanceof ImageError) return { ok: false, error: e.message };
    throw e;
  }
}

type DeviceRow = {
  id: string;
  name: string;
  created_at: number;
  last_seen_at: number | null;
  last_connect_at: number | null;
  next_wake_at: number | null;
  fw: string | null;
  board: string | null;
  caps: string | null;
  /** hello の screen（JSON）。画面の大きさと色 */
  screen: string | null;
  wake_interval_s: number;
  temp_offset_c: number;
  rh_offset: number;
  /** 'image' か 'status'（ステータス画面に戻す） */
  desired_kind: string | null;
  desired_version: number;
  desired_at: number | null;
  applied_version: number;
  applied_at: number | null;
  /** 画面に出ているもの: 'image' / 'status' / null（不明） */
  screen_kind: string | null;
  screen_image_version: number | null;
  telemetry: string | null;
  telemetry_at: number | null;
};

type ImageRow = { version: number; format: string; row: number | null; data: ArrayBuffer };

export interface DeviceSummary {
  device_id: string;
  name: string;
  board: string | null;
  panel: Screen;
  online: boolean;
  last_seen_at: string | null;
  battery_pct: number | null;
}

export interface DeviceConfig {
  wake_interval_s: number;
  temp_offset_c: number;
  rh_offset: number;
}

export type DisplayStatus = "applied" | "sent" | "queued";

export interface DisplayResult {
  device_id: string;
  version: number;
  /** applied: デバイスが描いて ack 済み / sent: 接続中のデバイスに送ったが ack はまだ / queued: デバイスは寝ていて次の起床で反映 */
  status: DisplayStatus;
  expected_apply_at: string | null;
  image?: ImageInfo & { bytes: number };
  message: string;
}

interface Attachment {
  deviceId: string;
}

const iso = (sec: number | null | undefined): string | null => (sec ? new Date(sec * 1000).toISOString() : null);
const round1 = (n: number) => Math.round(n * 10) / 10;

export class UserStore extends DurableObject<Env> {
  private schemaReady = false;
  /** ack 待ち。setDisplay の呼び出し中だけメモリ上にある */
  private ackWaiters = new Map<string, { version: number; resolve: () => void }[]>();
  private msgLimiter = new RateLimiter(30, 60_000); // デバイスごと: 1分に30メッセージ
  private connectLimiter = new RateLimiter(20, 600_000); // デバイスごと: 10分に20回の接続
  private toolLimiter = new RateLimiter(60, 60_000); // ユーザーごと: 1分に60回のツール呼び出し
  private voiceLimiter = new RateLimiter(10, 600_000); // デバイスごと: 10分に10件の伝言

  constructor(ctx: DurableObjectState, env: Env) {
    super(ctx, env);
    this.ctx.setWebSocketAutoResponse(new WebSocketRequestResponsePair(PING, PONG));
  }

  private get sql(): SqlStorage {
    const sql = this.ctx.storage.sql;
    if (!this.schemaReady) {
      sql.exec(`CREATE TABLE IF NOT EXISTS devices (
        id TEXT PRIMARY KEY,
        name TEXT NOT NULL,
        token_hash TEXT NOT NULL UNIQUE,
        created_at INTEGER NOT NULL,
        last_seen_at INTEGER,
        last_connect_at INTEGER,
        next_wake_at INTEGER,
        fw TEXT, board TEXT, caps TEXT,
        wake_interval_s INTEGER NOT NULL DEFAULT ${DEFAULT_WAKE_INTERVAL_S},
        temp_offset_c REAL NOT NULL DEFAULT 0,
        rh_offset REAL NOT NULL DEFAULT 0,
        desired_kind TEXT,
        desired_version INTEGER NOT NULL DEFAULT 0,
        desired_at INTEGER,
        applied_version INTEGER NOT NULL DEFAULT 0,
        applied_at INTEGER,
        screen_kind TEXT,
        screen_image_version INTEGER,
        telemetry TEXT, telemetry_at INTEGER
      )`);
      // 最新の画像だけを持つ（JPEG か RGB565 をそのまま）。devices の SELECT * で読まないよう別表にする
      sql.exec(`CREATE TABLE IF NOT EXISTS images (
        device_id TEXT PRIMARY KEY,
        version INTEGER NOT NULL,
        format TEXT NOT NULL,
        row INTEGER,
        data BLOB NOT NULL
      )`);
      // アップロードされた画像。draw_upload で預かったら消す。期限切れはアラームで消す
      sql.exec(`CREATE TABLE IF NOT EXISTS uploads (
        id TEXT PRIMARY KEY,
        device_id TEXT,
        secret_hash TEXT NOT NULL,
        created_at INTEGER NOT NULL,
        expires_at INTEGER NOT NULL,
        format TEXT,
        data BLOB
      )`);
      // 伝言（録音）。デバイスごとに新しい KEEP_VOICES 件だけ持つ。audio_key は音声を取りに行く URL の鍵
      sql.exec(`CREATE TABLE IF NOT EXISTS voices (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        device_id TEXT NOT NULL,
        created_at INTEGER NOT NULL,
        duration_ms INTEGER NOT NULL,
        audio BLOB NOT NULL,
        audio_key TEXT NOT NULL,
        transcript TEXT,
        stt_status TEXT NOT NULL DEFAULT 'pending',
        stt_error TEXT
      )`);
      // 列を足す（既にある表に。CREATE TABLE IF NOT EXISTS では足されない）
      const cols = new Set(sql.exec<{ name: string }>("PRAGMA table_info(devices)").toArray().map((c) => c.name));
      if (!cols.has("screen")) sql.exec("ALTER TABLE devices ADD COLUMN screen TEXT"); // hello の screen（JSON）。0.5.0 から
      this.schemaReady = true;
    }
    return sql;
  }

  private device(id: string): DeviceRow | null {
    return this.sql.exec<DeviceRow>("SELECT * FROM devices WHERE id = ?", id).toArray()[0] ?? null;
  }

  private allDevices(): DeviceRow[] {
    return this.sql.exec<DeviceRow>("SELECT * FROM devices ORDER BY created_at").toArray();
  }

  private sockets(deviceId: string): WebSocket[] {
    return this.ctx.getWebSockets(deviceId);
  }

  private online(deviceId: string): boolean {
    return this.sockets(deviceId).length > 0;
  }

  /** device_id 省略時はデバイスが1台ならそれを使う */
  private resolve(deviceId: string | undefined): DeviceRow {
    if (deviceId) {
      const d = this.device(deviceId);
      if (!d) throw new UserError(`Unknown device_id "${deviceId}". Call list_devices to see available devices.`);
      return d;
    }
    const all = this.allDevices();
    if (all.length === 0) throw new UserError("No devices are registered for this account.");
    if (all.length > 1) {
      throw new UserError(
        `This account has ${all.length} devices; specify device_id (${all.map((d) => `${d.id} "${d.name}"`).join(", ")}).`,
      );
    }
    return all[0];
  }

  private limitTool(): void {
    if (!this.toolLimiter.allow("tool")) throw new UserError("Rate limit exceeded. Try again in a minute.");
  }

  private send(ws: WebSocket, msg: RelayMsg): void {
    try {
      ws.send(JSON.stringify(msg));
    } catch {
      // 切断済み。webSocketClose で片付く
    }
  }

  private configOf(d: DeviceRow): ConfigMsg {
    return {
      type: "config",
      name: d.name,
      wake_interval_s: d.wake_interval_s,
      temp_offset_c: d.temp_offset_c,
      rh_offset: d.rh_offset,
    };
  }

  private ackWaitMs(): number {
    const v = Number(this.env.ACK_WAIT_MS);
    return Number.isFinite(v) && v >= 0 ? v : DEFAULT_ACK_WAIT_MS;
  }

  // ---- 管理 API 向け ----

  async issueToken(userId: string, name: string): Promise<Result<{ device_id: string; name: string; token: string }>> {
    return result(async () => {
      const count = this.sql.exec<{ n: number }>("SELECT COUNT(*) AS n FROM devices").one().n;
      if (count >= MAX_DEVICES_PER_USER) throw new UserError(`Device limit reached (${MAX_DEVICES_PER_USER}).`);
      const token = newDeviceToken(userId);
      const id = newDeviceId();
      this.sql.exec(
        "INSERT INTO devices (id, name, token_hash, created_at) VALUES (?, ?, ?, ?)",
        id,
        name,
        await sha256Hex(token),
        nowSec(),
      );
      return { device_id: id, name, token };
    });
  }

  /** 登録済みのデバイスのトークンを発行し直す（Flasher で書き込み直したとき）。古いトークンは無効になり、接続中なら切断する */
  async rotateToken(userId: string, deviceId: string): Promise<Result<{ device_id: string; name: string; token: string }>> {
    return result(async () => {
      const d = this.device(deviceId);
      if (!d) throw new UserError(`Unknown device_id "${deviceId}".`);
      const token = newDeviceToken(userId);
      this.sql.exec("UPDATE devices SET token_hash = ? WHERE id = ?", await sha256Hex(token), d.id);
      for (const ws of this.sockets(d.id)) ws.close(4001, "token replaced");
      return { device_id: d.id, name: d.name, token };
    });
  }

  /** デバイスを削除する。トークンも無効になり、接続中なら切断する */
  async deleteDevice(deviceId: string): Promise<boolean> {
    const deleted = this.sql.exec("DELETE FROM devices WHERE id = ?", deviceId).rowsWritten > 0;
    this.sql.exec("DELETE FROM images WHERE device_id = ?", deviceId);
    this.sql.exec("DELETE FROM uploads WHERE device_id = ?", deviceId);
    this.sql.exec("DELETE FROM voices WHERE device_id = ?", deviceId);
    for (const ws of this.sockets(deviceId)) ws.close(4001, "device deleted");
    return deleted;
  }

  async setConfig(deviceId: string, patch: Partial<DeviceConfig>): Promise<Result<DeviceConfig>> {
    return result(async () => {
      const d = this.device(deviceId);
      if (!d) throw new UserError(`Unknown device_id "${deviceId}".`);
      const next: DeviceConfig = {
        wake_interval_s: patch.wake_interval_s ?? d.wake_interval_s,
        temp_offset_c: patch.temp_offset_c ?? d.temp_offset_c,
        rh_offset: patch.rh_offset ?? d.rh_offset,
      };
      if (!Number.isInteger(next.wake_interval_s) || next.wake_interval_s < 60 || next.wake_interval_s > 86_400) {
        throw new UserError("wake_interval_s must be an integer between 60 and 86400.");
      }
      if (Math.abs(next.temp_offset_c) > 20) throw new UserError("temp_offset_c must be between -20 and 20.");
      if (Math.abs(next.rh_offset) > 50) throw new UserError("rh_offset must be between -50 and 50.");
      this.sql.exec(
        "UPDATE devices SET wake_interval_s = ?, temp_offset_c = ?, rh_offset = ? WHERE id = ?",
        next.wake_interval_s,
        next.temp_offset_c,
        next.rh_offset,
        deviceId,
      );
      const updated = this.device(deviceId)!;
      for (const ws of this.sockets(deviceId)) this.send(ws, this.configOf(updated));
      return next;
    });
  }

  /** アカウント削除: このユーザーのデータをすべて消す */
  async deleteAccount(): Promise<void> {
    for (const ws of this.ctx.getWebSockets()) ws.close(4001, "account deleted");
    await this.ctx.storage.deleteAlarm();
    await this.ctx.storage.deleteAll();
    this.schemaReady = false;
  }

  // ---- MCP ツール向け ----

  async listDevices(): Promise<Result<DeviceSummary[]>> {
    return result(async () => {
      this.limitTool();
      return this.allDevices().map((d) => {
        const t = d.telemetry ? (JSON.parse(d.telemetry) as TelemetryMsg) : null;
        return {
          device_id: d.id,
          name: d.name,
          board: d.board,
          panel: this.screenOf(d),
          online: this.online(d.id),
          last_seen_at: iso(d.last_seen_at),
          battery_pct: t?.battery_pct ?? null,
        };
      });
    });
  }

  /** draw_url / draw_upload / show_status_screen */
  async setDisplay(deviceId: string | undefined, source: DisplaySource): Promise<Result<DisplayResult>> {
    return result(async () => {
      this.limitTool();
      const upload = source.kind === "upload" ? this.takeUpload(source.uploadId) : null;
      const d = this.resolve(deviceId ?? upload?.device_id ?? undefined);
      if (upload?.device_id && upload.device_id !== d.id) {
        throw new UserError(`Upload ${upload.id} was issued for device ${upload.device_id}, not ${d.id}.`);
      }

      // 画像を手に入れて確かめる（変換はしない）
      let image: { data: Uint8Array; info: ImageInfo; row: number | null } | null = null;
      if (source.kind !== "status") {
        const data = source.kind === "url" ? await fetchImage(source.url) : new Uint8Array(upload!.data);
        image = { data, info: inspectImage(data, source.row, this.screenOf(d)), row: source.row ?? null };
      }

      // 確かめた後で版を進める（URL の取得中に別の呼び出しが進めているかもしれないので、読み直す）
      const version = this.device(d.id)!.desired_version + 1;
      const now = nowSec();
      this.sql.exec(
        "UPDATE devices SET desired_version = ?, desired_kind = ?, desired_at = ? WHERE id = ?",
        version,
        image ? "image" : "status",
        now,
        d.id,
      );
      if (image) {
        this.sql.exec(
          `INSERT INTO images (device_id, version, format, row, data) VALUES (?, ?, ?, ?, ?)
           ON CONFLICT (device_id) DO UPDATE SET version = excluded.version, format = excluded.format, row = excluded.row, data = excluded.data`,
          d.id,
          version,
          image.info.format,
          image.row,
          image.data,
        );
      }
      // ステータス画面にしても最後の画像は捨てない。デバイスの「Show last image」で取り直せるようにする（2026-11-30）
      if (upload) this.sql.exec("DELETE FROM uploads WHERE id = ?", upload.id);

      const what = image ? "image" : "status screen";
      const base = { device_id: d.id, version, ...(image ? { image: { ...image.info, bytes: image.data.length } } : {}) };
      const sockets = this.sockets(d.id);
      if (sockets.length === 0) {
        const eta = this.nextWake(d);
        return {
          ...base,
          status: "queued",
          expected_apply_at: iso(eta),
          message: eta
            ? `The device is asleep with Wi-Fi off. The ${what} is stored and will be shown at its next scheduled wake (around ${iso(eta)}), or sooner if someone presses a button on it.`
            : `The device is offline. The ${what} is stored and will be shown when it next connects.`,
        };
      }

      const acked = this.waitAck(d.id, version, this.ackWaitMs());
      const msg = this.pendingMsg(d.id, version, image ? "image" : "status");
      for (const ws of sockets) this.send(ws, msg);
      if (await acked) {
        return {
          ...base,
          status: "applied",
          expected_apply_at: null,
          message: image
            ? "The image is drawn. It stays until someone taps the screen or show_status_screen is called."
            : "The status screen is back.",
        };
      }
      return {
        ...base,
        status: "sent",
        expected_apply_at: null,
        message: `Sent to the connected device, but it has not confirmed yet. The ${what} is stored and will be shown on the next wake if needed.`,
      };
    });
  }

  // ---- 画像アップロード ----

  /** get_upload_url: 短時間・1回限りの PUT 先を発行する */
  async createUpload(origin: string, userId: string, deviceId: string | undefined): Promise<Result<UploadTicket>> {
    return result(async () => {
      this.limitTool();
      this.purgeExpiredUploads();
      let device: string | null = null;
      if (deviceId) device = this.resolve(deviceId).id;
      else {
        const all = this.allDevices();
        if (all.length === 0) throw new UserError("No devices are registered for this account.");
        if (all.length === 1) device = all[0].id;
      }
      const pending = this.sql.exec<{ n: number }>("SELECT COUNT(*) AS n FROM uploads").one().n;
      if (pending >= MAX_PENDING_UPLOADS) {
        throw new UserError(`Too many pending uploads (${MAX_PENDING_UPLOADS}). Use them or wait until they expire.`);
      }
      const id = newUploadId();
      const secret = randomHex(32);
      const now = nowSec();
      const expires = now + UPLOAD_TTL_S;
      this.sql.exec(
        "INSERT INTO uploads (id, device_id, secret_hash, created_at, expires_at) VALUES (?, ?, ?, ?, ?)",
        id,
        device,
        await sha256Hex(secret),
        now,
        expires,
      );
      await this.scheduleUploadCleanup();
      return {
        upload_id: id,
        upload_url: `${origin}/upload/${userId}/${id}?k=${secret}`,
        method: "PUT",
        accepted_types: ["image/jpeg", "application/octet-stream (raw RGB565)"],
        max_bytes: MAX_IMAGE_BYTES,
        expires_at: iso(expires)!,
        device_id: device,
      };
    });
  }

  /** 画面の大きさと色。hello で知らせていなければ Sticky とみなす（0.5.0 より前のファーム） */
  private screenOf(d: { screen?: string | null } | null | undefined): Screen {
    if (!d?.screen) return STICKY_SCREEN;
    try {
      return JSON.parse(d.screen) as Screen;
    } catch {
      return STICKY_SCREEN;
    }
  }

  /** PUT /upload/...: 画像を受け取って保存する。1回限り。形式はここで確かめて、だめならすぐ断る */
  async putUpload(uploadId: string, secret: string, data: Uint8Array): Promise<PutResult> {
    const row = this.sql
      .exec<{ secret_hash: string; expires_at: number; format: string | null; device_id: string | null }>(
        "SELECT secret_hash, expires_at, format, device_id FROM uploads WHERE id = ?",
        uploadId,
      )
      .toArray()[0];
    if (!row || row.secret_hash !== (await sha256Hex(secret))) return { status: 404, body: { error: "not_found" } };
    if (row.expires_at < nowSec()) return { status: 410, body: { error: "expired" } };
    if (row.format) return { status: 409, body: { error: "already_uploaded" } };
    if (data.length > MAX_IMAGE_BYTES) return { status: 413, body: { error: "too_large", max_bytes: MAX_IMAGE_BYTES } };
    let info: ImageInfo;
    try {
      // 描くデバイスが決まっていればその画面で確かめる（決まっていなければ Sticky で。描くときにもう一度確かめる）
      info = inspectImage(data, undefined, this.screenOf(row.device_id ? this.device(row.device_id) : undefined));
    } catch (e) {
      if (e instanceof ImageError) return { status: 415, body: { error: "unsupported_image", message: e.message } };
      throw e;
    }
    this.sql.exec("UPDATE uploads SET format = ?, data = ? WHERE id = ?", info.format, data, uploadId);
    return {
      status: 200,
      body: {
        upload_id: uploadId,
        format: info.format,
        bytes: data.length,
        message: `Uploaded. Now call draw_upload with upload_id "${uploadId}".`,
      },
    };
  }

  /** draw_upload 用にアップロードを取り出す（消すのは預かってから） */
  private takeUpload(uploadId: string): { id: string; device_id: string | null; data: ArrayBuffer } {
    const row = this.sql
      .exec<{ id: string; device_id: string | null; expires_at: number; data: ArrayBuffer | null }>(
        "SELECT id, device_id, expires_at, data FROM uploads WHERE id = ?",
        uploadId,
      )
      .toArray()[0];
    if (!row || row.expires_at < nowSec()) {
      throw new UserError(`Unknown or expired upload_id "${uploadId}". Call get_upload_url again.`);
    }
    if (!row.data) throw new UserError(`Nothing has been uploaded to ${uploadId} yet. PUT the image to its upload_url first.`);
    return { id: row.id, device_id: row.device_id, data: row.data };
  }

  private purgeExpiredUploads(): void {
    this.sql.exec("DELETE FROM uploads WHERE expires_at < ?", nowSec());
  }

  private async scheduleUploadCleanup(): Promise<void> {
    const next = this.sql.exec<{ t: number | null }>("SELECT MIN(expires_at) AS t FROM uploads").one().t;
    if (next === null) return;
    const current = await this.ctx.storage.getAlarm();
    const at = (next + 1) * 1000;
    if (current === null || current > at) await this.ctx.storage.setAlarm(at);
  }

  /** 期限切れのアップロードを消す */
  async alarm(): Promise<void> {
    this.purgeExpiredUploads();
    await this.scheduleUploadCleanup();
  }

  // ---- センサーと状態 ----

  /** read_sensors（Muse の sensors.read に合わせた形。ただし古い値も null にせず age_s を付けて返す） */
  async readSensors(deviceId: string | undefined) {
    return result(async () => {
      this.limitTool();
      const d = this.resolve(deviceId);
      if (!d.telemetry || !d.telemetry_at) throw new UserError("No sensor readings have been received from this device yet.");
      const t = JSON.parse(d.telemetry) as TelemetryMsg;
      const age_s = Math.max(0, nowSec() - d.telemetry_at);
      return {
        device_id: d.id,
        temperature:
          t.temp_c_raw !== undefined
            ? { value: round1(t.temp_c_raw + d.temp_offset_c), unit: "celsius", raw: round1(t.temp_c_raw), age_s }
            : null,
        humidity:
          t.rh_raw !== undefined
            ? { value: round1(Math.min(100, Math.max(0, t.rh_raw + d.rh_offset))), unit: "percent_rh", raw: round1(t.rh_raw), age_s }
            : null,
        measured_at: iso(d.telemetry_at),
      };
    });
  }

  /** device_status（Muse の device.health に相当） */
  async deviceStatus(deviceId: string | undefined) {
    return result(async () => {
      this.limitTool();
      const d = this.resolve(deviceId);
      const online = this.online(d.id);
      const t = d.telemetry ? (JSON.parse(d.telemetry) as TelemetryMsg) : null;
      return {
        device_id: d.id,
        name: d.name,
        board: d.board,
        panel: this.screenOf(d),
        firmware: d.fw,
        capabilities: d.caps ? (JSON.parse(d.caps) as string[]) : [],
        online,
        last_seen_at: iso(d.last_seen_at),
        wake_interval_s: d.wake_interval_s,
        next_wake_expected_at: online ? null : iso(this.nextWake(d)),
        battery: t
          ? {
              pct: t.battery_pct ?? null,
              mv: t.battery_mv ?? null,
              charging: t.charging ?? null,
              usb_power: t.usb_powered ?? null,
              age_s: d.telemetry_at ? Math.max(0, nowSec() - d.telemetry_at) : null,
            }
          : null,
        rssi_dbm: t?.rssi ?? null,
        screen: d.screen_kind === "image" ? { showing: "image", image_version: d.screen_image_version } : { showing: d.screen_kind ?? "unknown" },
        display_version: d.desired_version,
        applied_version: d.applied_version,
        pending_display: d.desired_version > d.applied_version,
      };
    });
  }

  private pendingMsg(deviceId: string, version: number, kind: string): RelayMsg {
    if (kind !== "image") return { type: "show_status_screen", version };
    const img = this.sql
      .exec<{ format: string; row: number | null }>("SELECT format, row FROM images WHERE device_id = ?", deviceId)
      .toArray()[0];
    return {
      type: "display",
      version,
      image_url: imagePath(version),
      format: img?.format === "rgb565" ? "rgb565" : "jpeg",
      row: img?.row ?? null,
    };
  }

  /** 次の起床予想時刻（UNIX秒）。デバイスが知らせた時刻、なければ最終接続 + 起床間隔。過ぎていたら null */
  private nextWake(d: DeviceRow): number | null {
    const now = nowSec();
    if (d.next_wake_at && d.next_wake_at >= now) return d.next_wake_at;
    if (!d.last_seen_at) return null;
    const eta = d.last_seen_at + d.wake_interval_s;
    return eta >= now ? eta : null;
  }

  private waitAck(deviceId: string, version: number, ms: number): Promise<boolean> {
    return new Promise((resolve) => {
      const list = this.ackWaiters.get(deviceId) ?? [];
      const timer = setTimeout(() => {
        const l = this.ackWaiters.get(deviceId);
        if (l) this.ackWaiters.set(deviceId, l.filter((e) => e !== entry));
        resolve(false);
      }, ms);
      const entry = {
        version,
        resolve: () => {
          clearTimeout(timer);
          resolve(true);
        },
      };
      list.push(entry);
      this.ackWaiters.set(deviceId, list);
    });
  }

  // ---- デバイスの WebSocket と画像の取得 ----

  /**
   * デバイスからのリクエスト。Worker がトークンの userId でここに振り分ける
   *   GET /device                 WebSocket
   *   GET /device/image/<version> 画像（JPEG か RGB565。預かったものをそのまま）
   */
  async fetch(req: Request): Promise<Response> {
    const token = bearer(req);
    if (!token) return errorJson(401, "unauthorized");
    const hash = await sha256Hex(token);
    const d = this.sql.exec<DeviceRow>("SELECT * FROM devices WHERE token_hash = ?", hash).toArray()[0];
    if (!d) return errorJson(401, "unauthorized");

    const path = new URL(req.url).pathname;
    const m = /^\/device\/image\/(\d+)$/.exec(path);
    if (m) return this.serveImage(d, Number(m[1]), req);
    if (path === "/device/voice") return this.receiveVoice(d, req);
    if (path !== "/device") return errorJson(404, "not_found");

    if (req.headers.get("Upgrade")?.toLowerCase() !== "websocket") return errorJson(426, "upgrade_required");
    if (!this.connectLimiter.allow(d.id)) return errorJson(429, "rate_limited");

    // 同じデバイスの古い接続は閉じる（再接続で前の接続が残っている場合）
    for (const old of this.sockets(d.id)) old.close(4000, "replaced by new connection");

    const pair = new WebSocketPair();
    const [client, server] = [pair[0], pair[1]];
    this.ctx.acceptWebSocket(server, [d.id]);
    server.serializeAttachment({ deviceId: d.id } satisfies Attachment);
    const now = nowSec();
    this.sql.exec("UPDATE devices SET last_seen_at = ?, last_connect_at = ?, next_wake_at = NULL WHERE id = ?", now, now, d.id);
    return new Response(null, { status: 101, webSocket: client });
  }

  // ---- 伝言（録音） ----

  /** POST /device/voice: 16kHz・16bit・モノラルの PCM。WAV にして預かり、書き起こしは後で（応答を待たせない） */
  private async receiveVoice(d: DeviceRow, req: Request): Promise<Response> {
    if (req.method !== "POST") return new Response(null, { status: 405, headers: { Allow: "POST" } });
    if (Number(req.headers.get("X-Sample-Rate")) !== VOICE_SAMPLE_RATE) {
      return errorJson(400, "bad_request", `X-Sample-Rate must be ${VOICE_SAMPLE_RATE} (16-bit mono PCM, little-endian)`);
    }
    const len = Number(req.headers.get("Content-Length"));
    if (Number.isFinite(len) && len > MAX_VOICE_PCM_BYTES) return errorJson(413, "too_large", `max ${MAX_VOICE_SECONDS} s`);
    const pcm = new Uint8Array(await req.arrayBuffer());
    if (pcm.length > MAX_VOICE_PCM_BYTES) return errorJson(413, "too_large", `max ${MAX_VOICE_SECONDS} s`);
    if (pcm.length < MIN_VOICE_PCM_BYTES || pcm.length % 2) return errorJson(400, "bad_request", "too short or not 16-bit");
    if (!this.voiceLimiter.allow(d.id)) return errorJson(429, "rate_limited");

    const now = nowSec();
    const durationMs = Math.round((pcm.length / 2 / VOICE_SAMPLE_RATE) * 1000);
    const id = this.sql
      .exec<{ id: number }>(
        "INSERT INTO voices (device_id, created_at, duration_ms, audio, audio_key) VALUES (?, ?, ?, ?, ?) RETURNING id",
        d.id,
        now,
        durationMs,
        pcmToWav(pcm, VOICE_SAMPLE_RATE),
        randomHex(24),
      )
      .one().id;
    // 古いものを消す
    this.sql.exec(
      `DELETE FROM voices WHERE device_id = ? AND id NOT IN (SELECT id FROM voices WHERE device_id = ? ORDER BY id DESC LIMIT ${KEEP_VOICES})`,
      d.id,
      d.id,
    );
    this.sql.exec("UPDATE devices SET last_seen_at = ? WHERE id = ?", now, d.id);
    this.ctx.waitUntil(this.transcribeVoice(id));
    return new Response(JSON.stringify({ id, duration_ms: durationMs }), { status: 201, headers: { "Content-Type": "application/json" } });
  }

  private async transcribeVoice(id: number): Promise<void> {
    const row = this.sql.exec<{ audio: ArrayBuffer }>("SELECT audio FROM voices WHERE id = ?", id).toArray()[0];
    if (!row) return;
    try {
      const text = await transcribe(this.env, new Uint8Array(row.audio));
      this.sql.exec("UPDATE voices SET transcript = ?, stt_status = 'done', stt_error = NULL WHERE id = ?", text, id);
    } catch (e) {
      const msg = e instanceof Error ? e.message : String(e);
      console.warn(`[voice] transcription of ${id} failed: ${msg}`);
      this.sql.exec("UPDATE voices SET stt_status = 'failed', stt_error = ? WHERE id = ?", msg.slice(0, 200), id);
    }
  }

  /** read_voice_messages: 新しい順。書き起こしが途中（pending）のものは、少し待ってから返す */
  async readVoiceMessages(origin: string, userId: string, deviceId: string | undefined, limit: number): Promise<Result<VoiceMessage[]>> {
    return result(async () => {
      this.limitTool();
      const devices = deviceId ? [this.resolve(deviceId)] : this.allDevices();
      if (deviceId === undefined && devices.length === 0) throw new UserError("No devices are registered.");
      const names = new Map(devices.map((d) => [d.id, d.name]));
      const ids = [...names.keys()];
      const marks = ids.map(() => "?").join(",");
      type Row = { id: number; device_id: string; created_at: number; duration_ms: number; audio_key: string; transcript: string | null; stt_status: string };
      const select = () =>
        this.sql
          .exec<Row>(
            `SELECT id, device_id, created_at, duration_ms, audio_key, transcript, stt_status FROM voices WHERE device_id IN (${marks}) ORDER BY id DESC LIMIT ?`,
            ...ids,
            limit,
          )
          .toArray();
      let rows = select();
      // 録音の直後に呼ばれたときのために、書き起こしを最大10秒待つ
      for (let waited = 0; rows.some((r) => r.stt_status === "pending") && waited < 10_000; waited += 500) {
        await new Promise((r) => setTimeout(r, 500));
        rows = select();
      }
      return rows.map((r) => ({
        id: r.id,
        device_id: r.device_id,
        device_name: names.get(r.device_id) ?? r.device_id,
        recorded_at: iso(r.created_at)!,
        duration_s: Math.round(r.duration_ms / 100) / 10,
        transcript: r.stt_status === "done" ? r.transcript : null,
        transcript_status: (r.stt_status as VoiceMessage["transcript_status"]) ?? "pending",
        audio_url: origin + voicePath(userId, r.id, r.audio_key),
      }));
    });
  }

  /** GET /voice/<userId>/<id>?k=…（Worker から呼ぶ） */
  async voiceAudio(id: number, key: string): Promise<ArrayBuffer | null> {
    const row = this.sql.exec<{ audio: ArrayBuffer; audio_key: string }>("SELECT audio, audio_key FROM voices WHERE id = ?", id).toArray()[0];
    if (!row || !(await safeEqual(key, row.audio_key))) return null;
    return row.audio;
  }

  private serveImage(d: DeviceRow, version: number, req: Request): Response {
    if (req.method !== "GET") return new Response(null, { status: 405, headers: { Allow: "GET" } });
    if (!this.connectLimiter.allow(`img:${d.id}`)) return errorJson(429, "rate_limited");
    const img = this.sql
      .exec<ImageRow>("SELECT version, format, row, data FROM images WHERE device_id = ?", d.id)
      .toArray()[0];
    if (!img) return errorJson(404, "not_found");
    // 古い版を求められたら 410 と最新の版を返す。デバイスは最新の版を取り直す
    if (img.version !== version) {
      return new Response(JSON.stringify({ error: "gone", current_version: img.version }), {
        status: 410,
        headers: { "Content-Type": "application/json", "X-Image-Version": String(img.version) },
      });
    }
    this.sql.exec("UPDATE devices SET last_seen_at = ? WHERE id = ?", nowSec(), d.id);
    return new Response(img.data, {
      headers: {
        "Content-Type": img.format === "jpeg" ? "image/jpeg" : "application/octet-stream",
        "X-Image-Format": img.format,
        "X-Image-Version": String(img.version),
        ...(img.row !== null ? { "X-Image-Row": String(img.row) } : {}),
        "Cache-Control": "no-store",
      },
    });
  }

  async webSocketMessage(ws: WebSocket, raw: string | ArrayBuffer): Promise<void> {
    const { deviceId } = ws.deserializeAttachment() as Attachment;
    if (!this.msgLimiter.allow(deviceId)) {
      this.send(ws, { type: "error", error: "rate_limited" });
      ws.close(4008, "rate limited");
      return;
    }
    if (typeof raw !== "string" || raw.length > MAX_DEVICE_MSG_BYTES) {
      this.send(ws, { type: "error", error: "bad_message" });
      return;
    }
    const msg = parseDeviceMsg(raw);
    if (!msg) {
      this.send(ws, { type: "error", error: "bad_message" });
      return;
    }
    const d = this.device(deviceId);
    if (!d) {
      ws.close(4001, "device deleted");
      return;
    }
    const now = nowSec();

    switch (msg.type) {
      case "hello": {
        this.sql.exec(
          "UPDATE devices SET fw = ?, board = ?, caps = ?, screen = ?, last_seen_at = ? WHERE id = ?",
          msg.fw ?? null,
          msg.board ?? null,
          msg.caps ? JSON.stringify(msg.caps) : null,
          msg.screen ? JSON.stringify(msg.screen) : null,
          now,
          deviceId,
        );
        this.send(ws, this.configOf(d));
        if (d.desired_version > d.applied_version) {
          this.send(ws, this.pendingMsg(d.id, d.desired_version, d.desired_kind ?? "status"));
        }
        break;
      }
      case "telemetry": {
        const { type: _t, ...values } = msg;
        this.sql.exec(
          "UPDATE devices SET telemetry = ?, telemetry_at = ?, last_seen_at = ? WHERE id = ?",
          JSON.stringify(values),
          now,
          now,
          deviceId,
        );
        break;
      }
      case "ack": {
        if (msg.version > d.desired_version) {
          this.send(ws, { type: "error", error: "unknown_version" });
          break;
        }
        if (msg.version > d.applied_version) {
          // ack したのが最新の版なら、画面に出ているものも分かる
          const screen = msg.version === d.desired_version ? d.desired_kind : null;
          this.sql.exec(
            `UPDATE devices SET applied_version = ?, applied_at = ?, last_seen_at = ?,
             screen_kind = COALESCE(?, screen_kind), screen_image_version = CASE WHEN ? = 'image' THEN ? WHEN ? = 'status' THEN NULL ELSE screen_image_version END
             WHERE id = ?`,
            msg.version,
            now,
            now,
            screen,
            screen,
            msg.version,
            screen,
            deviceId,
          );
        }
        const waiters = this.ackWaiters.get(deviceId) ?? [];
        this.ackWaiters.set(
          deviceId,
          waiters.filter((w) => {
            if (w.version <= msg.version) {
              w.resolve();
              return false;
            }
            return true;
          }),
        );
        break;
      }
      case "screen": {
        this.sql.exec(
          "UPDATE devices SET screen_kind = ?, screen_image_version = ?, last_seen_at = ? WHERE id = ?",
          msg.image_version === null ? "status" : "image",
          msg.image_version,
          now,
          deviceId,
        );
        break;
      }
      case "sleep": {
        this.sql.exec("UPDATE devices SET next_wake_at = ?, last_seen_at = ? WHERE id = ?", now + msg.next_wake_s, now, deviceId);
        break;
      }
    }
  }

  async webSocketClose(ws: WebSocket, code: number, reason: string): Promise<void> {
    try {
      ws.close(code, reason);
    } catch {
      // すでに閉じている
    }
  }

  async webSocketError(_ws: WebSocket, _err: unknown): Promise<void> {
    // 何もしない。接続は閉じられ、getWebSockets から消える
  }
}
