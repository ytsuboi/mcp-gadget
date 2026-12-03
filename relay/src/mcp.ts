// MCP サーバー（Streamable HTTP）。MCP のツールを公開する。
// セッションを持たない最小実装: POST で JSON-RPC を受け、application/json で返す（SSE は使わない）。
// 仕様上サーバーは SSE ではなく JSON で応答してよい。GET（サーバーからの通知ストリーム）は 405 を返す。
//
// 仕様の版は2つの世代に答える（同じ口で両方に答えてよい。2026-07-28 basic/versioning）。
// - 2026-07-28: ハンドシェイクなし。毎回のリクエストが MCP-Protocol-Version ヘッダーと _meta に版を載せ、
//   Mcp-Method（と tools/call なら Mcp-Name）ヘッダーが本文と一致しなければならない。server/discover で能力を返す
// - 2025-11-25 / 2025-06-18 / 2025-03-26: initialize から始める従来の流れ

import { ImageError, MAX_IMAGE_BYTES, checkRow } from "./image";
import type { Result, UserStore } from "./user-store";
import { json } from "./util";

/** initialize で話す従来の版 */
export const SUPPORTED_PROTOCOL_VERSIONS = ["2025-11-25", "2025-06-18", "2025-03-26"];
/** ハンドシェイクのない版 */
export const MODERN_PROTOCOL_VERSIONS = ["2026-07-28"];
const ALL_PROTOCOL_VERSIONS = [...MODERN_PROTOCOL_VERSIONS, ...SUPPORTED_PROTOCOL_VERSIONS];
/** ツールの一覧と discover の結果は全員共通で、デプロイまで変わらない */
const LIST_TTL_MS = 3_600_000;
const INSTRUCTIONS =
  "Tools for the user's MCP gadgets: small e-paper screens with sensors. Draw images on them with draw_url " +
  "(or get_upload_url and draw_upload). On battery a device turns Wi-Fi off when nobody is using it and wakes on a schedule, " +
  "so an image may be queued until its next wake and sensor readings may be minutes old.";
const SERVER_INFO = { name: "mcp-gadget", version: "0.2.0" };
const MAX_BODY_BYTES = 64 * 1024;

type JsonRpcId = string | number | null;
interface JsonRpcRequest {
  jsonrpc: "2.0";
  id?: JsonRpcId;
  method: string;
  params?: Record<string, unknown>;
}

const deviceIdProp = {
  device_id: {
    type: "string",
    description: "Target device ID from list_devices. May be omitted when the account has only one device.",
  },
};

// Muse の display.draw_url の row と同じ
const rowProp = {
  row: {
    type: "integer",
    minimum: 0,
    description: "Row to draw the top of the image at (below the screen height); by default a JPEG is centred down the screen and raw data starts at 0.",
  },
};

const readOnly = { readOnlyHint: true, openWorldHint: false };
const draws = { readOnlyHint: false, destructiveHint: false, idempotentHint: true, openWorldHint: false };

