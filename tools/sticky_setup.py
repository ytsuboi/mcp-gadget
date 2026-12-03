"""Sticky にシリアルで relay の URL、Wi-Fi、デバイストークンを送る（firmware/README.md「設定」、Web Flasher の代わり）

ファームは1行受け取るごとに保存して再起動するので、1行ずつ送って @<名前> ok を待つ。
USB-UART ブリッジ（CH343）の DTR / RTS は自動リセットにつながっているので、ポートを開いても動かさない。

  python tools/sticky_setup.py --port /dev/cu.usbserial-XXXX --relay http://192.168.0.10:8787 \
      --ssid MyWiFi --token mgd_…
  Wi-Fi のパスワードは環境変数 MGD_WIFI_PASS か、なければ入力を求める

pyserial が要る（ESP-IDF の Python 環境に入っている: ~/.espressif/python_env/*/bin/python）。
"""

from __future__ import annotations

import argparse
import getpass
import os
import sys
import time

import serial


def send(port: serial.Serial, line: str, name: str, timeout: float = 15.0) -> None:
    shown = line if name != "wifi" else line.split("\t")[0] + "\t********"
    print(f"> {shown}")
    port.reset_input_buffer()
    port.write((line + "\n").encode())
    port.flush()
    deadline = time.monotonic() + timeout
    buf = b""
    while time.monotonic() < deadline:
        buf += port.read(256)
        *lines, buf = buf.split(b"\n")  # 最後の要素は改行がまだ来ていない途中の行
        for raw in lines:
            text = raw.decode(errors="replace").strip()
            if text.startswith(f"@{name} "):
                print(text)
                if text != f"@{name} ok":
                    sys.exit(f"device refused {name}: {text}")
                return
        buf = buf[-512:]
    sys.exit(f"no reply for {name} within {timeout:.0f}s (is the firmware running?)")


def main() -> None:
    p = argparse.ArgumentParser()
    p.add_argument("--port", required=True)
    p.add_argument("--relay", help="relay の URL（http:// か https://）")
    p.add_argument("--ssid")
    p.add_argument("--token", default=os.environ.get("MGD_TOKEN"))
    a = p.parse_args()

    port = serial.Serial()
    port.port = a.port
    port.baudrate = 115200
    port.timeout = 0.2
    port.dtr = False  # 開いたときに ESP32 をリセットしない
    port.rts = False
    port.open()
    time.sleep(0.5)

    # 1行ごとに再起動するので、起動を待ってから次を送る
    if a.relay:
        send(port, f">relay={a.relay}", "relay")
        time.sleep(4)
    if a.ssid:
        pw = os.environ.get("MGD_WIFI_PASS")
        if pw is None:
            pw = getpass.getpass(f"Wi-Fi password for {a.ssid}: ")
        send(port, f">wifi={a.ssid}\t{pw}", "wifi")
        time.sleep(4)
    if a.token:
        send(port, f">gadget_token={a.token}", "gadget_token")
    port.close()
    print("done")


if __name__ == "__main__":
    main()
