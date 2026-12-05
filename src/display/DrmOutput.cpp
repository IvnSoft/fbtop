#include "display/DrmOutput.h"

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <string>
#include <cstring>

#include "util/Log.h"
#include "util/Parse.h"

namespace {

// 12x19 arrow, '#' outline, '.' fill, ' ' transparent.
constexpr int kCurW = 12, kCurH = 19;
constexpr const char* kCursor[kCurH] = {
    "#           ",
    "##          ",
    "#.#         ",
    "#..#        ",
    "#...#       ",
    "#....#      ",
    "#.....#     ",
    "#......#    ",
    "#.......#   ",
    "#........#  ",
    "#.....##### ",
    "#..#..#     ",
    "#.# #..#    ",
    "##  #..#    ",
    "#    #..#   ",
    "     #..#   ",
    "      #..#  ",
    "      #..#  ",
    "       ##   ",
};

} // namespace

DrmOutput::~DrmOutput() { restoreAndClose(); }

bool DrmOutput::hasConnectedOutput(const std::string& cardPath, std::string& why) {
    why.clear();
    const int fd = ::open(cardPath.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        why = "cannot open " + cardPath + ": " + std::strerror(errno) +
              " (is --card right?)";
        return false;
    }
    bool found = false;
    if (drmModeRes* res = drmModeGetResources(fd)) {
        for (int i = 0; i < res->count_connectors && !found; ++i)
            if (drmModeConnector* c = drmModeGetConnector(fd, res->connectors[i])) {
                found = c->connection == DRM_MODE_CONNECTED && c->count_modes > 0;
                drmModeFreeConnector(c);
            }
        drmModeFreeResources(res);
    }
    ::close(fd);
    return found;
}

bool DrmOutput::open(const std::string& cardPath) {
    fd_ = ::open(cardPath.c_str(), O_RDWR | O_CLOEXEC);
    if (fd_ < 0) {
        logf("drm: open %s failed: %s", cardPath.c_str(), std::strerror(errno));
        return false;
    }
    if (drmSetMaster(fd_) != 0)
        logf("drm: not master yet (%s), continuing, modeset will tell", std::strerror(errno));
    return true;
}

