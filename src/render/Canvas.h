#pragma once
// Software canvas: the malloc'd shadow buffer that is the single source of
// truth for screen content. All drawing happens here; damage rects
// accumulate and DrmOutput::present() consumes them. XRGB8888 only.
#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    [[nodiscard]] bool empty() const { return w <= 0 || h <= 0; }
    [[nodiscard]] Rect clipped(int cw, int ch) const {
        int x0 = std::max(x, 0), y0 = std::max(y, 0);
        int x1 = std::min(x + w, cw), y1 = std::min(y + h, ch);
        return {x0, y0, x1 - x0, y1 - y0};
    }
    [[nodiscard]] bool intersects(const Rect& o) const {
        return x < o.x + o.w && o.x < x + w && y < o.y + o.h && o.y < y + h;
    }
    [[nodiscard]] Rect intersect(const Rect& o) const {
        const int x0 = std::max(x, o.x), y0 = std::max(y, o.y);
        const int x1 = std::min(x + w, o.x + o.w), y1 = std::min(y + h, o.y + o.h);
        return {x0, y0, x1 - x0, y1 - y0};
    }
};

class Canvas {
public:
    void reset(int w, int h);
    [[nodiscard]] int width() const { return w_; }
    [[nodiscard]] int height() const { return h_; }
    [[nodiscard]] const uint32_t* data() const { return px_.data(); }

    void fill(Rect r, uint32_t argb);
    void frame(Rect r, uint32_t argb);           // 1px border
    // Blend an 8-bit coverage bitmap (glyph) in `argb`; clips, adds damage.
    void blendGray(int x, int y, int w, int h, const uint8_t* gray, int stride,
                   uint32_t argb);
    void sparkline(Rect r, std::span<const float> values, uint32_t line,
                   uint32_t fillBg);              // values in 0..1, ring order

    // Damage bookkeeping.
    void addDamage(Rect r);
    [[nodiscard]] std::vector<Rect> takeDamage();

    // Clip rectangle for fill/blendGray, in addition to the canvas bounds. The
    // shell sets it to a widget's box while that widget draws, so long text
    // (an exec plugin's output, a title, a list row) cannot paint over its
    // neighbours. Use ClipScope rather than calling
    // these directly.
    void setClip(Rect r) { clip_ = r; }
    void clearClip() { clip_ = {0, 0, w_, h_}; }

private:
    [[nodiscard]] Rect bound(Rect r) const { return r.clipped(w_, h_).intersect(clip_); }
    int w_ = 0, h_ = 0;
    Rect clip_{};
    std::vector<uint32_t> px_;
    std::vector<Rect> damage_;
};

// Clip drawing to r for the lifetime of the scope.
class ClipScope {
public:
    ClipScope(Canvas& c, Rect r) : c_(c) { c_.setClip(r); }
    ~ClipScope() { c_.clearClip(); }
    ClipScope(const ClipScope&) = delete;
    ClipScope& operator=(const ClipScope&) = delete;

private:
    Canvas& c_;
};
