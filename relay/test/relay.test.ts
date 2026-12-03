import { env, exports } from "cloudflare:workers";
import { evictDurableObject, runDurableObjectAlarm, runInDurableObject } from "cloudflare:test";
import { beforeEach, describe, expect, it } from "vitest";
import { PNG_HEADER, fakeJpeg, rgb565 } from "./fixtures";

const BASE = "https://relay.test";
const KEY = "test-key";

function fetchRelay(path: string, init: RequestInit = {}): Promise<Response> {
  return exports.default.fetch(new Request(BASE + path, init));
}

function api(path: string, method = "GET", body?: unknown): Promise<Response> {
  return fetchRelay(path, {
    method,
    headers: { Authorization: `Bearer ${KEY}`, "Content-Type": "application/json" },
    body: body === undefined ? undefined : JSON.stringify(body),
  });
}

let rpcId = 0;
async function mcp(method: string, params?: unknown): Promise<any> {
  const res = await fetchRelay("/mcp", {
    method: "POST",
    headers: { Authorization: `Bearer ${KEY}`, "Content-Type": "application/json", Accept: "application/json, text/event-stream" },
    body: JSON.stringify({ jsonrpc: "2.0", id: ++rpcId, method, params }),
  });
  expect(res.status).toBe(200);
  return res.json();
}

async function tool(name: string, args: Record<string, unknown> = {}): Promise<{ isError?: boolean; data: any; text: string }> {
  const r = await mcp("tools/call", { name, arguments: args });
  expect(r.error).toBeUndefined();
  return { isError: r.result.isError, data: r.result.structuredContent, text: r.result.content[0].text };
}

async function issue(name = "sticky"): Promise<{ device_id: string; token: string }> {
  const res = await api("/api/tokens", "POST", { name });
  expect(res.status).toBe(201);
  return res.json();
}

/** デバイスとして画像を取りに行く。本文を読み切る（読み切らないとリクエストが終わらず、後の evict が待たされる） */
async function fetchImage(token: string, path: string): Promise<{ res: Response; body: Uint8Array }> {
  const res = await fetchRelay(path, { headers: { Authorization: `Bearer ${token}` } });
  return { res, body: new Uint8Array(await res.arrayBuffer()) };
}

/** テスト用のデバイス。受信したメッセージを溜めて、型ごとに待てる */
class FakeDevice {
  private inbox: any[] = [];
  private waiters: { type: string; resolve: (m: any) => void }[] = [];
  closed: { code: number; reason: string } | null = null;

  private constructor(public ws: WebSocket) {
    ws.addEventListener("message", (ev) => {
      const msg = JSON.parse(ev.data as string);
      const i = this.waiters.findIndex((w) => w.type === msg.type);
      if (i >= 0) this.waiters.splice(i, 1)[0].resolve(msg);
      else this.inbox.push(msg);
    });
    ws.addEventListener("close", (ev) => {
      this.closed = { code: ev.code, reason: ev.reason };
      try {
        ws.close(ev.code === 1005 ? 1000 : ev.code, ev.reason);
      } catch {
        // すでに閉じている
      }
    });
  }

  static async connect(token: string): Promise<FakeDevice> {
    const res = await fetchRelay("/device", { headers: { Upgrade: "websocket", Authorization: `Bearer ${token}` } });
    expect(res.status).toBe(101);
    const ws = res.webSocket!;
    ws.accept();
    return new FakeDevice(ws);
  }

  /** 接続して hello を送り、config を受け取る */
  static async wake(token: string): Promise<FakeDevice> {
    const d = await FakeDevice.connect(token);
    d.send({ type: "hello", fw: "0.2.0", board: "reterminal-sticky", caps: ["epd-gray2", "sht4x"] });
    await d.next("config");
    return d;
  }

  send(msg: unknown) {
    this.ws.send(JSON.stringify(msg));
  }

  next(type: string, ms = 2000): Promise<any> {
    const i = this.inbox.findIndex((m) => m.type === type);
    if (i >= 0) return Promise.resolve(this.inbox.splice(i, 1)[0]);
    return new Promise((resolve, reject) => {
      const w = { type, resolve };
      this.waiters.push(w);
      setTimeout(() => {
        this.waiters = this.waiters.filter((x) => x !== w);
        reject(new Error(`timeout waiting for ${type}`));
      }, ms);
    });
  }

  has(type: string): boolean {
    return this.inbox.some((m) => m.type === type);
  }
}

