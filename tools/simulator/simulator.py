"""mcp-gadget のデバイスシミュレーター

実機のファームと同じ手順で relay と話す（relay/README.md）。

  電池モード（既定）: 起きる → 接続 → hello → telemetry → 預けられた表示があれば取得して保存 → ack
                      → --stay 秒は接続を保つ（使っている間。届いた表示はすぐ処理する）
                      → sleep{next_wake_s} を送って切断（Wi-Fi を切ってディープスリープ）→ 起床間隔だけ眠る
  USB モード（--usb）: 接続を保ち、表示が届くたびに取得して保存・ack。ping でキープアライブ

relay は画像を変換しないので、届いた画像をそのまま保存する（JPEG は .jpg、RGB565 は PNG に直す）。
実機はここで JPEG を展開・縮小し、4階調にディザリングして描く。
標準ライブラリと websockets だけで動く。
"""

from __future__ import annotations

import argparse
import asyncio
import json
import logging
import os
import random
import struct
import sys
import time
import urllib.error
import urllib.request
import zlib
from dataclasses import dataclass, field
from pathlib import Path
from urllib.parse import urljoin, urlsplit, urlunsplit

from websockets.asyncio.client import ClientConnection, connect
from websockets.exceptions import ConnectionClosed, InvalidStatus

log = logging.getLogger("sim")

WIDTH, HEIGHT = 480, 800
RGB565_ROW_BYTES = WIDTH * 2


class AuthError(Exception):
    """トークンが拒否された（401）か、デバイスが削除された。再試行しても直らないので止まる"""


# ---- 画像 ----


