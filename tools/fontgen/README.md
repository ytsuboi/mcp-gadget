# fontgen

ファームのステータス画面で使う CJK フォント `firmware/main/fonts/noto_cjk_24.bin` を作る。

```sh
cd firmware && idf.py reconfigure   # FreeInk（managed_components）を用意する
cd ../tools/fontgen && ./build.sh
```

1. Noto Sans CJK JP Regular（SIL OFL 1.1）を取得する。noto-cjk のコミットと SHA-256 を固定している
2. `codepoints.txt` の文字に絞る（fonttools）
3. `fontgen.cpp` で 24px の 1bit ビットマップにする。字の形は FreeInk の TtfFont（stb_truetype）で描くので、
   ファームが実行時に TTF を描いた場合と同じになる。覆われた割合が 64/255 以上の画素を黒にする

形式は `fontgen.cpp` の先頭を参照。読む側は `firmware/main/fonts/cjk_font.cpp`。
必要なもの: Python 3、curl、clang++（Xcode Command Line Tools）。