const tick = (ms = 50) => new Promise((r) => setTimeout(r, ms));
const stub = () => env.USER_STORE.get(env.USER_STORE.idFromName("dev"));

beforeEach(async () => {
  expect((await api("/api/account", "DELETE")).status).toBe(204);
});

describe("auth", () => {
  it("rejects /mcp and /api without the key", async () => {
    expect((await fetchRelay("/mcp", { method: "POST", body: "{}" })).status).toBe(401);
    const bad = await fetchRelay("/api/devices", { headers: { Authorization: "Bearer wrong" } });
    expect(bad.status).toBe(401);
  });

  it("rejects device connections with malformed or unknown tokens", async () => {
    const h = (t: string) => ({ headers: { Upgrade: "websocket", Authorization: `Bearer ${t}` } });
    expect((await fetchRelay("/device", h("nope"))).status).toBe(401);
    expect((await fetchRelay("/device", h(`mgd_dev_${"0".repeat(64)}`))).status).toBe(401);
  });

  it("stores only the token hash", async () => {
    const { token } = await issue();
    expect(token).toMatch(/^mgd_dev_[0-9a-f]{64}$/);
    const rows = await runInDurableObject(stub(), (_i, state) => state.storage.sql.exec("SELECT * FROM devices").toArray());
    expect(JSON.stringify(rows)).not.toContain(token);
  });
});

describe("mcp protocol", () => {
  it("initializes and lists the Muse-style tools", async () => {
    const init = await mcp("initialize", {
      protocolVersion: "2025-06-18",
      capabilities: {},
      clientInfo: { name: "test", version: "0" },
    });
    expect(init.result.protocolVersion).toBe("2025-06-18");
    expect(init.result.capabilities.tools).toBeDefined();

    const list = await mcp("tools/list");
    expect(list.result.tools.map((t: any) => t.name)).toEqual([
      "list_devices",
      "draw_url",
      "get_upload_url",
      "draw_upload",
      "show_status_screen",
      "read_sensors",
      "read_voice_messages",
      "device_status",
    ]);
    const draw = list.result.tools.find((t: any) => t.name === "draw_url");
    expect(draw.annotations.readOnlyHint).toBe(false);
    expect(draw.description).toContain("baseline (not progressive) color JPEG");
    expect(draw.inputSchema.properties.row.type).toBe("integer");
  });

  it("falls back to the latest protocol version for unknown ones", async () => {
    const init = await mcp("initialize", { protocolVersion: "1999-01-01", capabilities: {} });
    expect(init.result.protocolVersion).toBe("2025-11-25");
  });

  it("answers notifications with 202 and GET with 405", async () => {
    const h = { Authorization: `Bearer ${KEY}`, "Content-Type": "application/json" };
    const n = await fetchRelay("/mcp", {
      method: "POST",
      headers: h,
      body: JSON.stringify({ jsonrpc: "2.0", method: "notifications/initialized" }),
    });
    expect(n.status).toBe(202);
    expect((await fetchRelay("/mcp", { headers: h })).status).toBe(405);
  });

  it("returns method-not-found and unknown-tool errors", async () => {
    expect((await mcp("nope")).error.code).toBe(-32601);
    expect((await mcp("tools/call", { name: "show_note", arguments: {} })).error.code).toBe(-32602);
  });
});

