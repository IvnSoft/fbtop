#pragma once
// FreeType text: one face, per-size glyph cache, gray-coverage blending into
// the Canvas. UTF-8 input is decoded to codepoints (no shaping/bidi, fine for
// labels, digits, degree/box-drawing glyphs a dashboard uses).
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "render/Canvas.h"

class Text {
public:
    ~Text();
    Text() = default;
    Text(const Text&) = delete;
    Text& operator=(const Text&) = delete;

    bool open(const std::string& fontPath);
    [[nodiscard]] bool ok() const { return face_ != nullptr; }

    // Draws at baseline (x, y); returns the advance width in px.
    int draw(Canvas& c, int x, int y, int px, uint32_t argb, std::string_view s);
    int measure(int px, std::string_view s);
    // Single codepoint at baseline (x, y); returns advance. For the terminal
    // cell grid, which already has decoded codepoints.
    int drawCp(Canvas& c, int x, int y, int px, uint32_t argb, uint32_t cp);

private:
    struct Glyph {
        int w = 0, h = 0, left = 0, top = 0, advance = 0;
        std::vector<uint8_t> gray;
    };
    const Glyph& glyph(int px, uint32_t codepoint);

    void* lib_ = nullptr;    // FT_Library
    void* face_ = nullptr;   // FT_Face
    int currentPx_ = 0;
    std::map<uint64_t, Glyph> cache_;
};
