"""シミュレーターを relay につないで、電池モード・USB モードの動きを確かめる"""

from __future__ import annotations

import asyncio
import struct
import time
import zlib
from datetime import datetime
from pathlib import Path

import pytest

from conftest import fake_jpeg
from simulator import AuthError, Device, Options, rgb565_to_rgb


def device(relay, token: str, out: Path, **kw) -> Device:
    return Device(Options(url=relay.url, token=token, out=out, seed=1, **kw))


def png_rgb(path: Path) -> bytes:
    """シミュレーターが保存した PNG（8bit RGB、フィルタなし）から画素を取り出す"""
    b = path.read_bytes()
    p, idat = 8, b""
    while p < len(b):
        (n,) = struct.unpack(">I", b[p : p + 4])
        if b[p + 4 : p + 8] == b"IDAT":
            idat += b[p + 8 : p + 8 + n]
        p += 12 + n
    raw = zlib.decompress(idat)
    stride = 480 * 3
    return b"".join(raw[y * (stride + 1) + 1 : (y + 1) * (stride + 1)] for y in range(800))


def pixel(rgb: bytes, x: int, y: int) -> tuple[int, int, int]:
    i = (y * 480 + x) * 3
    return rgb[i], rgb[i + 1], rgb[i + 2]


async def wait_online(relay, want: bool = True) -> None:
    for _ in range(50):
        if (await asyncio.to_thread(relay.tool, "device_status"))["online"] == want:
            return
        await asyncio.sleep(0.1)
    raise AssertionError("device did not come online")


def test_scheduled_wake_draws_the_stored_image_unchanged(relay, tmp_path):
    t = relay.issue()
    jpeg = fake_jpeg(tag=7)
    r = relay.upload(jpeg)
    assert r["status"] == "queued"

    d = device(relay, t["token"], tmp_path, wakes=1, wake_interval_s=600)
    asyncio.run(d.run())

    assert d.state.shown == [f"image:{r['version']}"]
    assert (tmp_path / "latest.jpg").read_bytes() == jpeg  # relay は変換しない
    st = relay.tool("device_status")
    assert st["applied_version"] == r["version"]
    assert st["pending_display"] is False
    assert st["screen"] == {"showing": "image", "image_version": r["version"]}
    assert st["firmware"] == "sim-0.2.0"
    assert st["online"] is False  # sleep を送って切断した
    # sleep{next_wake_s: 600} から次の起床の目安が出る
    eta = datetime.fromisoformat(st["next_wake_expected_at"]).timestamp()
    assert 560 < eta - time.time() < 620


def test_draw_url_is_fetched_by_the_relay(relay, tmp_path, image_server):
    t = relay.issue()
    r = relay.tool("draw_url", {"url": f"{image_server}/42.jpg"})
    assert r["image"] == {"format": "jpeg", "width": 480, "height": 800, "scale": 1, "bytes": len(fake_jpeg(tag=42))}
    d = device(relay, t["token"], tmp_path, wakes=1)
    asyncio.run(d.run())
    assert (tmp_path / "latest.jpg").read_bytes() == fake_jpeg(tag=42)


def test_only_the_latest_is_drawn_after_sleep(relay, tmp_path):
    t = relay.issue()
    relay.upload(fake_jpeg(tag=1))
    last = relay.upload(fake_jpeg(tag=2))
    d = device(relay, t["token"], tmp_path, wakes=1)
    asyncio.run(d.run())
    assert d.state.shown == [f"image:{last['version']}"]
    assert (tmp_path / "latest.jpg").read_bytes() == fake_jpeg(tag=2)


def test_raw_rgb565_is_placed_at_its_row(relay, tmp_path):
    t = relay.issue()
    black = bytes(960 * 100)  # RGB565 の 0x0000 = 黒、100行
    r = relay.upload(black, "application/octet-stream", row=300)
    assert r["image"]["format"] == "rgb565"
    d = device(relay, t["token"], tmp_path, wakes=1)
    asyncio.run(d.run())
    rgb = png_rgb(tmp_path / "latest.png")
    assert pixel(rgb, 240, 299) == (255, 255, 255)
    assert pixel(rgb, 240, 300) == (0, 0, 0)
    assert pixel(rgb, 240, 399) == (0, 0, 0)
    assert pixel(rgb, 240, 400) == (255, 255, 255)


