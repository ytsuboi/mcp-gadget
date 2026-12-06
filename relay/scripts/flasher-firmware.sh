#!/bin/sh
# firmware/ のビルドを、Web Flasher が書き込む形（relay/public/flasher/firmware/<ボード>/）に並べる。
#   bootloader.bin、partition-table.bin、mcp-gadget.bin と、ESP Web Tools のマニフェスト（manifest.json）
# ボードごとに、firmware/ で先にビルドしておく（firmware/README.md の「ボード」）:
#   sticky: build/   e1001: build-e1001/   e1002: build-e1002/
# ビルドのないボードは飛ばす。relay をデプロイする前に実行する（bin は Git に入れない）
set -eu
cd "$(dirname "$0")/.."
VERSION=$(sed -n 's/^#define FW_VERSION "\(.*\)"/\1/p' ../firmware/main/app_main.cpp)
OUT=public/flasher/firmware
rm -rf "$OUT"
mkdir -p "$OUT"
found=0
for pair in sticky:build e1001:build-e1001 e1002:build-e1002; do
  board=${pair%%:*}
  BUILD=../firmware/${pair#*:}
  if [ ! -f "$BUILD/flasher_args.json" ]; then
    echo "$board: no build in firmware/${pair#*:}, skipped" >&2
    continue
  fi
  # ビルドのボードが合っているか（sdkconfig の CONFIG_MGD_BOARD_*）
  want=$(echo "$board" | tr a-z A-Z)
  grep -q "^#define CONFIG_MGD_BOARD_$want 1" "$BUILD/config/sdkconfig.h" || { echo "$board: firmware/${pair#*:} is not a $board build" >&2; exit 1; }
  mkdir -p "$OUT/$board"
  python3 - "$BUILD" "$OUT/$board" "$VERSION" "$board" <<'PY'
import json, shutil, struct, sys
from pathlib import Path

build, out, version, board = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3], sys.argv[4]
args = json.loads((build / "flasher_args.json").read_text())
assert args["extra_esptool_args"]["chip"] == "esp32s3"

# パーティションの終わりまでのフラッシュが要る（Seeed 版の make_manifest.py と同じ確かめ方）
table = (build / "partition_table" / "partition-table.bin").read_bytes()
end = 0
for i in range(0, len(table), 32):
    magic, _t, _s, offset, size = struct.unpack_from("<HBBII", table, i)
    if magic != 0x50AA:
        break
    end = max(end, offset + size)

parts = []
for offset, file in sorted(args["flash_files"].items(), key=lambda kv: int(kv[0], 16)):
    name = Path(file).name
    shutil.copyfile(build / file, out / name)
    parts.append({"path": name, "offset": int(offset, 16)})

manifest = {
    "name": "MCP gadget",
    "version": version,
    "board": board,
    "new_install_prompt_erase": True,
    "new_install_improv_wait_time": 0,  # Improv（Wi-Fi 設定の別方式）は使わない。設定はシリアルで送る
    "min_flash_bytes": end,
    "builds": [{"chipFamily": "ESP32-S3", "parts": parts}],
}
(out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
print(f"{board}: MCP gadget {version}: " + ", ".join(f"{p['path']} @ {p['offset']:#x}" for p in parts) + f", needs {end:#x} bytes of flash")
PY
  found=$((found + 1))
done
[ "$found" -gt 0 ] || { echo "no firmware build: run idf.py build in firmware/ first" >&2; exit 1; }