bool DrmOutput::modeset(const std::string& wantMode) {
    drmModeRes* res = drmModeGetResources(fd_);
    if (!res) {
        logf("drm: GetResources failed: %s", std::strerror(errno));
        return false;
    }
    drmModeConnector* conn = nullptr;
    for (int i = 0; i < res->count_connectors && !conn; ++i) {
        drmModeConnector* c = drmModeGetConnector(fd_, res->connectors[i]);
        if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0)
            conn = c;
        else if (c)
            drmModeFreeConnector(c);
    }
    if (!conn) {
        logf("drm: no connected connector");
        drmModeFreeResources(res);
        return false;
    }
    auto* mode = new drmModeModeInfo(conn->modes[0]);
    bool picked = false;
    if (!wantMode.empty()) {
        // Pin an explicit resolution rather than trusting the connector's
        // preferred mode: mgag200/iLO can advertise a lower fallback when the
        // display was not ready at startup, which shrinks the grid and clamps
        // the layout. An exact mode-name match wins; otherwise "WxH[@R]" picks
        // among the progressive modes of that size the one nearest R (or the
        // preferred-flagged one, else nearest 60 Hz). The kernel lists modes by
        // refresh, so "first WxH match" used to take a 75 Hz or interlaced mode.
        // A "WxH[@R]" string goes through the scoring below even when it is also
        // a mode name, because several modes share the name "1920x1080" and the
        // first listed may be 75 Hz. Only an unparsable string (a driver-specific
        // name like "1920x1080i") is matched by name.
        int ww = 0, hh = 0;
        double hz = 0;
        const bool parsed = parse::displayMode(wantMode, ww, hh, hz);
        for (int m = 0; m < conn->count_modes && !picked && !parsed; ++m)
            if (wantMode == conn->modes[m].name) {
                *mode = conn->modes[m];
                picked = true;
            }
        if (parsed) {
            double best = 1e9;
            for (int m = 0; m < conn->count_modes; ++m) {
                const drmModeModeInfo& cm = conn->modes[m];
                if (cm.hdisplay != ww || cm.vdisplay != hh ||
                    (cm.flags & DRM_MODE_FLAG_INTERLACE))
                    continue;
                double score = std::abs(static_cast<double>(cm.vrefresh) -
                                        (hz > 0 ? hz : 60.0));
                if (hz <= 0 && (cm.type & DRM_MODE_TYPE_PREFERRED)) score = -1;
                if (score < best) {
                    best = score;
                    *mode = cm;
                    picked = true;
                }
            }
        }
        if (!picked) {
            // Say what WAS offered: when this happens on a BMC console the list
            // shows whether the display simply was not ready (fallback modes
            // only) or the size is never offered, which need different fixes.
            std::string offered;
            for (int m = 0; m < conn->count_modes && m < 24; ++m) {
                char one[48];
                std::snprintf(one, sizeof one, "%s%s@%u", m ? " " : "",
                              conn->modes[m].name, conn->modes[m].vrefresh);
                offered += one;
            }
            logf("drm: requested mode '%s' unavailable, using preferred; "
                 "connector offers: %s", wantMode.c_str(), offered.c_str());
        }
    }
    if (!picked)
        for (int m = 0; m < conn->count_modes; ++m)
            if (conn->modes[m].type & DRM_MODE_TYPE_PREFERRED) {
                *mode = conn->modes[m];
                break;
            }
    mode_ = mode;
    connector_ = conn->connector_id;
    w_ = mode->hdisplay;
    h_ = mode->vdisplay;
    modeName_ = mode->name;

    // Choose a CRTC the connector can actually drive: scan its encoders and take
    // the first CRTC allowed by possible_crtcs. Blindly using res->crtcs[0] (or
    // only the current encoder's CRTC) could hand SetCrtc an incompatible pairing
    // on a multi-connector GPU and fail with EINVAL.
    crtc_ = 0;
    for (int e = 0; e < conn->count_encoders && !crtc_; ++e) {
        drmModeEncoder* enc = drmModeGetEncoder(fd_, conn->encoders[e]);
        if (!enc) continue;
        for (int i = 0; i < res->count_crtcs; ++i)
            if (enc->possible_crtcs & (1u << i)) { crtc_ = res->crtcs[i]; break; }
        drmModeFreeEncoder(enc);
    }
    if (!crtc_ && conn->encoder_id)
        if (drmModeEncoder* enc = drmModeGetEncoder(fd_, conn->encoder_id)) {
            crtc_ = enc->crtc_id;
            drmModeFreeEncoder(enc);
        }
    if (!crtc_ && res->count_crtcs > 0) crtc_ = res->crtcs[0];

    // Free the connector/resources on every exit from here on. The
    // process exits on a false return today, but a leak-free path keeps modeset
    // safe to ever call more than once (e.g. a future hotplug re-probe).
    const auto fail = [&](const char* what) {
        logf("drm: %s failed: %s", what, std::strerror(errno));
        drmModeFreeConnector(conn);
        drmModeFreeResources(res);
        return false;
    };

    drm_mode_create_dumb creq{};
    creq.width = w_;
    creq.height = h_;
    creq.bpp = 32;
    if (drmIoctl(fd_, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
        return fail("CREATE_DUMB");
    handle_ = creq.handle;
    pitch_ = creq.pitch;
    size_ = creq.size;

    uint32_t handles[4] = {handle_}, pitches[4] = {pitch_}, offsets[4] = {};
    if (drmModeAddFB2(fd_, w_, h_, DRM_FORMAT_XRGB8888, handles, pitches,
                      offsets, &fbId_, 0) != 0 &&
        drmModeAddFB(fd_, w_, h_, 24, 32, pitch_, handle_, &fbId_) != 0)
        return fail("AddFB");
    drm_mode_map_dumb mreq{};
    mreq.handle = handle_;
    if (drmIoctl(fd_, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0)
        return fail("MAP_DUMB");
    void* p = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, mreq.offset);
    if (p == MAP_FAILED)
        return fail("mmap");
    map_ = static_cast<uint8_t*>(p);

    savedCrtc_ = drmModeGetCrtc(fd_, crtc_);
    if (!savedCrtc_)
        logf("drm: GetCrtc failed (%s), cannot restore prior console on exit",
             std::strerror(errno));
    if (drmModeSetCrtc(fd_, crtc_, fbId_, 0, 0, &connector_, 1, mode) != 0)
        return fail("SetCrtc");
    active_ = true;
    logf("drm: modeset ok, %s (%dx%d), fb %u, pitch %u", modeName_.c_str(), w_, h_, fbId_, pitch_);
    drmModeFreeConnector(conn);
    drmModeFreeResources(res);
    return true;
}

void DrmOutput::blitRect(const uint32_t* src, Rect r) {
    for (int y = r.y; y < r.y + r.h; ++y)
        std::memcpy(map_ + static_cast<size_t>(y) * pitch_ + static_cast<size_t>(r.x) * 4,
                    src + static_cast<size_t>(y) * w_ + r.x,
                    static_cast<size_t>(r.w) * 4);
}

void DrmOutput::dirty(const std::vector<Rect>& rects) {
    std::vector<drm_clip_rect> clips;
    clips.reserve(rects.size());
    for (const Rect& r : rects)
        clips.push_back({static_cast<unsigned short>(r.x),
                         static_cast<unsigned short>(r.y),
                         static_cast<unsigned short>(r.x + r.w),
                         static_cast<unsigned short>(r.y + r.h)});
    if (!clips.empty()) drmModeDirtyFB(fd_, fbId_, clips.data(), clips.size());
}

void DrmOutput::present(const Canvas& canvas, const std::vector<Rect>& damage) {
    if (!active_ || !map_) return;
    for (const Rect& r : damage) blitRect(canvas.data(), r);
    dirty(damage);
    // Content may have painted over the cursor cell; put the sprite back.
    if (!cursorPrev_.empty())
        for (const Rect& r : damage)
            if (r.intersects(cursorPrev_)) {
                Rect at = cursorPrev_;
                cursorPrev_ = {};
                drawCursor(canvas, at.x, at.y);
                break;
            }
}

void DrmOutput::hideCursor(const Canvas& canvas) {
    if (!active_ || !map_) return;
    if (!cursorPrev_.empty()) {
        blitRect(canvas.data(), cursorPrev_);   // restore content under cursor
        dirty({cursorPrev_});
        cursorPrev_ = {};
    }
}

void DrmOutput::drawCursor(const Canvas& canvas, int x, int y, bool resize) {
    if (!active_ || !map_) return;
    std::vector<Rect> touched;
    if (!cursorPrev_.empty()) {          // erase: restore clean content
        blitRect(canvas.data(), cursorPrev_);
        touched.push_back(cursorPrev_);
    }
    const auto put = [&](int px, int py, uint32_t c) {
        if (px >= 0 && px < w_ && py >= 0 && py < h_)
            reinterpret_cast<uint32_t*>(map_ + static_cast<size_t>(py) * pitch_)[px] = c;
    };
    Rect r;
    if (resize) {
        // NW–SE double-headed arrow: black outline drawn first, white on top.
        constexpr int S = 15;
        r = Rect{x, y, S, S}.clipped(w_, h_);
        const auto diag = [&](uint32_t col, int spread) {
            for (int i = 3; i <= S - 4; ++i)
                for (int d = -spread; d <= spread; ++d) {
                    put(x + i + d, y + i, col);
                    put(x + i, y + i + d, col);
                }
        };
        const auto head = [&](int cxp, int cyp, int dx, int dy, uint32_t col, int t) {
            for (int k = 0; k < 6; ++k)
                for (int w = 0; w <= t; ++w) {
                    put(cxp + dx * k, cyp + w, col);
                    put(cxp + w, cyp + dy * k, col);
                }
        };
        head(x + 2, y + 2, 1, 1, 0xFF000000, 2);           // TL head outline
        head(x + S - 3, y + S - 3, -1, -1, 0xFF000000, 2); // BR head outline
        diag(0xFF000000, 2);
        head(x + 3, y + 3, 1, 1, 0xFFFFFFFF, 0);
        head(x + S - 4, y + S - 4, -1, -1, 0xFFFFFFFF, 0);
        diag(0xFFFFFFFF, 0);
    } else {
        r = Rect{x, y, kCurW, kCurH}.clipped(w_, h_);
        for (int cy = 0; cy < r.h; ++cy)
            for (int cx = 0; cx < r.w; ++cx) {
                const char c = kCursor[cy][cx];
                if (c == '#') put(x + cx, y + cy, 0xFF000000);
                else if (c == '.') put(x + cx, y + cy, 0xFFFFFFFF);
            }
    }
    if (!r.empty()) touched.push_back(r);
    cursorPrev_ = r;
    dirty(touched);
}

bool DrmOutput::dropMaster() {
    active_ = false;
    cursorPrev_ = {};
    if (drmDropMaster(fd_) != 0) {
        logf("drm: DropMaster failed: %s", std::strerror(errno));
        return false;
    }
    logf("drm: master dropped");
    return true;
}

bool DrmOutput::ensureScanout(const Canvas& canvas) {
    // Seen twice on a Matrox G200 server (mgag200) after a `systemctl restart`: the new instance
    // modesets successfully, keeps running and painting, but the monitor shows
    // the text console's framebuffer until a VT round-trip makes resumeMaster()
    // set the CRTC again. The kernel logs nothing. Whatever hands the scanout
    // back (fbcon/fbdev restoring its mode as the old instance goes away is the
    // suspect), checking the CRTC each tick turns a black dashboard into a
    // one-second glitch and records which framebuffer was there.
    if (!active_ || fd_ < 0) return true;
    drmModeCrtc* c = drmModeGetCrtc(fd_, crtc_);
    if (!c) return true;   // cannot tell; do not fight over it
    const uint32_t shown = c->buffer_id;
    const bool modeSet = c->mode_valid != 0;
    drmModeFreeCrtc(c);
    if (shown == fbId_ && modeSet) return true;
    ++reasserts_;
    const bool say = reasserts_ <= 5 || reasserts_ % 60 == 0;   // per tick: keep it quiet
    if (say)
        logf("drm: CRTC %u shows fb %u (%s), not ours (fb %u); taking it back (#%u)",
             crtc_, shown, modeSet ? "mode set" : "no mode", fbId_, reasserts_);
    auto* mode = static_cast<drmModeModeInfo*>(mode_);
    if (drmModeSetCrtc(fd_, crtc_, fbId_, 0, 0, &connector_, 1, mode) != 0) {
        if (say) logf("drm: SetCrtc while reasserting failed: %s", std::strerror(errno));
        return false;
    }
    present(canvas, {{0, 0, w_, h_}});
    return false;
}

bool DrmOutput::resumeMaster(const Canvas& canvas) {
    if (drmSetMaster(fd_) != 0) {
        logf("drm: SetMaster failed: %s", std::strerror(errno));
        return false;
    }
    auto* mode = static_cast<drmModeModeInfo*>(mode_);
    if (drmModeSetCrtc(fd_, crtc_, fbId_, 0, 0, &connector_, 1, mode) != 0) {
        logf("drm: SetCrtc on resume failed: %s", std::strerror(errno));
        return false;
    }
    active_ = true;
    present(canvas, {{0, 0, w_, h_}});
    logf("drm: master resumed, full repaint");
    return true;
}

void DrmOutput::restoreAndClose() {
    if (fd_ < 0) return;
    auto* old = static_cast<drmModeCrtc*>(savedCrtc_);
    if (old) {
        if (old->buffer_id)
            drmModeSetCrtc(fd_, old->crtc_id, old->buffer_id, old->x, old->y,
                           &connector_, 1, &old->mode);
        else
            // The CRTC was disabled before we took over; disable ours too rather
            // than leaving fbtop's last frame frozen on the console.
            drmModeSetCrtc(fd_, crtc_, 0, 0, 0, nullptr, 0, nullptr);
        drmModeFreeCrtc(old);
        savedCrtc_ = nullptr;
    } else if (crtc_) {
        // No saved state to restore, at least blank our CRTC so the console
        // isn't left showing a stale fbtop scanout.
        drmModeSetCrtc(fd_, crtc_, 0, 0, 0, nullptr, 0, nullptr);
    }
    if (map_) munmap(map_, size_);
    map_ = nullptr;
    if (fbId_) drmModeRmFB(fd_, fbId_);
    fbId_ = 0;
    if (handle_) {
        drm_mode_destroy_dumb dreq{};
        dreq.handle = handle_;
        drmIoctl(fd_, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
        handle_ = 0;
    }
    delete static_cast<drmModeModeInfo*>(mode_);
    mode_ = nullptr;
    drmDropMaster(fd_);
    close(fd_);
    fd_ = -1;
}
