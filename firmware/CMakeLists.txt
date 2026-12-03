# MCP gadget firmware for the Seeed reTerminal Sticky
# ESP-IDF v6.0.3（Muse SDK と同じ版）
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# FreeInk（MIT）は Sticky のパネルを駆動する。どの基板かをビルド時に選ぶ（freeink-sdk の docs/esp-idf.md）
idf_build_set_property(COMPILE_DEFINITIONS "FREEINK_DEVICE_STICKY=1" APPEND)
# フレームバッファは1面（Muse の components/muse/CMakeLists.txt と同じ）。2面だと FreeInk が書き換えのたびに入れ替え、
# DisplayTarget が古い面に描いて画面が白くなる。前の絵はパネルの RAM が持っている
idf_build_set_property(COMPILE_DEFINITIONS "EINK_DISPLAY_SINGLE_BUFFER_MODE=1" APPEND)
idf_build_set_property(CXX_COMPILE_OPTIONS "-std=gnu++2a" APPEND)
project(mcp-gadget)
