/*
 * fonts/noto_cjk_24.bin（tools/fontgen で作る）を FreeInk の RuntimeGlyphSource として読む。
 * 形式は tools/fontgen/fontgen.cpp の先頭に書いてある。アプリに埋め込まれ、フラッシュから直接読む。
 */
#include "cjk_font.h"

#include <string.h>

extern const uint8_t noto_cjk_24_start[] asm("_binary_noto_cjk_24_bin_start");

namespace {

uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

class NotoCjk final : public freeink::ui::RuntimeGlyphSource {
public:
    NotoCjk()
    {
        const uint8_t *h = noto_cjk_24_start;
        if (memcmp(h, "MGF1", 4) == 0) {
            count_ = u32(h + 12);
            table_ = h + 16;
            bits_ = table_ + (size_t)count_ * 12;
        }
    }

    bool glyph(uint32_t cp, uint16_t, Glyph *out) override
    {
        const uint8_t *e = find(cp);
        if (!e) return false;
        int w = e[8], h = e[9];
        if (w * h > (int)sizeof(px_)) return false;
        const uint8_t *b = bits_ + u32(e + 4);
        for (int i = 0; i < w * h; i++) px_[i] = (b[i >> 3] >> (7 - (i & 7))) & 1 ? 255 : 0;
        *out = Glyph{px_, (uint16_t)w, (uint16_t)h, (int8_t)e[10], (int8_t)e[11], (int16_t)(u32(e) >> 24)};
        return true;
    }

    int16_t advance(uint32_t cp, uint16_t) override
    {
        const uint8_t *e = find(cp);
        return e ? (int16_t)(u32(e) >> 24) : 0;
    }

private:
    /** 字の表を二分探索する（コードポイント順） */
    const uint8_t *find(uint32_t cp) const
    {
        int lo = 0, hi = (int)count_ - 1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            const uint8_t *e = table_ + (size_t)mid * 12;
            uint32_t c = u32(e) & 0xFFFFFF;
            if (cp < c) hi = mid - 1;
            else if (cp > c) lo = mid + 1;
            else return e;
        }
        return nullptr;
    }

    uint32_t count_ = 0;
    const uint8_t *table_ = nullptr, *bits_ = nullptr;
    uint8_t px_[48 * 48];
};

NotoCjk s_cjk;

} // namespace

freeink::ui::RuntimeGlyphSource &cjk_font(void)
{
    return s_cjk;
}