describe("mcp protocol 2026-07-28", () => {
  const V = "2026-07-28";
  const meta = { "io.modelcontextprotocol/protocolVersion": V, "io.modelcontextprotocol/clientCapabilities": {} };

  function modern(method: string, params: Record<string, unknown> = {}, extra: Record<string, string> = {}, id: number | null = ++rpcId) {
    const headers: Record<string, string> = {
      Authorization: `Bearer ${KEY}`,
      "Content-Type": "application/json",
      Accept: "application/json, text/event-stream",
      "MCP-Protocol-Version": V,
      "Mcp-Method": method,
      ...extra,
    };
    const msg: Record<string, unknown> = { jsonrpc: "2.0", method, params: { _meta: meta, ...params } };
    if (id !== null) msg.id = id;
    return fetchRelay("/mcp", { method: "POST", headers, body: JSON.stringify(msg) });
  }

  it("answers server/discover without a handshake", async () => {
    const res = await modern("server/discover");
    expect(res.status).toBe(200);
    const r = (await res.json()) as any;
    expect(r.result.resultType).toBe("complete");
    expect(r.result.supportedVersions).toEqual(["2026-07-28", "2025-11-25", "2025-06-18", "2025-03-26"]);
    expect(r.result.capabilities.tools).toBeDefined();
    expect(r.result.instructions).toContain("e-paper");
    expect(r.result.ttlMs).toBeGreaterThan(0);
    expect(r.result.cacheScope).toBe("public");
    expect(r.result._meta["io.modelcontextprotocol/serverInfo"].name).toBe("mcp-gadget");
  });

  it("lists tools with cache fields and calls one with Mcp-Name", async () => {
    const list = (await (await modern("tools/list")).json()) as any;
    expect(list.result.tools).toHaveLength(8);
    expect(list.result.cacheScope).toBe("public");
    const call = await modern("tools/call", { name: "list_devices", arguments: {} }, { "Mcp-Name": "list_devices" });
    expect(call.status).toBe(200);
    const r = (await call.json()) as any;
    expect(r.result.resultType).toBe("complete");
    expect(r.result.structuredContent.devices).toEqual([]);
  });

  it("accepts a base64-encoded Mcp-Name", async () => {
    const res = await modern("tools/call", { name: "list_devices", arguments: {} }, { "Mcp-Name": `=?base64?${btoa("list_devices")}?=` });
    expect(res.status).toBe(200);
  });

  it("rejects headers that disagree with the body with 400 and -32020", async () => {
    const cases: Response[] = [
      await modern("tools/list", {}, { "Mcp-Method": "tools/call" }),
      await modern("tools/call", { name: "list_devices", arguments: {} }), // Mcp-Name がない
      await modern("tools/call", { name: "list_devices", arguments: {} }, { "Mcp-Name": "read_sensors" }),
    ];
    for (const res of cases) {
      expect(res.status).toBe(400);
      expect(((await res.json()) as any).error.code).toBe(-32020);
    }
    const noMethod = await fetchRelay("/mcp", {
      method: "POST",
      headers: { Authorization: `Bearer ${KEY}`, "Content-Type": "application/json", "MCP-Protocol-Version": V },
      body: JSON.stringify({ jsonrpc: "2.0", id: 1, method: "tools/list", params: { _meta: meta } }),
    });
    expect(noMethod.status).toBe(400);
    expect(((await noMethod.json()) as any).error.code).toBe(-32020);
  });

  it("rejects a _meta version that disagrees with the header, and missing _meta", async () => {
    const res = await fetchRelay("/mcp", {
      method: "POST",
      headers: { Authorization: `Bearer ${KEY}`, "Content-Type": "application/json", "MCP-Protocol-Version": V, "Mcp-Method": "tools/list" },
      body: JSON.stringify({
        jsonrpc: "2.0",
        id: 1,
        method: "tools/list",
        params: { _meta: { ...meta, "io.modelcontextprotocol/protocolVersion": "2025-11-25" } },
      }),
    });
    expect(res.status).toBe(400);
    expect(((await res.json()) as any).error.code).toBe(-32020);
    const bare = await fetchRelay("/mcp", {
      method: "POST",
      headers: { Authorization: `Bearer ${KEY}`, "Content-Type": "application/json", "MCP-Protocol-Version": V, "Mcp-Method": "tools/list" },
      body: JSON.stringify({ jsonrpc: "2.0", id: 1, method: "tools/list" }),
    });
    expect(bare.status).toBe(400);
    expect(((await bare.json()) as any).error.code).toBe(-32602);
  });

  it("returns 404 for methods this version removed", async () => {
    for (const m of ["initialize", "ping"]) {
      const res = await modern(m);
      expect(res.status).toBe(404);
      expect(((await res.json()) as any).error.code).toBe(-32601);
    }
  });

  it("answers an unknown version with 400, -32022 and the supported list", async () => {
    const res = await fetchRelay("/mcp", {
      method: "POST",
      headers: { Authorization: `Bearer ${KEY}`, "Content-Type": "application/json", "MCP-Protocol-Version": "2099-01-01" },
      body: JSON.stringify({ jsonrpc: "2.0", id: 1, method: "tools/list" }),
    });
    expect(res.status).toBe(400);
    const r = (await res.json()) as any;
    expect(r.error.code).toBe(-32022);
    expect(r.error.data).toEqual({ supported: ["2026-07-28", "2025-11-25", "2025-06-18", "2025-03-26"], requested: "2099-01-01" });
  });

  it("accepts notifications with 202", async () => {
    expect((await modern("notifications/cancelled", {}, {}, null)).status).toBe(202);
  });
});

