#pragma once
// Embedded terminal widget: a real shell on a PTY, its screen maintained by
// libtsm (VT parser + grid + scrollback) and rendered as a cell grid with our
// FreeType font. Compiled only when libtsm is available (FBTOP_HAVE_LIBTSM);
// otherwise the "terminal" type is unknown and its config is skipped.
//
// Security: typing is gated by the shell's PAM unlock (the widget is
// glanceable when locked, interactive only when focused after unlock);
// relock drops focus. The shell process persists across relocks (pinned).
#include <cstdint>
#include <chrono>
#include <string>

#include "input/Input.h"
#include "widgets/Widgets.h"

struct tsm_screen;
struct tsm_vte;

class TerminalWidget final : public Widget {
public:
    ~TerminalWidget() override;
    [[nodiscard]] const char* type() const override { return "terminal"; }
    void configure(const TomlLite& t) override;
    void layout(Rect px, Text& text, const Theme& theme) override;
    void tick() override;   // relaunches a shell that is backing off
    void draw(DrawCtx ctx, Rect px) const override;

    [[nodiscard]] int ptyFd() const override { return ptyFd_; }
    [[nodiscard]] bool wantsFocus() const override { return true; }
    [[nodiscard]] bool gated() const override { return true; }
    void setFocused(bool f) override { focused_ = f; needFull_ = true; }
    void invalidate() override { needFull_ = true; }
    bool feedKey(const KeyEvent& ke) override;
    bool pump() override;
    // Collect shells parked by any terminal's teardown (stuck in the kernel
    // past the grace). Shell::tick calls it, so they are reaped even after the
    // last terminal widget is gone.
    static void reapParked();
    [[nodiscard]] bool wantsMouse() const override { return trackMode_ != 0; }
    void handleMouse(Rect box, const Theme& t, int x, int y, MouseBtn b,
                     MouseEvt e) override;
    bool handleWheel(Rect box, const Theme& t, int x, int y, int dir) override;

    // libtsm write callback; public so the C trampoline can reach the pty fd.
    static void writeCb(tsm_vte* vte, const char* u8, size_t len, void* data);
    // Called from the mouse-mode trampoline (keeps the libtsm enum in the .cpp).
    void onMouseMode(int mode, bool pixels) {
        trackMode_ = mode;
        trackPixels_ = pixels;
    }

private:
    void createTsm();
    void launchPty();
    void scheduleRespawn(const char* why);   // arm the next launch with backoff
    void teardownChild();
    void restartAfterExit();   // the shell exited: end its session, relaunch

    tsm_screen* screen_ = nullptr;
    tsm_vte* vte_ = nullptr;
    int ptyFd_ = -1;
    int child_ = -1;
    // Respawn backoff: a shell that dies within 2 s of starting, or a launch
    // whose forkpty fails, waits backoff_ (doubling to 30 s) before the next
    // launch, instead of a fork/exec storm at event-loop speed.
    std::chrono::steady_clock::time_point spawnedAt_{}, respawnAt_{};
    std::chrono::milliseconds backoff_{0};
    bool respawnPending_ = false;
    bool inPump_ = false;   // writeCb is answering the guest from inside pump()
    std::string shell_ = "/bin/bash";
    std::string command_;   // if set, run `sh -c command` instead of the shell
    int fontPx_ = 14;
    int scrollback_ = 2000;
    bool hint_ = true;      // show the "(click to focus)" hint when unfocused
    int cellW_ = 8, cellH_ = 17;
    int cols_ = 80, rows_ = 24;
    bool focused_ = false;
    int trackMode_ = 0;          // libtsm mouse track mode (0 = off)
    bool trackPixels_ = false;
    // Age-based partial redraw: only cells changed since lastAge_ (plus the two
    // cursor cells) are repainted, so a fast-scrolling / key-repeating terminal
    // doesn't repaint its whole grid each frame. needFull_ forces a full pass.
    mutable std::uint64_t lastAge_ = 0;
    mutable bool needFull_ = true;
    mutable int prevCurX_ = -1, prevCurY_ = -1;
};