def rgb565_to_rgb(data: bytes, row: int | None) -> bytes:
    """RGB565（上位バイトが先、1行960バイト）を、白い 480×800 の上の row 行目から置いた 8bit RGB にする"""
    out = bytearray(b"\xff" * (WIDTH * HEIGHT * 3))
    top = row or 0
    rows = min(len(data) // RGB565_ROW_BYTES, HEIGHT - top)
    for y in range(rows):
        src = y * RGB565_ROW_BYTES
        dst = (top + y) * WIDTH * 3
        for x in range(WIDTH):
            (p,) = struct.unpack_from(">H", data, src + x * 2)
            r, g, b = (p >> 11) & 31, (p >> 5) & 63, p & 31
            out[dst + x * 3 : dst + x * 3 + 3] = bytes((r * 255 // 31, g * 255 // 63, b * 255 // 31))
    return bytes(out)


def write_png_rgb(path: Path, rgb: bytes) -> None:
    def chunk(t: bytes, b: bytes) -> bytes:
        return struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b) & 0xFFFFFFFF)

    stride = WIDTH * 3
    rows = b"".join(b"\x00" + rgb[y * stride : (y + 1) * stride] for y in range(HEIGHT))
    png = (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", WIDTH, HEIGHT, 8, 2, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(rows, 9))
        + chunk(b"IEND", b"")
    )
    write_atomic(path, png)


def write_atomic(path: Path, data: bytes) -> None:
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_bytes(data)
    tmp.replace(path)


# ---- センサー（それらしい値を作る） ----


@dataclass
class FakeSensors:
    temp_c: float = 24.0
    rh: float = 45.0
    battery_pct: float = 100.0
    usb_powered: bool = False
    rng: random.Random = field(default_factory=random.Random)

    def read(self, rssi: int) -> dict:
        self.temp_c += self.rng.uniform(-0.2, 0.2)
        self.rh = min(90.0, max(20.0, self.rh + self.rng.uniform(-0.5, 0.5)))
        if self.usb_powered:
            self.battery_pct = min(100.0, self.battery_pct + 0.5)
        else:
            self.battery_pct = max(0.0, self.battery_pct - 0.05)
        # USB 給電中は筐体内が温まって高めに出る
        heat = 3.5 if self.usb_powered else 0.0
        pct = round(self.battery_pct)
        return {
            "type": "telemetry",
            "temp_c_raw": round(self.temp_c + heat, 2),
            "rh_raw": round(self.rh - heat, 2),
            "battery_pct": pct,
            "battery_mv": round(3300 + 9 * pct),
            "charging": self.usb_powered and pct < 100,
            "usb_powered": self.usb_powered,
            "rssi": rssi,
            "ts": int(time.time()),
        }


# ---- デバイス ----


@dataclass
class Options:
    url: str
    token: str
    out: Path
    usb: bool = False
    wake_interval_s: float | None = None  # 指定すると relay の config より優先（試験用に短くする）
    stay_s: float = 0.0  # 電池モードで、起きてから接続を保つ秒数（使っている間）
    ack_delay_s: float = 0.0  # 展開と e-paper の書き換えにかかる時間の代わり
    no_ack: bool = False
    fw: str = "sim-0.2.0"
    board: str = "simulator"
    rssi: int = -60
    wakes: int | None = None  # 電池モードで起床する回数（None は無限）
    seed: int | None = None


@dataclass
class State:
    wake_interval_s: float = 900
    temp_offset_c: float = 0.0
    rh_offset: float = 0.0
    screen: str = "status"  # "status" か "image:<版>"
    shown: list[str] = field(default_factory=list)  # 描いたもの（試験用）: "image:<版>" / "status:<版>"


def ws_url(base: str) -> str:
    u = urlsplit(base)
    scheme = {"http": "ws", "https": "wss"}.get(u.scheme, u.scheme)
    return urlunsplit((scheme, u.netloc, "/device", "", ""))


class Device:
    def __init__(self, opts: Options):
        self.opts = opts
        self.state = State()
        self.sensors = FakeSensors(usb_powered=opts.usb, rng=random.Random(opts.seed))
        opts.out.mkdir(parents=True, exist_ok=True)

    # -- HTTP（画像の取得） --

    def _get(self, path: str) -> tuple[int, dict[str, str], bytes]:
        req = urllib.request.Request(urljoin(self.opts.url, path), headers={"Authorization": f"Bearer {self.opts.token}"})
        try:
            with urllib.request.urlopen(req, timeout=30) as res:
                return res.status, dict(res.headers), res.read()
        except urllib.error.HTTPError as e:
            return e.code, dict(e.headers), e.read()

    async def fetch_image(self, version: int, image_url: str) -> tuple[int, str, int | None, bytes] | None:
        """画像を取得する。古い版だったら（410）最新の版を取り直す。(版, 形式, 行, 中身)"""
        url = image_url
        for _ in range(3):
            status, headers, body = await asyncio.to_thread(self._get, url)
            if status == 200:
                row = headers.get("X-Image-Row")
                return int(headers.get("X-Image-Version", version)), headers.get("X-Image-Format", ""), int(row) if row else None, body
            if status == 410:
                current = json.loads(body).get("current_version")
                log.info("image v%d is stale; fetching v%s", version, current)
                version = int(current)
                url = f"/device/image/{version}"
                continue
            if status == 401:
                raise AuthError("image fetch rejected (401)")
            log.warning("image fetch failed: %d %s", status, body[:200])
            return None
        return None

    async def draw(self, ws: ClientConnection, msg: dict) -> None:
        """display を受けたら画像を取得して保存し、ack を返す（実機ではここで展開・ディザリングして描く）"""
        got = await self.fetch_image(int(msg["version"]), msg["image_url"])
        if got is None:
            return
        version, fmt, row, data = got
        if fmt == "jpeg":
            write_atomic(self.opts.out / f"display-v{version}.jpg", data)
            write_atomic(self.opts.out / "latest.jpg", data)
        elif fmt == "rgb565":
            rgb = rgb565_to_rgb(data, row)
            write_png_rgb(self.opts.out / f"display-v{version}.png", rgb)
            write_png_rgb(self.opts.out / "latest.png", rgb)
        else:
            log.warning("unknown image format %r", fmt)
            return
        log.info("image v%d drawn (%s, %d bytes, row %s)", version, fmt, len(data), row)
        await self._finish(ws, version, f"image:{version}")

    async def show_status_screen(self, ws: ClientConnection, msg: dict) -> None:
        version = int(msg["version"])
        log.info("status screen v%d", version)
        await self._finish(ws, version, "status")

    async def _finish(self, ws: ClientConnection, version: int, screen: str) -> None:
        if self.opts.ack_delay_s:
            await asyncio.sleep(self.opts.ack_delay_s)
        self.state.screen = screen
        self.state.shown.append(screen if screen != "status" else f"status:{version}")
        if not self.opts.no_ack:
            await ws.send(json.dumps({"type": "ack", "version": version}))

    async def tap(self, ws: ClientConnection) -> None:
        """画面をタップして画像を消す（ステータス画面に戻る）"""
        self.state.screen = "status"
        await ws.send(json.dumps({"type": "screen", "image_version": None}))

    def handle_config(self, msg: dict) -> None:
        self.state.wake_interval_s = float(msg["wake_interval_s"])
        self.state.temp_offset_c = float(msg["temp_offset_c"])
        self.state.rh_offset = float(msg["rh_offset"])
        log.info("config: wake every %ss, offsets %+.1f°C %+.1f%%", msg["wake_interval_s"], msg["temp_offset_c"], msg["rh_offset"])

    async def handle(self, ws: ClientConnection, raw: str) -> str | None:
        msg = json.loads(raw)
        t = msg.get("type")
        if t == "config":
            self.handle_config(msg)
        elif t == "display":
            await self.draw(ws, msg)
        elif t == "show_status_screen":
            await self.show_status_screen(ws, msg)
        elif t == "error":
            log.warning("relay error: %s", msg.get("error"))
        elif t != "pong":
            log.debug("ignored message: %s", msg)
        return t

    # -- 接続 --

    def connect(self):
        return connect(
            ws_url(self.opts.url),
            additional_headers={"Authorization": f"Bearer {self.opts.token}"},
            open_timeout=15,
            ping_interval=None,  # キープアライブはアプリの ping で行う（relay が DO を起こさずに返す）
        )

    async def hello(self, ws: ClientConnection) -> None:
        await ws.send(json.dumps({"type": "hello", "fw": self.opts.fw, "board": self.opts.board, "caps": ["epd-gray2", "jpeg", "rgb565", "sht4x", "bq27220"]}))
        await ws.send(json.dumps(self.sensors.read(self.opts.rssi)))

    def interval(self) -> float:
        return self.opts.wake_interval_s or self.state.wake_interval_s

    async def wake_once(self, settle_s: float = 1.5) -> None:
        """電池モードの1回の起床。config と預けられた表示を処理し、--stay 秒は接続を保ち、sleep を送って切断する"""
        async with self.connect() as ws:
            await self.hello(ws)
            got_config = False
            stay_until = time.monotonic() + self.opts.stay_s
            while True:
                wait = settle_s if got_config else 10
                wait = max(wait, stay_until - time.monotonic())
                try:
                    raw = await asyncio.wait_for(ws.recv(), timeout=wait)
                except TimeoutError:
                    break
                t = await self.handle(ws, raw)
                got_config |= t == "config"
            await ws.send(json.dumps({"type": "sleep", "next_wake_s": max(1, round(self.interval()))}))
            await ws.close(1000, "deep sleep")

    async def run_battery(self) -> None:
        backoff = 1.0
        n = 0
        while self.opts.wakes is None or n < self.opts.wakes:
            try:
                await self.wake_once()
                backoff = 1.0
                n += 1
            except InvalidStatus as e:
                if e.response.status_code == 401:
                    raise AuthError("connection rejected (401)") from e
                log.warning("connect failed: HTTP %d", e.response.status_code)
                await self._backoff(backoff)
                backoff = min(backoff * 2, 300)
                continue
            except (OSError, ConnectionClosed, TimeoutError) as e:
                log.warning("connection error: %s", e)
                await self._backoff(backoff)
                backoff = min(backoff * 2, 300)
                continue
            if self.opts.wakes is not None and n >= self.opts.wakes:
                break
            log.info("deep sleep %.0fs", self.interval())
            await asyncio.sleep(self.interval())

    async def run_usb(self, ping_s: float = 30) -> None:
        backoff = 1.0
        while True:
            try:
                async with self.connect() as ws:
                    self.ws = ws
                    await self.hello(ws)
                    backoff = 1.0
                    last_telemetry = time.monotonic()
                    while True:
                        try:
                            raw = await asyncio.wait_for(ws.recv(), timeout=ping_s)
                            await self.handle(ws, raw)
                        except TimeoutError:
                            await ws.send('{"type":"ping"}')
                        if time.monotonic() - last_telemetry >= self.interval():
                            await ws.send(json.dumps(self.sensors.read(self.opts.rssi)))
                            last_telemetry = time.monotonic()
            except InvalidStatus as e:
                if e.response.status_code == 401:
                    raise AuthError("connection rejected (401)") from e
                log.warning("connect failed: HTTP %d", e.response.status_code)
            except ConnectionClosed as e:
                if e.rcvd and e.rcvd.code == 4001:
                    raise AuthError(f"device removed ({e.rcvd.code} {e.rcvd.reason})") from e
                log.warning("disconnected: %s", e)
            except (OSError, TimeoutError) as e:
                log.warning("connection error: %s", e)
            await self._backoff(backoff)
            backoff = min(backoff * 2, 300)

    async def _backoff(self, base: float) -> None:
        delay = base * random.uniform(0.8, 1.2)
        log.info("retrying in %.1fs", delay)
        await asyncio.sleep(delay)

    async def run(self) -> None:
        if self.opts.usb:
            await self.run_usb()
        else:
            await self.run_battery()


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description="mcp-gadget device simulator")
    p.add_argument("--url", default=os.environ.get("MGD_RELAY_URL", "http://localhost:8787"), help="relay の URL（既定 http://localhost:8787）")
    p.add_argument("--token", default=os.environ.get("MGD_TOKEN"), help="デバイストークン mgd_…（環境変数 MGD_TOKEN でも可）")
    p.add_argument("--out", type=Path, default=Path("out"), help="画像の保存先（既定 ./out）")
    p.add_argument("--usb", action="store_true", help="USB 給電として接続を保つ")
    p.add_argument("--wake-interval", type=float, help="定期起床の間隔（秒）。relay の設定より優先")
    p.add_argument("--stay", type=float, default=0.0, help="電池モードで、起きてから接続を保つ秒数（使っている間）")
    p.add_argument("--wakes", type=int, help="電池モードで起床する回数")
    p.add_argument("--once", action="store_true", help="1回だけ起床して終わる（--wakes 1 と同じ）")
    p.add_argument("--ack-delay", type=float, default=0.0, help="ack を返すまでの秒数（描くのにかかる時間の代わり）")
    p.add_argument("--no-ack", action="store_true", help="ack を返さない")
    p.add_argument("--fw", default="sim-0.2.0")
    p.add_argument("--board", default="simulator")
    p.add_argument("-v", "--verbose", action="store_true")
    a = p.parse_args(argv)
    if not a.token:
        p.error("--token or MGD_TOKEN is required")
    logging.basicConfig(level=logging.DEBUG if a.verbose else logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    opts = Options(
        url=a.url,
        token=a.token,
        out=a.out,
        usb=a.usb,
        wake_interval_s=a.wake_interval,
        stay_s=a.stay,
        ack_delay_s=a.ack_delay,
        no_ack=a.no_ack,
        fw=a.fw,
        board=a.board,
        wakes=1 if a.once else a.wakes,
    )
    try:
        asyncio.run(Device(opts).run())
    except AuthError as e:
        log.error("%s: check the token", e)
        return 2
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
