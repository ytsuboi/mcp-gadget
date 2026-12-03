// デバイスとの WebSocket メッセージ。すべて JSON で `type` を持つ。

import { parseScreen, type Screen } from "./image";

// デバイス → relay
export interface HelloMsg {
  type: "hello";
  fw?: string;
  board?: string;
  caps?: string[];
  /** 画面の大きさと色（0.5.0 から。ないときは Sticky） */
  screen?: Screen;
}
export interface TelemetryMsg {
  type: "telemetry";
  temp_c_raw?: number;
  rh_raw?: number;
  battery_pct?: number;
  battery_mv?: number;
  charging?: boolean;
  usb_powered?: boolean;
  rssi?: number;
  /** デバイス側の測定時刻（UNIX秒）。時計が合っていないこともあるので参考値 */
  ts?: number;
}
/** 画像を描き終えた / ステータス画面に戻した */
export interface AckMsg {
  type: "ack";
  version: number;
}
/** 画面の中身が変わった（タップで画像を消したときなど）。null はステータス画面 */
export interface ScreenMsg {
  type: "screen";
  image_version: number | null;
}
/** これから Wi-Fi を切ってディープスリープに入る。次の定期起床までの秒数 */
export interface SleepMsg {
  type: "sleep";
  next_wake_s: number;
}
export type DeviceMsg = HelloMsg | TelemetryMsg | AckMsg | ScreenMsg | SleepMsg;

// relay → デバイス
export interface DisplayMsg {
  type: "display";
  version: number;
  /** 画像のパス（例: /device/image/3）。同じホストに Authorization: Bearer <デバイストークン> で GET する */
  image_url: string;
  format: "jpeg" | "rgb565";
  /** 描き始める行。null は既定（JPEG は縦方向の中央、RGB565 は0行目） */
  row: number | null;
}
export interface ShowStatusScreenMsg {
  type: "show_status_screen";
  version: number;
}
export interface ConfigMsg {
  type: "config";
  /** デバイス名（ステータス画面に出す） */
  name: string;
  wake_interval_s: number;
  temp_offset_c: number;
  rh_offset: number;
}
export interface ErrorMsg {
  type: "error";
  error: string;
}
export type RelayMsg = DisplayMsg | ShowStatusScreenMsg | ConfigMsg | ErrorMsg;

/** キープアライブ。Hibernation 中でも Durable Object を起こさずに応答される */
export const PING = '{"type":"ping"}';
export const PONG = '{"type":"pong"}';

export const MAX_DEVICE_MSG_BYTES = 2048;

function num(v: unknown): number | undefined {
  return typeof v === "number" && Number.isFinite(v) ? v : undefined;
}
function bool(v: unknown): boolean | undefined {
  return typeof v === "boolean" ? v : undefined;
}
function int(v: unknown): number | undefined {
  const n = num(v);
  return n !== undefined && Number.isInteger(n) ? n : undefined;
}

/** 受信メッセージの解析。知らない型や壊れたものは null */
export function parseDeviceMsg(raw: string): DeviceMsg | null {
  let m: unknown;
  try {
    m = JSON.parse(raw);
  } catch {
    return null;
  }
  if (!m || typeof m !== "object") return null;
  const o = m as Record<string, unknown>;
  switch (o.type) {
    case "hello":
      return {
        type: "hello",
        fw: typeof o.fw === "string" ? o.fw.slice(0, 64) : undefined,
        board: typeof o.board === "string" ? o.board.slice(0, 64) : undefined,
        caps: Array.isArray(o.caps)
          ? o.caps.filter((c): c is string => typeof c === "string").slice(0, 32).map((c) => c.slice(0, 32))
          : undefined,
        screen: parseScreen(o.screen) ?? undefined,
      };
    case "telemetry":
      return {
        type: "telemetry",
        temp_c_raw: num(o.temp_c_raw),
        rh_raw: num(o.rh_raw),
        battery_pct: num(o.battery_pct),
        battery_mv: num(o.battery_mv),
        charging: bool(o.charging),
        usb_powered: bool(o.usb_powered),
        rssi: num(o.rssi),
        ts: num(o.ts),
      };
    case "ack": {
      const v = int(o.version);
      return v !== undefined ? { type: "ack", version: v } : null;
    }
    case "screen": {
      if (o.image_version === null) return { type: "screen", image_version: null };
      const v = int(o.image_version);
      return v !== undefined ? { type: "screen", image_version: v } : null;
    }
    case "sleep": {
      const s = int(o.next_wake_s);
      return s !== undefined && s > 0 && s <= 7 * 86_400 ? { type: "sleep", next_wake_s: s } : null;
    }
    default:
      return null;
  }
}