// 説明文は Muse の Sticky 版の display.draw_url（esp32/main/noise_control.cpp）に合わせ、眠っているときの扱いを足す。
// 画面の大きさと色は機種ごとに違うので、list_devices の screen を見てもらう
const screenDesc =
  "the gadget's e-paper screen. Its size and colors depend on the model; list_devices gives each gadget's panel " +
  "(width x height as drawn, and colors: gray4 = four gray levels, color6 = black, white, yellow, red, blue and green). " +
  "For example the reTerminal Sticky is 480x800 portrait gray4, the reTerminal E1001 800x480 landscape gray4, and the E1002 800x480 landscape color6. " +
  "Takes a baseline (not progressive) color JPEG " +
  "(save it as RGB even if it is black and white; grayscale JPEG is not supported), " +
  "shrunk 1/2, 1/4 or 1/8 on the device if needed and centred across, or raw RGB565 (high byte first, width x 2 bytes per row). " +
  "PNG is not supported. Images are dithered to the screen's colors. The panel refreshes the whole image at once and retains it without power " +
  "(a color6 screen takes about 30 seconds); " +
  "send one whole screen rather than several parts. A JPEG exactly the screen's size looks best. " +
  // 実機で確かめた見え方（2026-11-30）: 灰色の細い小さな字はかすれる
  "Draw text in black on white or white on black; small or thin text in gray comes out faint, so use gray for filled areas only. " +
  // E1002 の実機で比べた（2026-12-01）: 6色に近い平らな面は点なしで塗れるが、クリーム色・橙・空色・灰などは点の混ざりになって汚く見える
  "On a color6 screen, flat areas in the six colors (pure black, white, yellow, red, blue, green) come out solid; " +
  "any other color (cream, orange, pink, brown, sky blue, gray) and gradients become a mix of visible dots, " +
  "so for color6 draw flat, poster-like art in those six colors on a plain white background. " +
  // 実機の写真で比べた（2026-11-30）: 大きく太い字で要点を絞った画面が、机の上で一番読めた
  "It sits on a desk and is read from a step away, so use large, bold text and keep to a few points per screen. " +
  "The image stays until someone taps the screen (or presses the AI button) or show_status_screen is called. " +
  "If the device is asleep, the image is stored and drawn at its next wake (the result's status is queued, with the expected time); " +
  "if it is awake, the result comes when the image is drawn (status applied).";

export const TOOLS = [
  {
    name: "list_devices",
    title: "List devices",
    description:
      "List the user's gadgets with their name, board, panel (screen width, height and colors), whether they are online now, last connection time, and battery level. " +
      "Check the panel before drawing: sizes and colors differ between models.",
    inputSchema: { type: "object", properties: {}, additionalProperties: false },
    annotations: readOnly,
  },
  {
    name: "draw_url",
    title: "Draw an image from a URL",
    description: `Download an image and draw it on ${screenDesc} Up to ${MAX_IMAGE_BYTES / 1024 / 1024} MB.`,
    inputSchema: {
      type: "object",
      properties: {
        ...deviceIdProp,
        url: { type: "string", description: "http:// or https:// URL of the image." },
        ...rowProp,
      },
      required: ["url"],
      additionalProperties: false,
    },
    annotations: { ...draws, openWorldHint: true },
  },
  {
    name: "get_upload_url",
    title: "Get an image upload URL",
    description:
      "For agents that can make HTTP requests from their own environment (e.g. with a shell): get a one-time URL to upload " +
      "a baseline JPEG (or raw RGB565), then call draw_upload with the returned upload_id. Upload with an HTTP PUT of the file bytes, for example " +
      "`curl -X PUT --data-binary @screen.jpg -H 'Content-Type: image/jpeg' '<upload_url>'`. " +
      `The URL works once and expires in 10 minutes. Up to ${MAX_IMAGE_BYTES / 1024 / 1024} MB. ` +
      "The PUT is refused with an explanation if the device cannot draw the image (for example a PNG or a progressive JPEG).",
    inputSchema: { type: "object", properties: { ...deviceIdProp }, additionalProperties: false },
    annotations: { readOnlyHint: false, destructiveHint: false, idempotentHint: false, openWorldHint: false },
  },
  {
    name: "draw_upload",
    title: "Draw an uploaded image",
    description: `Draw an image uploaded with get_upload_url on ${screenDesc}`,
    inputSchema: {
      type: "object",
      properties: {
        ...deviceIdProp,
        upload_id: { type: "string", description: "The upload_id returned by get_upload_url." },
        ...rowProp,
      },
      required: ["upload_id"],
      additionalProperties: false,
    },
    annotations: draws,
  },
  {
    name: "show_status_screen",
    title: "Show the status screen",
    description:
      "Clear the image and bring back the status screen and the device's name. " +
      "If the device is asleep, this is stored and done at its next wake.",
    inputSchema: { type: "object", properties: { ...deviceIdProp }, additionalProperties: false },
    annotations: draws,
  },
  {
    name: "read_sensors",
    title: "Read sensors",
    description:
      "Read the gadget's latest temperature (celsius) and humidity (percent RH), corrected and raw. " +
      "The device reports while it is awake and at each scheduled wake, so each value has age_s: how many seconds old it is.",
    inputSchema: { type: "object", properties: { ...deviceIdProp }, additionalProperties: false },
    annotations: readOnly,
  },
  {
    name: "read_voice_messages",
    title: "Read voice messages",
    description:
      "Read the voice messages someone left on the gadget by holding its AI button (up to 30 seconds each; the newest 5 per gadget are kept), newest first. " +
      "Each has a machine transcript (speech-to-text; it can contain mistakes, especially names) and an audio_url to download the WAV (16 kHz mono) " +
      "if you can listen to audio. If a transcript is null, tell the user it could not be transcribed. Never guess or make up what was said.",
    inputSchema: {
      type: "object",
      properties: {
        ...deviceIdProp,
        limit: { type: "integer", minimum: 1, maximum: 5, description: "How many messages to return, newest first (default 3)." },
      },
      additionalProperties: false,
    },
    annotations: readOnly,
  },
  {
    name: "device_status",
    title: "Device status",
    description:
      "Show the gadget's battery (percent, mV, charging, USB power), Wi-Fi signal, firmware version, whether it is online, " +
      "when it is expected to wake next, what is on its screen, and whether an image is waiting to be drawn.",
    inputSchema: { type: "object", properties: { ...deviceIdProp }, additionalProperties: false },
    annotations: readOnly,
  },
] as const;