def test_status_screen_is_applied_on_wake(relay, tmp_path):
    t = relay.issue()
    relay.upload(fake_jpeg())
    s = relay.tool("show_status_screen")
    d = device(relay, t["token"], tmp_path, wakes=1)
    asyncio.run(d.run())
    assert d.state.shown == [f"status:{s['version']}"]
    assert relay.tool("device_status")["screen"] == {"showing": "status"}


def test_in_use_device_draws_immediately(relay, tmp_path):
    """電池駆動でも使っている間（--stay）は接続を保ち、すぐ描く"""
    t = relay.issue()
    d = device(relay, t["token"], tmp_path, wakes=1, stay_s=4)

    async def scenario():
        task = asyncio.create_task(d.run())
        await wait_online(relay)
        r = await asyncio.to_thread(relay.upload, fake_jpeg(tag=9))
        assert r["status"] == "applied"
        await task
        assert d.state.shown == [f"image:{r['version']}"]

    asyncio.run(scenario())
    assert relay.tool("device_status")["online"] is False


def test_telemetry_and_offsets(relay, tmp_path):
    t = relay.issue()
    relay.request("PATCH", f"/api/devices/{t['device_id']}/config", {"temp_offset_c": -3.5})
    d = device(relay, t["token"], tmp_path, wakes=1)
    asyncio.run(d.run())
    assert d.state.temp_offset_c == -3.5  # config を受け取っている

    s = relay.tool("read_sensors")
    assert s["temperature"]["unit"] == "celsius"
    assert s["temperature"]["value"] == pytest.approx(s["temperature"]["raw"] - 3.5, abs=0.11)
    assert 0 <= s["temperature"]["age_s"] < 30
    st = relay.tool("device_status")
    assert st["battery"]["pct"] == 100
    assert st["battery"]["usb_power"] is False


def test_usb_mode_draws_immediately_and_reports_taps(relay, tmp_path):
    t = relay.issue()
    d = device(relay, t["token"], tmp_path, usb=True, ack_delay_s=0.5)

    async def scenario():
        task = asyncio.create_task(d.run())
        try:
            await wait_online(relay)
            r = await asyncio.to_thread(relay.upload, fake_jpeg(tag=3))
            assert r["status"] == "applied"
            assert (tmp_path / "latest.jpg").read_bytes() == fake_jpeg(tag=3)
            st = await asyncio.to_thread(relay.tool, "device_status")
            assert st["screen"] == {"showing": "image", "image_version": r["version"]}
            assert st["battery"]["usb_power"] is True

            await d.tap(d.ws)
            await asyncio.sleep(0.3)
            st = await asyncio.to_thread(relay.tool, "device_status")
            assert st["screen"] == {"showing": "status"}
        finally:
            task.cancel()
            with pytest.raises(asyncio.CancelledError):
                await task

    asyncio.run(scenario())


def test_usb_mode_without_ack_reports_sent(relay, tmp_path):
    t = relay.issue()
    d = device(relay, t["token"], tmp_path, usb=True, no_ack=True)

    async def scenario():
        task = asyncio.create_task(d.run())
        try:
            await wait_online(relay)
            r = await asyncio.to_thread(relay.tool, "show_status_screen")
            assert r["status"] == "sent"
            st = await asyncio.to_thread(relay.tool, "device_status")
            assert st["pending_display"] is True
        finally:
            task.cancel()
            with pytest.raises(asyncio.CancelledError):
                await task

    asyncio.run(scenario())


def test_deleted_device_stops_the_simulator(relay, tmp_path):
    t = relay.issue()
    status, _ = relay.request("DELETE", f"/api/devices/{t['device_id']}")
    assert status == 204
    d = device(relay, t["token"], tmp_path, wakes=1)
    with pytest.raises(AuthError):
        asyncio.run(d.run())


def test_rgb565_conversion():
    # 0xF800 = 赤、0x07E0 = 緑、0x001F = 青
    row = struct.pack(">3H", 0xF800, 0x07E0, 0x001F) + bytes(960 - 6)
    rgb = rgb565_to_rgb(row, 10)
    assert [pixel(rgb, x, 10) for x in range(3)] == [(255, 0, 0), (0, 255, 0), (0, 0, 255)]
    assert pixel(rgb, 0, 9) == (255, 255, 255)