describe("draw_url", () => {
  it("stores the image while the device sleeps and delivers it unchanged on the next wake", async () => {
    const { device_id, token } = await issue();
    const r = await tool("draw_url", { url: "https://images.test/screen.jpg" });
    expect(r.isError).toBeFalsy();
    expect(r.data).toMatchObject({ device_id, version: 1, status: "queued", image: { format: "jpeg", width: 480, height: 800, scale: 1 } });

    const dev = await FakeDevice.wake(token);
    const disp = await dev.next("display");
    expect(disp).toEqual({ type: "display", version: 1, image_url: "/device/image/1", format: "jpeg", row: null });
    const { res, body } = await fetchImage(token, disp.image_url);
    expect(res.status).toBe(200);
    expect(res.headers.get("Content-Type")).toBe("image/jpeg");
    expect(res.headers.get("X-Image-Format")).toBe("jpeg");
    expect([...body]).toEqual([...fakeJpeg(480, 800)]); // 変換していない

    dev.send({ type: "ack", version: 1 });
    await tick();
    const st = await tool("device_status");
    expect(st.data).toMatchObject({ applied_version: 1, pending_display: false, screen: { showing: "image", image_version: 1 } });

    // 描いた後は再接続しても送り直さない
    dev.ws.close(1000, "sleep");
    await tick();
    const dev2 = await FakeDevice.wake(token);
    await tick(100);
    expect(dev2.has("display")).toBe(false);
  });

  it("reports applied when the awake device draws it in time", async () => {
    const { token } = await issue();
    const dev = await FakeDevice.wake(token);
    const pending = tool("draw_url", { url: "https://images.test/screen.jpg", row: 0 });
    const disp = await dev.next("display");
    expect(disp.row).toBe(0);
    const img = await fetchImage(token, disp.image_url);
    expect(img.res.headers.get("X-Image-Row")).toBe("0");
    dev.send({ type: "ack", version: disp.version });
    const r = await pending;
    expect(r.data.status).toBe("applied");
    expect(r.data.message).toContain("until someone taps the screen");
  });

  it("reports sent when the awake device does not ack in time", async () => {
    const { token } = await issue();
    const dev = await FakeDevice.wake(token);
    const r = await tool("draw_url", { url: "https://images.test/raw.rgb565" });
    expect(r.data).toMatchObject({ status: "sent", image: { format: "rgb565", rows: 100 } });
    const disp = await dev.next("display");
    expect(disp.format).toBe("rgb565");
    const img = await fetchImage(token, disp.image_url);
    expect(img.res.headers.get("Content-Type")).toBe("application/octet-stream");
    expect(img.body.length).toBe(100 * 960);
  });

  it("follows up to three same-scheme redirects", async () => {
    await issue();
    expect((await tool("draw_url", { url: "https://images.test/redirect" })).isError).toBeFalsy();
    expect((await tool("draw_url", { url: "https://images.test/loop" })).text).toContain("too many redirects");
  });

  it("refuses images the device cannot draw", async () => {
    await issue();
    const cases: [string, string][] = [
      ["https://images.test/progressive.jpg", "only baseline JPEG"],
      ["https://images.test/gray.jpg", "grayscale"],
      ["https://images.test/image.png", "PNG is not supported"],
      ["https://images.test/wide.jpg", "too large even at 1/8 scale"],
      ["https://images.test/big.jpg", "too large"],
      ["https://images.test/missing", "HTTP 404"],
      ["ftp://images.test/screen.jpg", "http:// or https://"],
      ["not a url", "not a valid URL"],
    ];
    for (const [url, msg] of cases) {
      const r = await tool("draw_url", { url });
      expect(r.isError, url).toBe(true);
      expect(r.text, url).toContain(msg);
    }
    expect((await tool("draw_url", { url: "https://images.test/screen.jpg", row: 800 })).text).toContain("row must be");
    // 何も預かっていない
    expect((await tool("device_status")).data.display_version).toBe(0);
  });

  it("works out the device's shrink factor like Muse, below the row", async () => {
    await issue();
    // 480×800 は row 0 なら等倍、row 1 からだと 1/2（高さ800が799行に収まらない）
    expect((await tool("draw_url", { url: "https://images.test/screen.jpg", row: 1 })).data.image.scale).toBe(2);
    // デバイスは切り捨て（>>）で縮める: 6407 >> 3 = 800 は収まり、6408 >> 3 = 801 は収まらない
    const { jpegScale } = await import("../src/image");
    expect(jpegScale(480, 6407, undefined)).toBe(8);
    expect(jpegScale(480, 6408, undefined)).toBeNull();
    expect(jpegScale(3847, 100, undefined)).toBe(8);
    expect(jpegScale(3848, 100, undefined)).toBeNull();
    expect(jpegScale(960, 1600, 400)).toBe(4);
  });

  it("refuses raw RGB565 that runs past the screen", async () => {
    await issue();
    expect((await tool("draw_url", { url: "https://images.test/raw.rgb565", row: 750 })).text).toContain("runs past");
  });

  it("serves only the current image to the owning device", async () => {
    const a = await issue("a");
    const b = await issue("b");
    await tool("draw_url", { url: "https://images.test/screen.jpg", device_id: a.device_id });
    await tool("draw_url", { url: "https://images.test/screen.jpg", device_id: a.device_id });
    const old = await fetchImage(a.token, "/device/image/1");
    expect(old.res.status).toBe(410);
    expect(JSON.parse(new TextDecoder().decode(old.body))).toEqual({ error: "gone", current_version: 2 });
    expect((await fetchImage(b.token, "/device/image/2")).res.status).toBe(404);
    const anon = await fetchRelay("/device/image/2");
    expect(anon.status).toBe(401);
    await anon.arrayBuffer();
  });

  it("requires device_id when there are several devices", async () => {
    const a = await issue("kitchen");
    await issue("desk");
    const r = await tool("draw_url", { url: "https://images.test/screen.jpg" });
    expect(r.text).toContain("specify device_id");
    expect((await tool("draw_url", { url: "https://images.test/screen.jpg", device_id: a.device_id })).isError).toBeFalsy();
    expect((await tool("draw_url", { url: "https://images.test/screen.jpg", device_id: "d_nope" })).isError).toBe(true);
  });

  it("accepts acks after the Durable Object hibernates", async () => {
    const { token } = await issue();
    const dev = await FakeDevice.wake(token);
    await tool("draw_url", { url: "https://images.test/screen.jpg" });
    const disp = await dev.next("display");
    await evictDurableObject(stub());
    dev.send({ type: "ack", version: disp.version });
    await tick(100);
    const st = await tool("device_status");
    expect(st.data).toMatchObject({ online: true, applied_version: disp.version, pending_display: false });
  });
});