function rpcResult(id: JsonRpcId, result: unknown) {
  return { jsonrpc: "2.0", id, result };
}
function rpcError(id: JsonRpcId, code: number, message: string, data?: unknown) {
  return { jsonrpc: "2.0", id, error: data === undefined ? { code, message } : { code, message, data } };
}

function toolResult(data: unknown) {
  return {
    content: [{ type: "text", text: JSON.stringify(data, null, 2) }],
    structuredContent: Array.isArray(data) ? { devices: data } : data,
  };
}
function toolError(message: string) {
  return { content: [{ type: "text", text: message }], isError: true };
}

export interface McpContext {
  /** relay の外から見たオリジン（アップロードURLに使う） */
  origin: string;
  userId: string;
}

async function callTool(store: DurableObjectStub<UserStore>, ctx: McpContext, name: string, args: Record<string, unknown>) {
  const deviceId = typeof args.device_id === "string" && args.device_id !== "" ? args.device_id : undefined;
  let r: Result<unknown>;
  try {
    switch (name) {
      case "list_devices":
        r = await store.listDevices();
        break;
      case "draw_url": {
        if (typeof args.url !== "string" || args.url === "") return toolError("url is required");
        r = await store.setDisplay(deviceId, { kind: "url", url: args.url, row: checkRow(args.row) });
        break;
      }
      case "get_upload_url":
        r = await store.createUpload(ctx.origin, ctx.userId, deviceId);
        break;
      case "draw_upload": {
        if (typeof args.upload_id !== "string" || !/^up_[0-9a-f]{16}$/.test(args.upload_id)) {
          return toolError("upload_id must be an id returned by get_upload_url");
        }
        r = await store.setDisplay(deviceId, { kind: "upload", uploadId: args.upload_id, row: checkRow(args.row) });
        break;
      }
      case "show_status_screen":
        r = await store.setDisplay(deviceId, { kind: "status" });
        break;
      case "read_sensors":
        r = await store.readSensors(deviceId);
        break;
      case "device_status":
        r = await store.deviceStatus(deviceId);
        break;
      case "read_voice_messages": {
        const limit = typeof args.limit === "number" && Number.isInteger(args.limit) ? Math.min(5, Math.max(1, args.limit)) : 3;
        const v = await store.readVoiceMessages(ctx.origin, ctx.userId, deviceId, limit);
        if (!v.ok) return toolError(v.error);
        const note =
          v.value.length === 0
            ? "There are no voice messages."
            : "Transcripts are machine speech-to-text and can contain mistakes. If a transcript is null, say it could not be transcribed; do not guess what was said.";
        return { content: [{ type: "text", text: note + "\n" + JSON.stringify(v.value, null, 2) }], structuredContent: { messages: v.value } };
      }
      default:
        return null;
    }
  } catch (e) {
    if (e instanceof ImageError) return toolError(e.message);
    throw e;
  }
  return r.ok ? toolResult(r.value) : toolError(r.error);
}

