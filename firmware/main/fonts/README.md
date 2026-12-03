# fonts

- `noto_cjk_24.bin`: ステータス画面の CJK フォント。Noto Sans CJK JP Regular（SIL Open Font License 1.1、
  https://github.com/notofonts/noto-cjk のコミット 165c01b）を、24px の 1bit ビットマップにしたもの（33,522 字、2.4MB）。
  `tools/fontgen/build.sh` で作り直せる。入れる文字は `tools/fontgen/codepoints.txt`
  （かな、CJK 統合漢字すべて、全角、ハングル、Latin-1、一般の約物、記号）。
  字の形は FreeInk の TtfFont（stb_truetype）で描き、覆われた割合が 64/255 以上の画素を黒にしている
- `cjk_font.cpp`: 上のファイルを FreeInk の代替グリフとして読む

ステータス画面の英数字は FreeInk 内蔵の Noto Sans（Regular 24px、ASCII）で描き、それにない文字をこのフォントで描く。
字の形は日本の字形（JP 版）なので、中国語や韓国語の漢字も日本の形になる。