describe("show_status_screen and the screen state", () => {
  it("queues the status screen and sends it on wake", async () => {
    const { token } = await issue();
    await tool("draw_url", { url: "https://images.test/screen.jpg" });
    const r = await tool("show_status_screen");
    expect(r.data).toMatchObject({ version: 2, status: "queued" });
    expect(r.data.image).toBeUndefined();

    const dev = await FakeDevice.wake(token);
    expect(await dev.next("show_status_screen")).toEqual({ type: "show_status_screen", version: 2 });
    expect(dev.has("display")).toBe(false);
    // 最後の画像は持ったまま（デバイスの「Show last image」で取り直せる）
    const last = await fetchImage(token, "/device/image/1");
    expect(last.res.status).toBe(200);
    expect(last.res.headers.get("X-Image-Version")).toBe("1");
    dev.send({ type: "ack", version: 2 });
    await tick();
    expect((await tool("device_status")).data.screen).toEqual({ showing: "status" });
  });

  it("records when someone taps the image away", async () => {
    const { token } = await issue();
    const dev = await FakeDevice.wake(token);
    const pending = tool("draw_url", { url: "https://images.test/screen.jpg" });
    dev.send({ type: "ack", version: (await dev.next("display")).version });
    await pending;
    expect((await tool("device_status")).data.screen).toEqual({ showing: "image", image_version: 1 });
    dev.send({ type: "screen", image_version: null });
    await tick();
    expect((await tool("device_status")).data.screen).toEqual({ showing: "status" });
  });
});

describe("sleep and wake", () => {
  it("uses the device's next scheduled wake for the expected time", async () => {
    const { token } = await issue();
    const dev = await FakeDevice.wake(token);
    dev.send({ type: "sleep", next_wake_s: 600 });
    await tick();
    dev.ws.close(1000, "deep sleep");
    await tick();
    const before = Date.now();
    const r = await tool("draw_url", { url: "https://images.test/screen.jpg" });
    expect(r.data.status).toBe("queued");
    const eta = Date.parse(r.data.expected_apply_at);
    expect(eta - before).toBeGreaterThan(590_000);
    expect(eta - before).toBeLessThan(610_000);
    expect(r.data.message).toContain("presses a button");
    expect((await tool("device_status")).data.next_wake_expected_at).toBe(r.data.expected_apply_at);
  });
});