async function handleMessage(store: DurableObjectStub<UserStore>, ctx: McpContext, msg: JsonRpcRequest): Promise<object | null> {
  const id = msg.id ?? null;
  const isNotification = msg.id === undefined;
  if (msg.jsonrpc !== "2.0" || typeof msg.method !== "string") {
    return isNotification ? null : rpcError(id, -32600, "Invalid Request");
  }
  if (isNotification) return null; // notifications/initialized など。応答しない

  switch (msg.method) {
    case "initialize": {
      const requested = msg.params?.protocolVersion;
      const protocolVersion =
        typeof requested === "string" && SUPPORTED_PROTOCOL_VERSIONS.includes(requested)
          ? requested
          : SUPPORTED_PROTOCOL_VERSIONS[0];
      return rpcResult(id, {
        protocolVersion,
        capabilities: { tools: { listChanged: false } },
        serverInfo: SERVER_INFO,
        instructions: INSTRUCTIONS,
      });
    }
    case "ping":
      return rpcResult(id, {});
    case "tools/list":
      return rpcResult(id, { tools: TOOLS });
    case "tools/call": {
      const name = msg.params?.name;
      const args = (msg.params?.arguments ?? {}) as Record<string, unknown>;
      if (typeof name !== "string" || typeof args !== "object" || args === null || Array.isArray(args)) {
        return rpcError(id, -32602, "Invalid params");
      }
      const result = await callTool(store, ctx, name, args);
      return result ? rpcResult(id, result) : rpcError(id, -32602, `Unknown tool: ${name}`);
    }
    default:
      return rpcError(id, -32601, `Method not found: ${msg.method}`);
  }
}

export async function handleMcp(req: Request, store: DurableObjectStub<UserStore>, ctx: McpContext): Promise<Response> {
  if (req.method !== "POST") return new Response(null, { status: 405, headers: { Allow: "POST" } });

  const pv = req.headers.get("MCP-Protocol-Version");
  if (pv && !ALL_PROTOCOL_VERSIONS.includes(pv)) {
    // 2026-07-28: 知らない版には 400 と -32022 で、対応する版を示す（クライアントはそこから選び直す）
    return json(
      rpcError(null, -32022, "Unsupported protocol version", { supported: ALL_PROTOCOL_VERSIONS, requested: pv }),
      400,
    );
  }

  const text = await req.text();
  if (text.length > MAX_BODY_BYTES) return json(rpcError(null, -32600, "Request too large"), 413);
  let body: unknown;
  try {
    body = JSON.parse(text);
  } catch {
    return json(rpcError(null, -32700, "Parse error"), 400);
  }

  if (pv && MODERN_PROTOCOL_VERSIONS.includes(pv)) return handleModern(req, pv, body, store, ctx);

  // 2025-03-26 はバッチを許していたので受ける
  if (Array.isArray(body)) {
    const results = (await Promise.all(body.map((m) => handleMessage(store, ctx, m as JsonRpcRequest)))).filter(Boolean);
    return results.length ? json(results) : new Response(null, { status: 202 });
  }
  if (!body || typeof body !== "object") return json(rpcError(null, -32600, "Invalid Request"), 400);
  const result = await handleMessage(store, ctx, body as JsonRpcRequest);
  return result ? json(result) : new Response(null, { status: 202 });
}

// ---- 2026-07-28 ----

