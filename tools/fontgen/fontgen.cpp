// Noto Sans CJK を、ファームに埋め込む 24px の 1bit ビットマップフォントにする。
// 字の形は FreeInk の TtfFont（stb_truetype）で描く。ファームが実行時に TTF を描くのと同じ計算で、
// 覆われた割合が 64/255 以上の画素を黒にする（Muse の e-ink 画面と同じしきい値）。
//
// 出力の形式（リトルエンディアン）:
//   ヘッダ 16 バイト: "MGF1"、u16 文字の大きさ、u16 行の高さ、u16 アセント、u16 予備、u32 字数
//   字の表 12 バイト × 字数（コードポイント順）:
//     u32 コードポイント（下位24ビット）| 送り幅（上位8ビット）、u32 ビットマップの位置、u8 幅、u8 高さ、i8 左の余白、i8 上端（ベースラインから、上が負）
//   ビットマップ: 字ごとに行優先・1bit・左が上位ビット、字の先頭はバイト境界
//
// 使い方: fontgen <font.otf> <codepoints.txt> <out.bin> [size=24] [threshold=64]
#include <FontArena.h>
#include <TtfFont.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using freeink::font::Arena;
using freeink::font::GlyphBitmap;
using freeink::font::TtfFont;

static std::vector<uint8_t> load(const char *p)
{
    std::vector<uint8_t> v;
    FILE *f = fopen(p, "rb");
    if (!f) return v;
    int c;
    while ((c = fgetc(f)) != EOF) v.push_back((uint8_t)c);
    fclose(f);
    return v;
}

static void put16(std::vector<uint8_t> &o, unsigned v) { o.push_back(v & 0xff); o.push_back((v >> 8) & 0xff); }
static void put32(std::vector<uint8_t> &o, uint32_t v) { for (int i = 0; i < 4; i++) o.push_back((v >> (8 * i)) & 0xff); }

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: fontgen <font.otf> <codepoints.txt> <out.bin> [size] [threshold]\n");
        return 2;
    }
    const uint16_t size = argc > 4 ? (uint16_t)atoi(argv[4]) : 24;
    const int threshold = argc > 5 ? atoi(argv[5]) : 64;
    std::vector<uint8_t> ttf = load(argv[1]);
    if (ttf.empty()) {
        fprintf(stderr, "cannot read %s\n", argv[1]);
        return 1;
    }
    static Arena arena;
    std::vector<uint8_t> mem(1 << 20);
    arena.init(mem.data(), mem.size());
    TtfFont font;
    font.setEmSizing(true);
    if (!font.init(ttf.data(), (uint32_t)ttf.size(), arena)) {
        fprintf(stderr, "not a font: %s\n", argv[1]);
        return 1;
    }
    std::vector<uint32_t> cps;
    FILE *cf = fopen(argv[2], "r");
    unsigned cp;
    while (cf && fscanf(cf, "%x", &cp) == 1) cps.push_back(cp);
    if (cf) fclose(cf);

    std::vector<uint8_t> table, bits;
    uint32_t count = 0, skipped = 0;
    for (uint32_t c : cps) {
        if (!font.hasGlyph(c)) {
            skipped++;
            continue;
        }
        const GlyphBitmap *g = font.rasterize(c, size);
        int adv = g ? g->advance : 0;
        if (!g || adv > 255 || g->width > 255 || g->height > 255 || g->xoff < -128 || g->xoff > 127 || g->yoff < -128 ||
            g->yoff > 127) {
            fprintf(stderr, "U+%04X does not fit the format\n", c);
            return 1;
        }
        put32(table, c | ((uint32_t)adv << 24));
        put32(table, (uint32_t)bits.size());
        table.push_back((uint8_t)g->width);
        table.push_back((uint8_t)g->height);
        table.push_back((uint8_t)(int8_t)g->xoff);
        table.push_back((uint8_t)(int8_t)g->yoff);
        size_t n = (size_t)g->width * g->height;
        size_t start = bits.size();
        bits.resize(start + (n + 7) / 8, 0);
        for (size_t i = 0; i < n; i++) {
            if (g->pixels[i] >= threshold) bits[start + i / 8] |= (uint8_t)(0x80 >> (i % 8));
        }
        count++;
    }
    std::vector<uint8_t> out = {'M', 'G', 'F', '1'};
    put16(out, size);
    put16(out, (unsigned)font.lineHeight(size));
    put16(out, (unsigned)font.ascent(size));
    put16(out, 0);
    put32(out, count);
    out.insert(out.end(), table.begin(), table.end());
    out.insert(out.end(), bits.begin(), bits.end());
    FILE *of = fopen(argv[3], "wb");
    if (!of || fwrite(out.data(), 1, out.size(), of) != out.size()) {
        fprintf(stderr, "cannot write %s\n", argv[3]);
        return 1;
    }
    fclose(of);
    printf("%u glyphs (%u not in the font), %zu bytes, line %d, ascent %d\n", count, skipped, out.size(),
           font.lineHeight(size), font.ascent(size));
    return 0;
}