describe("image upload (draw_file equivalent)", () => {
  async function put(url: string, body: BodyInit, type = "image/jpeg"): Promise<{ status: number; json: any }> {
    const u = new URL(url);
    const res = await fetchRelay(u.pathname + u.search, { method: "PUT", headers: { "Content-Type": type }, body });
    return { status: res.status, json: await res.json() };
  }

  it("uploads a JPEG and draws it unchanged", async () => {
    const { device_id, token } = await issue();
    const t = await tool("get_upload_url");
    expect(t.data).toMatchObject({ method: "PUT", device_id, max_bytes: 1.5 * 1024 * 1024 });
    expect(t.data.upload_url).toMatch(/^https:\/\/relay\.test\/upload\/dev\/up_[0-9a-f]{16}\?k=[0-9a-f]{64}$/);

    const up = await put(t.data.upload_url, fakeJpeg(480, 800));
    expect(up).toMatchObject({ status: 200, json: { upload_id: t.data.upload_id, format: "jpeg" } });
    expect(up.json.message).toContain("draw_upload");

    const r = await tool("draw_upload", { upload_id: t.data.upload_id });
    expect(r.data).toMatchObject({ device_id, status: "queued", image: { format: "jpeg" } });
    const img = await fetchImage(token, `/device/image/${r.data.version}`);
    expect([...img.body]).toEqual([...fakeJpeg(480, 800)]);

    // 1回限り
    expect((await tool("draw_upload", { upload_id: t.data.upload_id })).text).toContain("Unknown or expired");
    expect((await put(t.data.upload_url, fakeJpeg(480, 800))).status).toBe(404);
  });

  it("refuses at PUT what the device cannot draw", async () => {
    await issue();
    const t = await tool("get_upload_url");
    const png = await put(t.data.upload_url, PNG_HEADER, "image/png");
    expect(png.status).toBe(415);
    expect(png.json.message).toContain("PNG is not supported");
    const prog = await put(t.data.upload_url, fakeJpeg(480, 800, 0xc2));
    expect(prog.json.message).toContain("baseline");
    expect((await put(t.data.upload_url, "hello", "text/plain")).status).toBe(415);
    expect((await put(t.data.upload_url, new Uint8Array(1.5 * 1024 * 1024 + 1))).status).toBe(413);
    expect((await tool("draw_upload", { upload_id: t.data.upload_id })).text).toContain("Nothing has been uploaded");
    // 断った後でも、正しい画像なら受け付ける
    expect((await put(t.data.upload_url, rgb565(800), "application/octet-stream")).status).toBe(200);
    expect((await tool("draw_upload", { upload_id: t.data.upload_id, row: 1 })).text).toContain("runs past");
  });

  it("rejects wrong secrets and binds uploads to the device", async () => {
    const a = await issue("a");
    const b = await issue("b");
    const t = await tool("get_upload_url", { device_id: a.device_id });
    const bad = t.data.upload_url.replace(/k=[0-9a-f]+/, `k=${"0".repeat(64)}`);
    expect((await put(bad, fakeJpeg(480, 800))).status).toBe(404);
    await put(t.data.upload_url, fakeJpeg(480, 800));
    expect((await tool("draw_upload", { upload_id: t.data.upload_id, device_id: b.device_id })).text).toContain("was issued for device");
    expect((await tool("draw_upload", { upload_id: t.data.upload_id })).data.device_id).toBe(a.device_id);

    for (let i = 0; i < 5; i++) expect((await tool("get_upload_url", { device_id: a.device_id })).isError).toBeFalsy();
    expect((await tool("get_upload_url", { device_id: a.device_id })).text).toContain("Too many pending uploads");
  });

  it("removes expired uploads with the alarm", async () => {
    await issue();
    const t = await tool("get_upload_url");
    await runInDurableObject(stub(), (_i, st) => {
      st.storage.sql.exec("UPDATE uploads SET expires_at = 0");
    });
    expect(await runDurableObjectAlarm(stub())).toBe(true);
    const n = await runInDurableObject(stub(), (_i, st) => st.storage.sql.exec("SELECT COUNT(*) AS n FROM uploads").one().n);
    expect(n).toBe(0);
    expect((await put(t.data.upload_url, fakeJpeg(480, 800))).status).toBe(404);
  });
});

