#!/bin/sh
# ステータス画面の CJK フォント（firmware/main/fonts/noto_cjk_24.bin）を作る。
#   1. Noto Sans CJK JP Regular（SIL OFL 1.1）を取得する（noto-cjk のコミットを固定）
#   2. 使う文字（codepoints.txt）に絞る（fonttools）
#   3. fontgen で 24px の 1bit ビットマップにする（FreeInk の TtfFont で描く。ファームの FreeInk が要るので、
#      先に firmware で idf.py build か idf.py reconfigure をして managed_components を用意しておく）
# 必要なもの: Python 3、curl、clang++（Xcode Command Line Tools）
set -eu
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
FI=$ROOT/firmware/managed_components/freeink-sdk
OUT=$ROOT/firmware/main/fonts/noto_cjk_24.bin
NOTO_COMMIT=165c01b46ea533872e002e0785ff17e44f6d97d8
NOTO_SHA256=68a3fc98800b2a27b371f2fb79991daf3633bd89309d4ffaa6946fd587f375b5

[ -d "$FI" ] || { echo "missing $FI: run idf.py reconfigure in firmware/ first" >&2; exit 1; }
mkdir -p .cache
SRC=.cache/NotoSansCJKjp-Regular.otf
if [ ! -s "$SRC" ]; then
  curl -fsSL -o "$SRC.tmp" "https://github.com/notofonts/noto-cjk/raw/$NOTO_COMMIT/Sans/OTF/Japanese/NotoSansCJKjp-Regular.otf"
  mv "$SRC.tmp" "$SRC"
fi
echo "$NOTO_SHA256  $SRC" | shasum -a 256 -c -

[ -x .cache/venv/bin/pyftsubset ] || { python3 -m venv .cache/venv && .cache/venv/bin/pip install -q 'fonttools==4.*'; }
UNICODES=$(sed -e 's/#.*//' -e 's/[[:space:]]//g' codepoints.txt | grep -v '^$' | tr '\n' ',' | sed 's/,$//')
.cache/venv/bin/pyftsubset "$SRC" --unicodes="$UNICODES" --layout-features='' --no-hinting \
  --drop-tables+=GSUB,GPOS,GDEF,VORG,vhea,vmtx --output-file=.cache/subset.otf
# 範囲を1字ずつの一覧にする（fontgen はフォントにない字を飛ばす）
.cache/venv/bin/python - <<'PY' > .cache/codepoints.list
for line in open("codepoints.txt"):
    line = line.split("#")[0].strip()
    if not line:
        continue
    a, _, b = line.replace("U+", "").partition("-")
    for c in range(int(a, 16), int(b or a, 16) + 1):
        print(f"{c:X}")
PY

S=$FI/libs/font/FreeInkFont
clang -c -O2 -I"$FI/libs/display/FreeInkDisplay/test/host/pro_stubs" -I"$S/include" "$S/src/FontAlloc.c" -o .cache/fontalloc.o
clang++ -std=gnu++2a -O2 -DFREEINK_DEVICE_STICKY=1 -Istubs -I"$FI/libs/display/FreeInkDisplay/test/host/pro_stubs" \
  -I"$S/include" -I"$S/third_party/stb" -I"$FI/libs/hardware/BoardConfig/include" \
  fontgen.cpp "$S/src/TtfFont.cpp" "$S/src/Gsub.cpp" "$S/src/Gpos.cpp" .cache/fontalloc.o -o .cache/fontgen
.cache/fontgen .cache/subset.otf .cache/codepoints.list "$OUT" 24 64
