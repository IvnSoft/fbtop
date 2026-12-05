#include "render/Text.h"

#include <ft2build.h>
#include FT_FREETYPE_H

#include "util/Log.h"
#include "util/Parse.h"   // parse::utf8 (validated UTF-8 decode; unit-tested)

bool Text::open(const std::string& fontPath) {
    FT_Library lib = nullptr;
    if (FT_Init_FreeType(&lib) != 0) {
        logf("text: FT_Init_FreeType failed");
        return false;
    }
    lib_ = lib;
    FT_Face face = nullptr;
    if (FT_New_Face(lib, fontPath.c_str(), 0, &face) != 0) {
        logf("text: cannot load font %s", fontPath.c_str());
        return false;
    }
    face_ = face;
    logf("text: font %s (%s %s)", fontPath.c_str(), face->family_name,
         face->style_name ? face->style_name : "");
    return true;
}

const Text::Glyph& Text::glyph(int px, uint32_t codepoint) {
    const uint64_t key = (static_cast<uint64_t>(px) << 32) | codepoint;
    if (auto it = cache_.find(key); it != cache_.end()) return it->second;

    auto* face = static_cast<FT_Face>(face_);
    if (px != currentPx_) {
        FT_Set_Pixel_Sizes(face, 0, px);
        currentPx_ = px;
    }
    Glyph g;
    if (FT_Load_Char(face, static_cast<FT_ULong>(codepoint), FT_LOAD_RENDER) == 0) {
        const FT_GlyphSlot slot = face->glyph;
        const FT_Bitmap& bm = slot->bitmap;
        g.w = static_cast<int>(bm.width);
        g.h = static_cast<int>(bm.rows);
        g.left = slot->bitmap_left;
        g.top = slot->bitmap_top;
        g.advance = static_cast<int>(slot->advance.x >> 6);
        g.gray.resize(static_cast<size_t>(g.w) * g.h);
        // Normalise to one gray byte per pixel. pitch may be negative (bottom-up);
        // buffer + row*pitch addresses the logical row either way. A bitmap-only
        // (--font PCF/BDF) glyph is FT_PIXEL_MODE_MONO: 1 bit/pixel, so a raw
        // width-byte copy would read past each packed row; unpack it.
        const int pitch = bm.pitch;
        if (bm.pixel_mode == FT_PIXEL_MODE_GRAY) {
            for (int row = 0; row < g.h; ++row)
                std::copy_n(bm.buffer + static_cast<ptrdiff_t>(row) * pitch, g.w,
                            g.gray.data() + static_cast<size_t>(row) * g.w);
        } else if (bm.pixel_mode == FT_PIXEL_MODE_MONO) {
            for (int row = 0; row < g.h; ++row) {
                const unsigned char* srow = bm.buffer + static_cast<ptrdiff_t>(row) * pitch;
                for (int col = 0; col < g.w; ++col)
                    g.gray[static_cast<size_t>(row) * g.w + col] =
                        (srow[col >> 3] & (0x80 >> (col & 7))) ? 255 : 0;
            }
        } else {
            g = Glyph{};   // unsupported (LCD/BGRA): render nothing rather than corrupt
        }
    }
    // Crude cap so a terminal streaming diverse Unicode over long uptime can't
    // grow the cache without bound. References returned by
    // glyph() are used before the next call, so clearing here is safe.
    constexpr size_t kCacheCap = 4096;
    if (cache_.size() >= kCacheCap) cache_.clear();
    return cache_.emplace(key, std::move(g)).first->second;
}

int Text::draw(Canvas& c, int x, int y, int px, uint32_t argb, std::string_view s) {
    if (!ok()) return 0;
    int pen = x;
    for (size_t i = 0; i < s.size();) {
        uint32_t cp = 0;
        i += parse::utf8(s, i, cp);
        const Glyph& g = glyph(px, cp);
        if (g.w > 0)
            c.blendGray(pen + g.left, y - g.top, g.w, g.h, g.gray.data(), g.w, argb);
        pen += g.advance;
    }
    return pen - x;
}

int Text::drawCp(Canvas& c, int x, int y, int px, uint32_t argb, uint32_t cp) {
    if (!ok()) return 0;
    const Glyph& g = glyph(px, cp);
    if (g.w > 0)
        c.blendGray(x + g.left, y - g.top, g.w, g.h, g.gray.data(), g.w, argb);
    return g.advance;
}

int Text::measure(int px, std::string_view s) {
    if (!ok()) return 0;
    int w = 0;
    for (size_t i = 0; i < s.size();) {
        uint32_t cp = 0;
        i += parse::utf8(s, i, cp);
        w += glyph(px, cp).advance;
    }
    return w;
}

Text::~Text() {
    if (face_) FT_Done_Face(static_cast<FT_Face>(face_));
    if (lib_) FT_Done_FreeType(static_cast<FT_Library>(lib_));
}