describe("screens of other models (E1001 / E1002)", () => {
  async function put(url: string, body: BodyInit): Promise<number> {
    const u = new URL(url);
    return (await fetchRelay(u.pathname + u.search, { method: "PUT", headers: { "Content-Type": "application/octet-stream" }, body })).status;
  }

  it("keeps the screen a device reports and checks images against it", async () => {
    const { token, device_id } = await issue("e1002");
    const d = await FakeDevice.connect(token);
    d.send({ type: "hello", fw: "0.5.0", board: "reterminal-e1002", caps: ["epd-color6"], screen: { width: 800, height: 480, colors: "color6" } });
    await d.next("config");
    const list = await tool("list_devices");
    expect(list.data.devices[0]).toMatchObject({ device_id, board: "reterminal-e1002", panel: { width: 800, height: 480, colors: "color6" } });
    expect((await tool("device_status")).data.panel).toEqual({ width: 800, height: 480, colors: "color6" });

    // 800画素の行の RGB565 は描ける。行の長さが合わないものは断る
    const ok = await tool("get_upload_url");
    expect(await put(ok.data.upload_url, new Uint8Array(800 * 2 * 480))).toBe(200);
    expect((await tool("draw_upload", { upload_id: ok.data.upload_id })).isError).toBeFalsy();
    const bad = await tool("get_upload_url");
    expect(await put(bad.data.upload_url, rgb565(101))).toBe(415); // 960×101 バイトは 1600 バイトの行で割り切れない
    // 行は画面の高さまで
    const r = await tool("draw_url", { url: "https://images.test/screen.jpg", row: 500 });
    expect(r.isError).toBe(true);
    expect(r.text).toContain("0 to 479");
    d.ws.close();
  });

  it("treats a device that does not report its screen as a Sticky", async () => {
    await issue("old");
    const list = await tool("list_devices");
    expect(list.data.devices[0].panel).toEqual({ width: 480, height: 800, colors: "gray4" });
  });
});

describe("voice messages", () => {
  /** 16kHz・16bit・モノラルの無音 */
  const pcm = (seconds: number) => new Uint8Array(Math.round(seconds * 16000) * 2);
  function postVoice(token: string, body: Uint8Array, rate = "16000"): Promise<Response> {
    return fetchRelay("/device/voice", {
      method: "POST",
      headers: { Authorization: `Bearer ${token}`, "Content-Type": "application/octet-stream", "X-Sample-Rate": rate },
      body,
    });
  }

  it("keeps a recording, transcribes it and lets MCP clients read and download it", async () => {
    const { token, device_id } = await issue("sticky");
    const res = await postVoice(token, pcm(2));
    expect(res.status).toBe(201);
    expect(await res.json()).toMatchObject({ duration_ms: 2000 });

    const r = await tool("read_voice_messages");
    expect(r.isError).toBeFalsy();
    expect(r.text).toContain("do not guess");
    const [m] = r.data.messages;
    expect(m).toMatchObject({ device_id, device_name: "sticky", duration_s: 2, transcript_status: "done" });
    expect(m.transcript).toBe("明日の朝七時に、加湿器の水を足しておいてください。"); // STT_FAKE_TEXT
    const audio = await fetchRelay(new URL(m.audio_url).pathname + new URL(m.audio_url).search);
    expect(audio.status).toBe(200);
    expect(audio.headers.get("Content-Type")).toBe("audio/wav");
    const wav = new Uint8Array(await audio.arrayBuffer());
    expect(new TextDecoder().decode(wav.subarray(0, 4))).toBe("RIFF");
    expect(wav.length).toBe(44 + 2 * 16000 * 2);
    // 鍵が違えば取れない
    const bad = await fetchRelay(new URL(m.audio_url).pathname + "?k=" + "0".repeat(48));
    expect(bad.status).toBe(404);
  });

  it("keeps only the newest five per device", async () => {
    const { token } = await issue("sticky");
    for (let i = 0; i < 7; i++) expect((await postVoice(token, pcm(0.5))).status).toBe(201);
    const r = await tool("read_voice_messages", { limit: 5 });
    const ids = r.data.messages.map((m: any) => m.id);
    expect(ids).toHaveLength(5);
    expect(ids).toEqual([...ids].sort((a: number, b: number) => b - a));
  });

  it("refuses bad recordings", async () => {
    const { token } = await issue("sticky");
    expect((await postVoice(token, pcm(1), "44100")).status).toBe(400);
    expect((await postVoice(token, pcm(0.1))).status).toBe(400);
    expect((await postVoice(token, pcm(31))).status).toBe(413);
    expect((await postVoice("mgd_dev_" + "0".repeat(64), pcm(1))).status).toBe(401);
  });

  it("says when there are none", async () => {
    await issue("sticky");
    const r = await tool("read_voice_messages");
    expect(r.data.messages).toEqual([]);
    expect(r.text).toContain("no voice messages");
  });
});

