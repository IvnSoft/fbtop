#pragma once
// DRM/KMS output: single dumb buffer + DirtyFB damage presentation.
// On shadow-buffered drivers (mgag200, simpledrm) the kernel blits damage
// to the real scanout, so one buffer + clip rects is the low-latency path;
// page flipping (it worked in an early prototype) is a possible second
// strategy for scanout drivers such as amdgpu.
#include <cstdint>
#include <string>
#include <vector>

#include "render/Canvas.h"

class DrmOutput {
public:
    ~DrmOutput();
    DrmOutput() = default;
    DrmOutput(const DrmOutput&) = delete;
    DrmOutput& operator=(const DrmOutput&) = delete;

    bool open(const std::string& cardPath);
    // Whether cardPath has a connected connector with modes. Needs no DRM
    // master and touches no display state, so main can ask before it takes
    // the console.
    // On false, why says why when it is not simply "nothing connected" (the
    // card cannot be opened, say).
    static bool hasConnectedOutput(const std::string& cardPath, std::string& why);
    // Pick a connected connector; use wantMode ("WxH", e.g. "1440x900") when it
    // is set and available, otherwise the connector's preferred mode.
    bool modeset(const std::string& wantMode = "");
    [[nodiscard]] int width() const { return w_; }
    [[nodiscard]] int height() const { return h_; }
    [[nodiscard]] const char* modeName() const { return modeName_.c_str(); }

    // Copy damage rects from the canvas shadow into the dumb buffer and
    // announce them via DirtyFB. No-op while inactive (VT switched away).
    void present(const Canvas& canvas, const std::vector<Rect>& damage);

    // Software cursor: erase previous position from the shadow, draw
    // the sprite at (x,y), DirtyFB only the two small rects involved.
    // resize=true draws a diagonal double-arrow (over a resize grab zone).
    void drawCursor(const Canvas& canvas, int x, int y, bool resize = false);
    // Erase the cursor and keep it hidden until the next drawCursor (idle hide).
    void hideCursor(const Canvas& canvas);

    // VT lifecycle hooks.
    bool dropMaster();
    bool resumeMaster(const Canvas& canvas);  // re-set master + full repaint
    [[nodiscard]] bool active() const { return active_; }
    // Check that the CRTC still scans out our framebuffer, and take it back
    // (SetCrtc + full repaint) if something else is showing. Returns false if it
    // had to. Cheap (one GETCRTC ioctl); called once per tick while active.
    bool ensureScanout(const Canvas& canvas);

    void restoreAndClose();

private:
    void blitRect(const uint32_t* src, Rect r);
    void dirty(const std::vector<Rect>& rects);

    int fd_ = -1;
    int w_ = 0, h_ = 0;
    std::string modeName_;
    uint32_t crtc_ = 0, connector_ = 0, fbId_ = 0, handle_ = 0, pitch_ = 0;
    uint64_t size_ = 0;
    uint8_t* map_ = nullptr;
    void* savedCrtc_ = nullptr;           // drmModeCrtc*
    void* mode_ = nullptr;                // drmModeModeInfo*
    Rect cursorPrev_;
    bool active_ = false;
    unsigned reasserts_ = 0;              // ensureScanout() takeovers, for the log
};
