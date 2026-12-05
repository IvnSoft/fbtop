#pragma once
// The widget shell: owns instances, hit-testing, grid-snapped edit mode,
// and the "glanceable but gated" security overlays. A plain
// click on a process opens the signal menu; choosing a signal requires a
// PAM unlock (unless already unlocked and within the relock window), then a
// confirmation, then the signal is delivered via pidfd and audited.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "config/Config.h"
#include "input/Input.h"
#include "render/Canvas.h"
#include "render/Text.h"
#include "ui/Theme.h"
#include "widgets/Widgets.h"

class Shell {
public:
    Shell(Config& cfg, Text& text, const Theme& theme)
        : cfg_(cfg), text_(text), theme_(theme) {}
    ~Shell();

    bool load(int screenW, int screenH);
    // Re-read the widget files and rebuild the layout in place (SIGHUP). A live
    // terminal whose file+type is unchanged keeps its session; only its position
    // updates. Startup-only settings (resolution, refresh, layout, font) are not
    // reapplied here.
    void reload(Canvas& c);
    void tick();                     // sample widgets + handle auto-relock
    void renderAll(Canvas& c);
    void renderWidgets(Canvas& c);

    [[nodiscard]] bool overlayActive() const { return overlay_ != Overlay::None; }
    // Keyboard should route into the shell (overlay open or a terminal focused)
    // rather than to global hotkeys.
    [[nodiscard]] bool wantsKeys() const {
        return overlay_ != Overlay::None || focusedTerm_ >= 0;
    }

    // Interaction; return true when the canvas changed (present needed).
    bool onPointerMove(Canvas& c, int x, int y);
    bool onButton(Canvas& c, bool down, int x, int y);
    bool onKey(Canvas& c, const KeyEvent& ke);
    bool onWheel(Canvas& c, int x, int y, int dir);   // dir + up / - down

    // True when the pointer is over a widget's resize grab zone (for the
    // cursor shape). False during overlays.
    [[nodiscard]] bool overResizeZone(int x, int y) const;

    // Terminal PTY fds for the main epoll loop.
    [[nodiscard]] std::vector<int> terminalFds() const;
    bool pumpFd(Canvas& c, int fd);  // drain a terminal's pty, redraw

    // eventfd signalled when a background PAM authentication finishes; the main
    // loop watches it and calls onAuthComplete. -1 until load().
    [[nodiscard]] int authFd() const { return authFd_; }
    void onAuthComplete(Canvas& c);

    void relock();                   // called on VT switch-away
    void clearHover(Canvas& c);      // drop hover highlight (e.g. on cursor hide)

#ifdef FBTOP_SELFTEST
    // Debug-only (env FBTOP_RESIZE_TEST, and only in a -DFBTOP_SELFTEST=ON
    // build): drive a resize drag on the first terminal widget to varying
    // sizes, exercising the runtime-resize path headlessly under a sanitizer.
    // It grants the unlock without PAM, so release builds do not contain it.
    void selfTestResize(Canvas& c, int phase);
#endif

private:
    enum class Mode { Idle, Press, Move, Resize };
    enum class Overlay { None, SignalMenu, Unlock, Confirm };
    enum class Pending { None, Signal, Terminal, Edit };   // what an unlock unblocks
    struct Button {
        Rect rect;
        int action = 0;
        std::string label;
        uint32_t tint = 0;
    };

    [[nodiscard]] Rect boxOf(const Widget& w) const;
    [[nodiscard]] int hit(int x, int y) const;
    // Widget indices back to front: by z, and by load order among equal z.
    // Drawing and hit-testing both follow it, so a click lands on the widget
    // that is visible there.
    [[nodiscard]] std::vector<int> drawOrder() const;
    // Exact grid boundaries: cols_/rows_ are chosen so the grid fills the
    // screen edge-to-edge (colX(cols_)==screenW), columns differing by ≤1px.
    [[nodiscard]] int colX(int i) const;
    [[nodiscard]] int rowY(int i) const;
    [[nodiscard]] int colAt(int px) const;   // nearest column boundary
    [[nodiscard]] int rowAt(int py) const;
    void drawBackground(Canvas& c) const;
    void drawOverlays(Canvas& c);
    void drawWatermark(Canvas& c) const;

    // Gate.
    [[nodiscard]] bool unlocked() const;
    void grantUnlock();
    // An action under a running lease restarts its timer (never grants one) and
    // is audited, so the journal shows the lease being used and extended, not
    // only the unlock that opened it.
    void renewLease(const char* action, const std::string& detail);
    void auditLayoutSave(const Widget& w, bool ok);

    // Overlay transitions.
    void openSignalMenu(const ProcTarget& t);
    void beginSignal(Canvas& c, int sig);   // pidfd + branch to unlock/confirm
    void openUnlock();
    void openConfirm();
    void deliverPending(bool renew);   // renew: the action extends a running lease
    void setFocus(int widgetIndex);         // terminal keyboard focus
    [[nodiscard]] std::vector<std::string> unlockCandidates() const;
    [[nodiscard]] std::string candidateDesc() const;
    void closeOverlay(Canvas& c);
    void resetOverlay();                    // closeOverlay without the repaint
    bool dispatchOverlayClick(Canvas& c, int x, int y);
    void layoutButtons(const std::vector<std::pair<std::string, int>>& items,
                       Rect dialog, uint32_t killTint);
    void drawDialog(Canvas& c, const std::string& title,
                    const std::vector<std::string>& lines);

    Config& cfg_;
    Text& text_;
    const Theme& theme_;
    std::vector<std::unique_ptr<Widget>> widgets_;
    int cols_ = 0, rows_ = 0, screenW_ = 0, screenH_ = 0;
    int maxZ_ = 0;      // next stacking value; raising a widget bumps it

    Mode mode_ = Mode::Idle;
    int hover_ = -1, active_ = -1;
    int pressX_ = 0, pressY_ = 0;
    // The last button press went to a mouse-tracking focused terminal, so its
    // release belongs there too (even if the pointer left the box).
    bool termPress_ = false;
    int grabDx_ = 0, grabDy_ = 0;
    bool resizeX_ = false, resizeY_ = false;

    Overlay overlay_ = Overlay::None;
    Pending pending_ = Pending::None;
    int focusedTerm_ = -1;
    int pendingTerm_ = -1;
    ProcTarget target_;
    int pendingSig_ = 0;
    int pidfd_ = -1;
    std::string password_;
    std::string status_;             // transient message inside a dialog
    std::vector<std::string> candidates_;   // accounts to try for this unlock
    Rect dialog_{};
    std::vector<Button> buttons_;

    bool unlocked_ = false;
    std::string leaseUser_;          // account whose password opened the lease
    bool repaintAll_ = false;        // relock() closed a dialog; clear it next frame
    std::chrono::steady_clock::time_point unlockExpiry_{};

    // Background PAM auth (keeps the ~100ms hash off the render loop).
    int authFd_ = -1;
    std::thread authThread_;
    std::atomic<bool> authInFlight_{false};
    bool authOk_ = false;
    std::string authGranted_;
    // Request generation. Bumped when an unlock dialog opens and whenever an
    // in-flight request is cancelled/superseded (Esc, relock, VT switch-away).
    // The worker stamps its result with the gen it ran for; onAuthComplete
    // discards a result whose gen is no longer current, so a cancelled or
    // off-screen authentication can never grant the session or fire its action.
    uint64_t authGen_ = 0;
    uint64_t authResultGen_ = 0;
};
