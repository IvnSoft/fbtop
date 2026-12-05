#include "render/Canvas.h"

#include <utility>

void Canvas::reset(int w, int h) {
    w_ = w;
    h_ = h;
    px_.assign(static_cast<size_t>(w) * h, 0xFF000000u);
    damage_.clear();
    clip_ = {0, 0, w, h};
}

void Canvas::fill(Rect r, uint32_t argb) {
    r = bound(r);
    if (r.empty()) return;
    for (int y = r.y; y < r.y + r.h; ++y)
        std::fill_n(px_.data() + static_cast<size_t>(y) * w_ + r.x, r.w, argb);
    addDamage(r);
}

void Canvas::frame(Rect r, uint32_t argb) {
    fill({r.x, r.y, r.w, 1}, argb);
    fill({r.x, r.y + r.h - 1, r.w, 1}, argb);
    fill({r.x, r.y, 1, r.h}, argb);
    fill({r.x + r.w - 1, r.y, 1, r.h}, argb);
}

void Canvas::sparkline(Rect r, std::span<const float> values, uint32_t line,
                       uint32_t fillBg) {
    r = r.clipped(w_, h_);
    if (r.empty() || values.empty()) return;
    fill(r, fillBg);
    const int n = static_cast<int>(values.size());
    for (int i = 0; i < n; ++i) {
        const float v = std::clamp(values[i], 0.0f, 1.0f);
        const int x = r.x + (i * r.w) / n;
        const int colW = std::max(1, r.w / n);
        const int barH = static_cast<int>(v * (r.h - 2));
        fill({x, r.y + r.h - 1 - barH, colW, barH}, line);
    }
    addDamage(r);
}

void Canvas::blendGray(int x, int y, int w, int h, const uint8_t* gray,
                       int stride, uint32_t argb) {
    const Rect r = bound(Rect{x, y, w, h});
    if (r.empty()) return;
    const uint32_t sr = (argb >> 16) & 0xFF, sg = (argb >> 8) & 0xFF, sb = argb & 0xFF;
    for (int py = r.y; py < r.y + r.h; ++py) {
        const uint8_t* srow = gray + static_cast<size_t>(py - y) * stride + (r.x - x);
        uint32_t* drow = px_.data() + static_cast<size_t>(py) * w_ + r.x;
        for (int i = 0; i < r.w; ++i) {
            const uint32_t a = srow[i];
            if (a == 0) continue;
            if (a == 255) {
                drow[i] = argb | 0xFF000000u;
                continue;
            }
            const uint32_t d = drow[i];
            const uint32_t dr = (d >> 16) & 0xFF, dg = (d >> 8) & 0xFF, db = d & 0xFF;
            drow[i] = 0xFF000000u |
                      (((sr * a + dr * (255 - a)) / 255) << 16) |
                      (((sg * a + dg * (255 - a)) / 255) << 8) |
                      ((sb * a + db * (255 - a)) / 255);
        }
    }
    addDamage(r);
}

void Canvas::addDamage(Rect r) {
    r = r.clipped(w_, h_);
    if (!r.empty()) damage_.push_back(r);
}

std::vector<Rect> Canvas::takeDamage() {
    // Coalesce to keep the DirtyFB clip list small; beyond 32 rects a full
    // merge is cheaper than per-rect kernel blits.
    if (damage_.size() > 32) {
        Rect u = damage_[0];
        for (const Rect& r : damage_) {
            const int x1 = std::max(u.x + u.w, r.x + r.w);
            const int y1 = std::max(u.y + u.h, r.y + r.h);
            u.x = std::min(u.x, r.x);
            u.y = std::min(u.y, r.y);
            u.w = x1 - u.x;
            u.h = y1 - u.y;
        }
        damage_.assign(1, u);
    }
    return std::exchange(damage_, {});
}
