#!/bin/sh
# render.cpp を Mac の clang でビルドする（FreeInk の UI と ui_pages.cpp だけ。CJK のフォントは入れない）
set -e
cd "$(dirname "$0")"
FW=../../firmware
FI=$FW/managed_components/freeink-sdk/libs/ui/FreeInkUI
clang++ -std=gnu++2a -O1 -w -I$FI/include -I$FW/main/ui -I$FW/main \
  render.cpp $FW/main/ui/ui_pages.cpp $FI/src/*.cpp -o render