describe("sensors and status", () => {
  it("returns temperature and humidity like Muse's sensors.read, with age", async () => {
    const { device_id, token } = await issue();
    expect((await tool("read_sensors")).text).toContain("No sensor readings");

    const dev = await FakeDevice.wake(token);
    dev.send({
      type: "telemetry",
      temp_c_raw: 28.24,
      rh_raw: 40.1,
      battery_pct: 87,
      battery_mv: 4012,
      charging: true,
      usb_powered: true,
      rssi: -61,
    });
    await tick();
    const res = await api(`/api/devices/${device_id}/config`, "PATCH", { temp_offset_c: -3.5, rh_offset: 5 });
    expect(res.status).toBe(200);
    expect(await dev.next("config")).toEqual({ type: "config", name: "sticky", wake_interval_s: 900, temp_offset_c: -3.5, rh_offset: 5 });

    const r = await tool("read_sensors");
    expect(r.data).toMatchObject({
      temperature: { value: 24.7, unit: "celsius", raw: 28.2 },
      humidity: { value: 45.1, unit: "percent_rh", raw: 40.1 },
    });
    expect(r.data.temperature.age_s).toBeLessThan(5);

    const st = await tool("device_status");
    expect(st.data).toMatchObject({
      firmware: "0.2.0",
      battery: { pct: 87, mv: 4012, charging: true, usb_power: true },
      rssi_dbm: -61,
      screen: { showing: "unknown" },
    });
  });

  it("rejects out-of-range config", async () => {
    const { device_id } = await issue();
    expect((await api(`/api/devices/${device_id}/config`, "PATCH", { wake_interval_s: 10 })).status).toBe(400);
    expect((await api(`/api/devices/${device_id}/config`, "PATCH", { temp_offset_c: "1" })).status).toBe(400);
  });

  it("ignores malformed device messages", async () => {
    const { token } = await issue();
    const dev = await FakeDevice.connect(token);
    dev.ws.send("not json");
    expect(await dev.next("error")).toEqual({ type: "error", error: "bad_message" });
    dev.send({ type: "ack", version: 99 });
    expect(await dev.next("error")).toEqual({ type: "error", error: "unknown_version" });
    dev.send({ type: "sleep", next_wake_s: -5 });
    expect(await dev.next("error")).toEqual({ type: "error", error: "bad_message" });
  });
});

describe("revocation and account deletion", () => {
  it("deleting a device revokes its token and disconnects it", async () => {
    const { device_id, token } = await issue();
    const dev = await FakeDevice.connect(token);
    expect((await api(`/api/devices/${device_id}`, "DELETE")).status).toBe(204);
    await tick();
    expect(dev.closed?.code).toBe(4001);
    const res = await fetchRelay("/device", { headers: { Upgrade: "websocket", Authorization: `Bearer ${token}` } });
    expect(res.status).toBe(401);
  });

  it("a new connection replaces the old one", async () => {
    const { token } = await issue();
    const a = await FakeDevice.connect(token);
    await FakeDevice.connect(token);
    await tick();
    expect(a.closed?.code).toBe(4000);
  });

  it("deleting the account removes all data", async () => {
    const { token } = await issue();
    await issue("second");
    expect((await api("/api/account", "DELETE")).status).toBe(204);
    expect((await tool("list_devices")).data.devices).toEqual([]);
    const res = await fetchRelay("/device", { headers: { Upgrade: "websocket", Authorization: `Bearer ${token}` } });
    expect(res.status).toBe(401);
  });
});

describe("robots.txt", () => {
  it("lets search engines see only the trial relay's guide page", async () => {
    const trial = await exports.default.fetch("https://relay.mcp-gadget.workers.dev/robots.txt");
    expect(await trial.text()).toBe("User-agent: *\nAllow: /$\nAllow: /images/\nDisallow: /\n");
    const own = await exports.default.fetch("https://relay.example.workers.dev/robots.txt");
    expect(await own.text()).toBe("User-agent: *\nDisallow: /\n");
  });
});