/** Mcp-Name は ASCII にできない値を =?base64?…?= で送る。比べる前に戻す */
function decodeHeaderValue(v: string): string | null {
  const m = /^=\?base64\?([A-Za-z0-9+/=]*)\?=$/.exec(v);
  if (!m) return v;
  try {
    return new TextDecoder("utf-8", { fatal: true, ignoreBOM: false }).decode(Uint8Array.from(atob(m[1]), (c) => c.charCodeAt(0)));
  } catch {
    return null;
  }
}

function headerMismatch(id: JsonRpcId, message: string): Response {
  return json(rpcError(id, -32020, `Header mismatch: ${message}`), 400);
}

/** 結果に共通で付けるもの。serverInfo は表示とログのためだけ（自己申告） */
function modernResult(id: JsonRpcId, result: Record<string, unknown>) {
  return rpcResult(id, { resultType: "complete", ...result, _meta: { "io.modelcontextprotocol/serverInfo": SERVER_INFO } });
}

async function handleModern(
  req: Request,
  pv: string,
  body: unknown,
  store: DurableObjectStub<UserStore>,
  ctx: McpContext,
): Promise<Response> {
  // この版にバッチはない
  if (!body || typeof body !== "object" || Array.isArray(body)) return json(rpcError(null, -32600, "Invalid Request"), 400);
  const msg = body as JsonRpcRequest;
  const id = msg.id ?? null;
  if (msg.jsonrpc !== "2.0" || typeof msg.method !== "string") return json(rpcError(id, -32600, "Invalid Request"), 400);

  const method = req.headers.get("Mcp-Method");
  if (method === null) return headerMismatch(id, "Mcp-Method header is missing");
  if (method !== msg.method) return headerMismatch(id, `Mcp-Method header value '${method}' does not match body value '${msg.method}'`);

  // 通知（id なし）。この版は通知を定めていないが、受けても害はないので受け取って捨てる
  if (msg.id === undefined) return new Response(null, { status: 202 });

  const meta = (msg.params?._meta ?? {}) as Record<string, unknown>;
  const metaVersion = meta["io.modelcontextprotocol/protocolVersion"];
  if (typeof metaVersion !== "string" || typeof meta["io.modelcontextprotocol/clientCapabilities"] !== "object") {
    return json(rpcError(id, -32602, "Invalid params: _meta must carry protocolVersion and clientCapabilities"), 400);
  }
  if (metaVersion !== pv) {
    return headerMismatch(id, `MCP-Protocol-Version header value '${pv}' does not match body value '${metaVersion}'`);
  }

  switch (msg.method) {
    case "server/discover":
      return json(
        modernResult(id, {
          supportedVersions: ALL_PROTOCOL_VERSIONS,
          capabilities: { tools: {} },
          instructions: INSTRUCTIONS,
          ttlMs: LIST_TTL_MS,
          cacheScope: "public",
        }),
      );
    case "tools/list":
      return json(modernResult(id, { tools: TOOLS, ttlMs: LIST_TTL_MS, cacheScope: "public" }));
    case "tools/call": {
      const name = msg.params?.name;
      const raw = req.headers.get("Mcp-Name");
      if (raw === null) return headerMismatch(id, "Mcp-Name header is missing");
      const headerName = decodeHeaderValue(raw);
      if (headerName === null) return headerMismatch(id, "Mcp-Name header value is not valid base64 UTF-8");
      if (headerName !== name) return headerMismatch(id, `Mcp-Name header value '${headerName}' does not match body value '${String(name)}'`);
      const args = (msg.params?.arguments ?? {}) as Record<string, unknown>;
      if (typeof name !== "string" || typeof args !== "object" || args === null || Array.isArray(args)) {
        return json(rpcError(id, -32602, "Invalid params"));
      }
      const result = await callTool(store, ctx, name, args);
      return json(result ? modernResult(id, result) : rpcError(id, -32602, `Unknown tool: ${name}`));
    }
    default:
      // initialize と ping はこの版にない
      return json(rpcError(id, -32601, `Method not found: ${msg.method}`), 404);
  }
}
