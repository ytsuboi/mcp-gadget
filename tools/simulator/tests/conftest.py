"""relay を wrangler dev で立ち上げ、シミュレーターで試験する

wrangler dev は試験ごとの一時ディレクトリに状態を置くので、手元の .wrangler/state は汚さない。
relay は画像を変換しないので、試験用の JPEG はマーカーと大きさだけを持つもので足りる。
"""

from __future__ import annotations

import json
import os
import secrets
import shutil
import signal
import socket
import subprocess
import time
import urllib.error
import urllib.request
from dataclasses import dataclass
from pathlib import Path

import pytest

RELAY_DIR = Path(__file__).resolve().parents[3] / "relay"


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


@dataclass
class Relay:
    url: str
    key: str

    def request(self, method: str, path: str, body: dict | None = None) -> tuple[int, dict | None]:
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(
            self.url + path,
            data=data,
            method=method,
            headers={"Authorization": f"Bearer {self.key}", "Content-Type": "application/json"},
        )
        try:
            with urllib.request.urlopen(req, timeout=30) as res:
                raw = res.read()
                return res.status, json.loads(raw) if raw else None
        except urllib.error.HTTPError as e:
            raw = e.read()
            return e.code, json.loads(raw) if raw else None

    def issue(self, name: str = "sim") -> dict:
        status, body = self.request("POST", "/api/tokens", {"name": name})
        assert status == 201, body
        return body

    def put(self, url: str, data: bytes, content_type: str = "image/jpeg") -> tuple[int, dict]:
        """get_upload_url の URL に画像を PUT する（エージェントの動きの代わり）"""
        req = urllib.request.Request(url, data=data, method="PUT", headers={"Content-Type": content_type})
        try:
            with urllib.request.urlopen(req, timeout=30) as res:
                return res.status, json.loads(res.read())
        except urllib.error.HTTPError as e:
            return e.code, json.loads(e.read())

    def upload(self, data: bytes, content_type: str = "image/jpeg", **args) -> dict:
        """get_upload_url → PUT → draw_upload"""
        t = self.tool("get_upload_url")
        status, body = self.put(t["upload_url"], data, content_type)
        assert status == 200, body
        return self.tool("draw_upload", {"upload_id": t["upload_id"], **args})

    def tool(self, name: str, args: dict | None = None) -> dict:
        status, body = self.request(
            "POST", "/mcp", {"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": name, "arguments": args or {}}}
        )
        assert status == 200, body
        result = body["result"]
        assert not result.get("isError"), result["content"][0]["text"]
        return result["structuredContent"]


@pytest.fixture(scope="session")
def relay(tmp_path_factory: pytest.TempPathFactory):
    if not shutil.which("npx"):
        pytest.skip("npx (Node.js) is required")
    port = free_port()
    key = secrets.token_hex(16)
    state = tmp_path_factory.mktemp("wrangler-state")
    log = (state / "wrangler.log").open("w")
    proc = subprocess.Popen(
        [
            "npx", "wrangler", "dev",
            "--port", str(port), "--ip", "127.0.0.1",
            "--persist-to", str(state),
            "--var", f"DEV_API_KEY:{key}",
            "--var", "DEV_USER_ID:dev",
            # OAuth の issuer と保護リソースは relay の外から見た URL。試験では起動したポートに合わせる
            "--var", f"PUBLIC_URL:http://127.0.0.1:{port}",
            "--var", "ACK_WAIT_MS:5000",
            "--show-interactive-dev-session=false",
            "--log-level", "warn",
        ],
        cwd=RELAY_DIR,
        stdout=log,
        stderr=subprocess.STDOUT,
        start_new_session=True,
        env={**os.environ, "WRANGLER_SEND_METRICS": "false"},
    )
    url = f"http://127.0.0.1:{port}"
    try:
        deadline = time.monotonic() + 60
        while True:
            try:
                urllib.request.urlopen(url + "/", timeout=2).read()
                break
            except OSError:
                if proc.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError("wrangler dev did not start:\n" + (state / "wrangler.log").read_text())
                time.sleep(0.5)
        yield Relay(url, key)
    finally:
        os.killpg(proc.pid, signal.SIGTERM)
        proc.wait(timeout=20)
        log.close()


@pytest.fixture(autouse=True)
def clean_account(relay: Relay):
    status, _ = relay.request("DELETE", "/api/account")
    assert status == 204


def fake_jpeg(width: int = 480, height: int = 800, tag: int = 0) -> bytes:
    """SOI、APP0（中身の区別用の tag）、SOF0、EOI だけの JPEG（relay/test/fixtures.ts と同じ形）"""
    return bytes(
        [0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x03, tag & 0xFF,
         0xFF, 0xC0, 0x00, 0x11, 0x08, height >> 8, height & 0xFF, width >> 8, width & 0xFF, 0x03,
         0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01,
         0xFF, 0xD9]
    )


@pytest.fixture(scope="session")
def image_server():
    """draw_url が取りに行く画像を返すローカルの HTTP サーバー。/<tag>.jpg で fake_jpeg(tag=tag) を返す"""
    import http.server
    import threading

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            name = self.path.lstrip("/")
            if not name.endswith(".jpg"):
                self.send_error(404)
                return
            body = fake_jpeg(tag=int(name[:-4]))
            self.send_response(200)
            self.send_header("Content-Type", "image/jpeg")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    yield f"http://127.0.0.1:{srv.server_address[1]}"
    srv.shutdown()
