#include "ui/Shell.h"

#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

#include <xkbcommon/xkbcommon-keysyms.h>
#include <system_error>

#include "security/PamAuth.h"
#include "security/Signals.h"
#include "util/Log.h"
#ifdef FBTOP_HAVE_LIBTSM
#include "widgets/Terminal.h"
#endif

namespace {
// Small padlock glyph (rects) marking a gated widget while locked.
void drawLock(Canvas& c, int x, int y, uint32_t col) {
    c.fill({x, y + 6, 12, 9}, col);        // body
    c.fill({x + 2, y, 8, 2}, col);         // shackle top
    c.fill({x + 2, y, 2, 7}, col);         // shackle left
    c.fill({x + 8, y, 2, 7}, col);         // shackle right
    c.fill({x + 5, y + 9, 2, 3}, 0xFF000000);  // keyhole
}

// Wipe a password buffer before releasing it (best-effort defense-in-depth so
// the plaintext doesn't linger in freed heap). explicit_bzero isn't optimized
// away like memset can be.
void scrub(std::string& s) {
    if (!s.empty()) explicit_bzero(&s[0], s.size());
    s.clear();
}

// A password copy that wipes itself when destroyed, wherever that happens:
// in the PAM worker after the check, or with std::thread's state if the
// thread could not be started at all.
struct Secret {
    std::string s;
    explicit Secret(std::string&& v) : s(std::move(v)) {}
    Secret(Secret&&) = default;
    Secret(const Secret&) = delete;
    Secret& operator=(const Secret&) = delete;
    Secret& operator=(Secret&&) = delete;
    ~Secret() { scrub(s); }
};

constexpr int kEdgePx = 16;      // resize grab zone at right/bottom edges
constexpr int kMinW = 3, kMinH = 2;
// Stacking ceiling, far below INT_MAX: ++maxZ_ runs on load and on every raise.
constexpr int kMaxZ = 1000000;
constexpr int kDragThresh = 4;   // px before a press becomes a drag
constexpr int kBtnH = 44, kBtnPad = 14, kBtnGap = 10;

// Action ids for overlay buttons (signal ids are the signal numbers).
constexpr int kCancel = -1;
constexpr int kConfirm = -2;
} // namespace

Shell::~Shell() {
    for (auto& w : widgets_) w->requestStop();   // parallel wind-down, then joins
    if (authThread_.joinable()) authThread_.join();
    if (authFd_ >= 0) close(authFd_);
}

bool Shell::load(int screenW, int screenH) {
    screenW_ = screenW;
    screenH_ = screenH;
    if (authFd_ < 0) {
        authFd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (authFd_ < 0)
            logf("shell: eventfd failed (%s), unlock cannot complete",
                 std::strerror(errno));   // gate stays locked, but no crash
    }
    // Round to the nearest whole number of cells near the target size, then
    // derive exact boundaries, the grid fills the screen with no dead strip.
    // Bound the cell so an absurd [grid].cell can't collapse the grid to 1x1
    // (which would then break the clamps below); at least ~4 cells per axis.
    const int target = std::clamp(cfg_.cellPx(), 16,
                                  std::max(16, std::min(screenW, screenH) / 4));
    cols_ = std::max(1, (screenW + target / 2) / target);
    rows_ = std::max(1, (screenH + target / 2) / target);
    widgets_ = cfg_.instantiate();
    logf("shell: %zu widget(s), grid %dx%d (cells ~%dx%dpx, fills %dx%d)",
         widgets_.size(), cols_, rows_, screenW_ / cols_, screenH_ / rows_,
         screenW_, screenH_);
    for (int i = 0; i < static_cast<int>(widgets_.size()); ++i) {
        Widget& w = *widgets_[i];
        // Lower bound must not exceed the upper: on a very small grid (cols_ <
        // kMinW) a plain clamp(w, kMinW, cols_) would have lo > hi, which is UB
        // and aborts on a hardened libstdc++.
        w.grid.w = std::clamp(w.grid.w, std::min(kMinW, cols_), cols_);
        w.grid.h = std::clamp(w.grid.h, std::min(kMinH, rows_), rows_);
        w.grid.x = std::clamp(w.grid.x, 0, cols_ - w.grid.w);
        w.grid.y = std::clamp(w.grid.y, 0, rows_ - w.grid.h);
        if (w.z < 0) w.z = i;             // no persisted z → stack by load order
        w.z = std::min(w.z, kMaxZ);       // Config caps it too; ++maxZ_ must not overflow
        maxZ_ = std::max(maxZ_, w.z);
        w.layout(boxOf(w), text_, theme_);   // terminals size/spawn here
    }
    ++maxZ_;                              // next raise goes above everything
    return !widgets_.empty();
}

void Shell::reload(Canvas& c) {
    // Re-read the widget files and rebuild the set in place. A live terminal
    // (running shell + scrollback) whose file and type are unchanged is kept and
    // only repositioned; everything else is rebuilt. Global settings read only at
    // startup (resolution, refresh interval, keyboard layout, font) are NOT
    // reapplied here; those still need a restart.
    const int target = std::clamp(cfg_.cellPx(), 16,
                                  std::max(16, std::min(screenW_, screenH_) / 4));
    cols_ = std::max(1, (screenW_ + target / 2) / target);
    rows_ = std::max(1, (screenH_ + target / 2) / target);

    // Drop any interaction that could reference a widget about to be replaced,
    // and relock: the reload may have changed who can unlock or for how long,
    // and a lease granted under the old rules must not carry over.
    if (overlay_ != Overlay::None) closeOverlay(c);
    relock();
    hover_ = -1;
    active_ = -1;
    mode_ = Mode::Idle;

    std::vector<std::unique_ptr<Widget>> fresh = cfg_.instantiate();
    std::vector<std::unique_ptr<Widget>> next;
    next.reserve(fresh.size());
    for (auto& fw : fresh) {
        std::unique_ptr<Widget> keep;
        // A live terminal is kept only if nothing but its placement changed:
        // an edited command, shell or scrollback means a new session.
        // The discarded fresh instance has not spawned anything yet
        // (that happens in layout()).
        for (auto& ow : widgets_)
            if (ow && ow->ptyFd() >= 0 && ow->file == fw->file &&
                std::strcmp(ow->type(), fw->type()) == 0 &&
                ow->settings == fw->settings) {
                keep = std::move(ow);          // a live terminal: keep its session
                break;
            }
        if (keep) {
            keep->grid = fw->grid;             // take the new position/size/title
            keep->z = fw->z;
            keep->title = fw->title;
            next.push_back(std::move(keep));
        } else {
            next.push_back(std::move(fw));
        }
    }
    // Old widgets not carried over are destroyed here: removed widgets, and any
    // terminal whose settings changed (its shell is reaped by the destructor).
    // Ask them all to stop first, so their workers wind down in parallel.
    for (auto& ow : widgets_)
        if (ow) ow->requestStop();
    widgets_ = std::move(next);

    maxZ_ = 0;
    for (int i = 0; i < static_cast<int>(widgets_.size()); ++i) {
        Widget& w = *widgets_[i];
        w.grid.w = std::clamp(w.grid.w, std::min(kMinW, cols_), cols_);
        w.grid.h = std::clamp(w.grid.h, std::min(kMinH, rows_), rows_);
        w.grid.x = std::clamp(w.grid.x, 0, cols_ - w.grid.w);
        w.grid.y = std::clamp(w.grid.y, 0, rows_ - w.grid.h);
        if (w.z < 0) w.z = i;
        w.z = std::min(w.z, kMaxZ);
        maxZ_ = std::max(maxZ_, w.z);
        w.layout(boxOf(w), text_, theme_);   // new terminals spawn; kept ones resize
    }
    ++maxZ_;

    tick();          // prime new samplers so they do not flash empty for a frame
    renderAll(c);
    logf("shell: reloaded, %zu widget(s), grid %dx%d", widgets_.size(), cols_, rows_);
}

int Shell::colX(int i) const {
    return static_cast<int>(std::llround(static_cast<double>(i) * screenW_ / cols_));
}
int Shell::rowY(int i) const {
    return static_cast<int>(std::llround(static_cast<double>(i) * screenH_ / rows_));
}
int Shell::colAt(int px) const {
    return std::clamp(static_cast<int>(std::llround(
                          static_cast<double>(px) * cols_ / screenW_)),
                      0, cols_);
}
int Shell::rowAt(int py) const {
    return std::clamp(static_cast<int>(std::llround(
                          static_cast<double>(py) * rows_ / screenH_)),
                      0, rows_);
}

Rect Shell::boxOf(const Widget& w) const {
    const int x = colX(w.grid.x), y = rowY(w.grid.y);
    return {x, y, colX(w.grid.x + w.grid.w) - x, rowY(w.grid.y + w.grid.h) - y};
}

std::vector<int> Shell::drawOrder() const {
    std::vector<int> order(widgets_.size());
    for (int i = 0; i < static_cast<int>(widgets_.size()); ++i) order[i] = i;
    // stable_sort: equal z keeps load order, so the later widget is on top.
    // std::sort left ties in an order hit() did not share, and a click on a
    // visible TOP row could open the signal menu for a covered TOP's process.
    std::stable_sort(order.begin(), order.end(),
                     [&](int a, int b) { return widgets_[a]->z < widgets_[b]->z; });
    return order;
}

int Shell::hit(int x, int y) const {
    const std::vector<int> order = drawOrder();
    for (auto it = order.rbegin(); it != order.rend(); ++it) {   // front first
        const Rect b = boxOf(*widgets_[*it]);
        if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h) return *it;
    }
    return -1;
}

// ------------------------------------------------------------------ gate

bool Shell::unlocked() const {
    return unlocked_ && std::chrono::steady_clock::now() < unlockExpiry_;
}

void Shell::grantUnlock() {
    unlocked_ = true;
    unlockExpiry_ = std::chrono::steady_clock::now() +
                    std::chrono::seconds(cfg_.relockSeconds());
}

void Shell::renewLease(const char* action, const std::string& detail) {
    if (!unlocked()) return;
    grantUnlock();
    sec::auditLease(action, leaseUser_,
                    detail + ", lease renewed for " +
                        std::to_string(cfg_.relockSeconds()) + "s");
}

void Shell::auditLayoutSave(const Widget& w, bool ok) {
    char where[96];
    std::snprintf(where, sizeof where, " (%d,%d %dx%d z%d)", w.grid.x, w.grid.y,
                  w.grid.w, w.grid.h, w.z);
    sec::auditLease("layout-save", leaseUser_, w.file + where, ok);
}

void Shell::relock() {
    if (unlocked_) {
        unlocked_ = false;
        logf("shell: relocked");
    }
    if (authInFlight_) ++authGen_;   // supersede any in-flight/off-screen auth
    setFocus(-1);   // never leave a terminal typable off-screen / while locked
    // Close any dialog and abandon any drag. A Confirm dialog left on screen
    // after the lease lapsed would still deliver its signal on click, and that
    // delivery used to grant a fresh lease, so a passer-by got the root
    // terminal with no password. An Unlock dialog left
    // open while switched away could be typed into blind from another VT. The
    // caller may have no canvas (VT switch-away), so the repaint is deferred to
    // the next renderWidgets.
    if (overlay_ != Overlay::None) {
        resetOverlay();
        repaintAll_ = true;
    }
    if (mode_ != Mode::Idle) {
        mode_ = Mode::Idle;
        active_ = -1;
        repaintAll_ = true;
    }
}

void Shell::clearHover(Canvas& c) {
    if (hover_ >= 0) {
        hover_ = -1;
        renderAll(c);
    }
}

void Shell::setFocus(int i) {
    if (focusedTerm_ >= 0 && focusedTerm_ < static_cast<int>(widgets_.size()))
        widgets_[focusedTerm_]->setFocused(false);
    focusedTerm_ = i;
    termPress_ = false;   // a press on the old terminal does not own the next release
    if (i >= 0) widgets_[i]->setFocused(true);
}

#ifdef FBTOP_SELFTEST
void Shell::selfTestResize(Canvas& c, int phase) {
    int ti = -1;
    for (int i = 0; i < static_cast<int>(widgets_.size()); ++i)
        if (widgets_[i]->wantsFocus()) { ti = i; break; }
    if (ti < 0) return;
    setFocus(ti);
    grantUnlock();  // bypass PAM for the headless test only
    leaseUser_ = "selftest";
    const auto type = [&](uint32_t sym, char ch, uint8_t mods) {
        KeyEvent k;
        k.pressed = true;
        k.keysym = sym;
        k.text[0] = ch;
        k.mods = mods;
        onKey(c, k);
    };
    switch (phase % 6) {
    case 0: {  // resize drag
        const Rect b = boxOf(*widgets_[ti]);
        onButton(c, true, b.x + b.w - 3, b.y + b.h - 3);
        const int nw = b.x + 120 + (phase * 37) % (screenW_ - b.x - 120);
        const int nh = b.y + 100 + (phase * 53) % (screenH_ - b.y - 100);
        setFocus(ti);  // onButton down may have changed focus
        grantUnlock();
        onButton(c, true, b.x + b.w - 3, b.y + b.h - 3);
        onPointerMove(c, nw, nh);
        onButton(c, false, nw, nh);
        break;
    }
    case 1:  // type: ls <Enter>
        type(XKB_KEY_l, 'l', 0);
        type(XKB_KEY_s, 's', 0);
        type(XKB_KEY_Return, 0, 0);
        break;
    case 2:  // scrollback up/down
        type(XKB_KEY_Page_Up, 0, 1);
        type(XKB_KEY_Page_Down, 0, 1);
        break;
    case 3:  // Ctrl+C
        type(XKB_KEY_c, 0x03, 2);
        break;
    case 4:  // long output to force wrap + scroll
        for (char ch : std::string("seq 1 200")) type(0, ch, 0);
        type(XKB_KEY_Return, 0, 0);
        break;
    case 5:  // exit the shell → EOF → relaunch (forkpty in a threaded process)
        type(XKB_KEY_e, 'e', 0);
        type(XKB_KEY_x, 'x', 0);
        type(XKB_KEY_i, 'i', 0);
        type(XKB_KEY_t, 't', 0);
        type(XKB_KEY_Return, 0, 0);
        break;
    }
}
#endif

bool Shell::overResizeZone(int x, int y) const {
    if (overlay_ != Overlay::None) return false;
    const int h = hit(x, y);
    if (h < 0) return false;
    const Rect b = boxOf(*widgets_[h]);
    return x >= b.x + b.w - kEdgePx || y >= b.y + b.h - kEdgePx;
}

std::vector<int> Shell::terminalFds() const {
    std::vector<int> fds;
    for (const auto& w : widgets_)
        if (const int fd = w->ptyFd(); fd >= 0) fds.push_back(fd);
    return fds;
}

bool Shell::pumpFd(Canvas& c, int fd) {
    for (auto& w : widgets_)
        if (w->ptyFd() == fd) {
            if (!w->pump()) return false;
            // Redraw only this widget (not all seven), terminal output can be
            // high-rate while a key repeats; a full-dashboard redraw per byte
            // pinned the CPU. If an overlay is up, redraw everything so it
            // stays on top.
            if (overlay_ != Overlay::None) {
                renderWidgets(c);
                return true;
            }
            DrawCtx ctx{c, text_, theme_};
            const bool locked = !unlocked();
            const auto lockIf = [&](Widget& x, Rect b) {
                if (locked && x.gated())
                    drawLock(c, b.x + b.w - 18, b.y + 5, theme_.warn);
            };
            const Rect tb = boxOf(*w);
            {
                ClipScope clip(c, tb);
                w->draw(ctx, tb);
            }
            lockIf(*w, tb);
            // Keep the stacking order: every widget drawn after this one that
            // overlaps a repainted area must be repainted on top, in draw
            // order, or terminal output would bleed over it. A repainted widget
            // widens the area: one above IT (even if clear of the terminal)
            // would otherwise be covered until the next full render.
            const std::vector<int> order = drawOrder();
            std::vector<Rect> dirty{tb};
            bool above = false;
            for (int oi : order) {
                Widget& o = *widgets_[oi];
                if (&o == w.get()) { above = true; continue; }
                if (!above) continue;
                const Rect ob = boxOf(o);
                if (std::none_of(dirty.begin(), dirty.end(),
                                 [&](const Rect& d) { return ob.intersects(d); }))
                    continue;
                o.invalidate();
                {
                    ClipScope clip(c, ob);
                    o.draw(ctx, ob);
                }
                lockIf(o, ob);
                dirty.push_back(ob);
            }
            drawWatermark(c);
            drawOverlays(c);
            return true;
        }
    return false;
}

void Shell::tick() {
#ifdef FBTOP_HAVE_LIBTSM
    TerminalWidget::reapParked();   // also when no terminal widget is left
#endif
    for (auto& w : widgets_) w->tick();
    if (unlocked_ && std::chrono::steady_clock::now() >= unlockExpiry_) relock();
}

// ------------------------------------------------------------------ render

void Shell::drawBackground(Canvas& c) const {
    c.fill({0, 0, c.width(), c.height()}, theme_.bg);
    for (int i = 0; i <= cols_; ++i)
        c.fill({std::min(colX(i), c.width() - 1), 0, 1, c.height()}, theme_.gridLine);
    for (int j = 0; j <= rows_; ++j)
        c.fill({0, std::min(rowY(j), c.height() - 1), c.width(), 1}, theme_.gridLine);
}

void Shell::drawWatermark(Canvas& c) const {
    const std::string& wm = cfg_.watermark();
    if (wm.empty()) return;
    const int m = 10;
    const int tw = text_.measure(theme_.labelPx, wm);
    const std::string& pos = cfg_.watermarkPos();
    int x = screenW_ - tw - m;                            // default right
    if (pos.find("left") != std::string::npos) x = m;
    else if (pos.find("center") != std::string::npos) x = (screenW_ - tw) / 2;
    int y = screenH_ - m;                                 // default bottom (baseline)
    if (pos.find("top") != std::string::npos) y = theme_.labelPx + m;
    text_.draw(c, x, y, theme_.labelPx, theme_.textDim, wm);
}

void Shell::renderAll(Canvas& c) {
    repaintAll_ = false;
    drawBackground(c);
    renderWidgets(c);
}

void Shell::renderWidgets(Canvas& c) {
    if (repaintAll_) {   // relock() closed a dialog: clear its pixels too
        repaintAll_ = false;
        drawBackground(c);
    }
    // These full-widget passes (load, 1 Hz tick, renderAll, overlays) repaint
    // everything, so incremental widgets (the terminal) must redraw fully here
    // to cover any overlapping widget beneath them. The high-frequency
    // terminal-output path (pumpFd) draws the terminal alone, incrementally.
    for (auto& w : widgets_) w->invalidate();
    DrawCtx ctx{c, text_, theme_};
    // Draw back-to-front by stacking order (z), so overlapping widgets layer
    // predictably and a clicked/focused widget (raised to top) sits in front.
    const std::vector<int> order = drawOrder();
    const bool locked = !unlocked();
    for (int i : order) {
        const Rect b = boxOf(*widgets_[i]);
        {
            ClipScope clip(c, b);
            widgets_[i]->draw(ctx, b);
        }
        // Lock glyph drawn with the widget (in z-order), so a widget stacked
        // above hides the lock beneath it instead of it bleeding on top.
        if (locked && widgets_[i]->gated())
            drawLock(c, b.x + b.w - 18, b.y + 5, theme_.warn);
    }
    drawWatermark(c);
    drawOverlays(c);
}

void Shell::drawOverlays(Canvas& c) {
    if (overlay_ == Overlay::None) {
        if (hover_ >= 0 && hover_ != active_) {
            const Rect b = boxOf(*widgets_[hover_]);
            c.frame(b, theme_.accent);
            // Resize affordance: corner ticks at the bottom-right grab zone.
            for (int i = 1; i <= 3; ++i) {
                const int o = i * 5;
                c.fill({b.x + b.w - o, b.y + b.h - 3, o - 2, 2}, theme_.accent);
                c.fill({b.x + b.w - 3, b.y + b.h - o, 2, o - 2}, theme_.accent);
            }
        }
        if (active_ >= 0 && mode_ != Mode::Idle) {
            const Rect b = boxOf(*widgets_[active_]);
            c.frame(b, theme_.accent);
            c.frame({b.x + 1, b.y + 1, b.w - 2, b.h - 2}, theme_.accent);
        }
        return;
    }
    switch (overlay_) {
    case Overlay::SignalMenu:
        drawDialog(c, "Signal process",
                   {target_.comm + "  (pid " + std::to_string(target_.pid) + ")",
                    unlocked() ? "unlocked" : "locked, will require password"});
        break;
    case Overlay::Unlock: {
        const std::string dots(password_.size(), '*');
        const std::string what =
            pending_ == Pending::Terminal ? "Unlock to use the terminal"
            : pending_ == Pending::Edit   ? "Unlock to edit the layout"
                : "Send " + std::string(sec::signalName(pendingSig_)) + " to " +
                      target_.comm + " (pid " + std::to_string(target_.pid) + ")";
        drawDialog(c, "Authentication required",
                   {what, "Password for " + candidateDesc() + ":  " + dots,
                    status_.empty() ? "Enter authorizes · Esc cancels" : status_});
        break;
    }
    case Overlay::Confirm:
        drawDialog(c, "Confirm",
                   {"Send " + std::string(sec::signalName(pendingSig_)) + " to",
                    target_.comm + "  (pid " + std::to_string(target_.pid) + ")?"});
        break;
    default:
        break;
    }
}

void Shell::drawDialog(Canvas& c, const std::string& title,
                       const std::vector<std::string>& lines) {
    Canvas& cv = c;
    const Theme& t = theme_;
    cv.fill(dialog_, t.panelBg);
    // Accent title bar with dark text, matching the accent border.
    const int titleH = t.labelPx + 14;
    cv.fill({dialog_.x, dialog_.y, dialog_.w, titleH}, t.accent);
    text_.draw(cv, dialog_.x + 14, dialog_.y + t.labelPx + 4, t.labelPx,
               t.bg, title);
    cv.frame(dialog_, t.accent);
    int y = dialog_.y + t.labelPx + 20 + t.rowPx;
    for (const std::string& ln : lines) {
        text_.draw(cv, dialog_.x + 14, y, t.rowPx, t.textPrimary, ln);
        y += t.rowPx + 8;
    }
    for (const Button& b : buttons_) {
        const bool danger = b.tint == t.danger;
        cv.fill(b.rect, danger ? t.danger : t.panelBorder);
        cv.frame(b.rect, t.accent);
        const int lw = text_.measure(t.rowPx, b.label);
        text_.draw(cv, b.rect.x + (b.rect.w - lw) / 2,
                   b.rect.y + (b.rect.h + t.rowPx) / 2 - 2, t.rowPx,
                   t.textPrimary, b.label);
    }
}

// ------------------------------------------------------------ overlay flow

void Shell::layoutButtons(const std::vector<std::pair<std::string, int>>& items,
                          Rect dialog, uint32_t killTint) {
    buttons_.clear();
    int totalW = 0;
    std::vector<int> widths;
    for (const auto& [label, action] : items) {
        const int w = text_.measure(theme_.rowPx, label) + 2 * kBtnPad;
        widths.push_back(w);
        totalW += w;
    }
    totalW += kBtnGap * (static_cast<int>(items.size()) - 1);
    int x = dialog.x + (dialog.w - totalW) / 2;
    const int y = dialog.y + dialog.h - kBtnH - 14;
    for (size_t i = 0; i < items.size(); ++i) {
        Button b;
        b.rect = {x, y, widths[i], kBtnH};
        b.action = items[i].second;
        b.label = items[i].first;
        b.tint = (items[i].second == SIGKILL) ? killTint : 0;
        buttons_.push_back(std::move(b));
        x += widths[i] + kBtnGap;
    }
}

void Shell::openSignalMenu(const ProcTarget& t) {
    overlay_ = Overlay::SignalMenu;
    target_ = t;
    status_.clear();
    dialog_ = {0, 0, 460, 200};
    dialog_.x = 0;  // centered below
    layoutButtons({{"SIGTERM", SIGTERM}, {"SIGHUP", SIGHUP},
                   {"SIGKILL", SIGKILL}, {"Cancel", kCancel}},
                  dialog_, theme_.danger);
}

std::vector<std::string> Shell::unlockCandidates() const {
    const std::string u = cfg_.unlockUser();
    if (!u.empty() && u != "auto") return {u};
    std::vector<std::string> cands;
    if (const char* s = getenv("SUDO_USER"); s && *s && std::strcmp(s, "root") != 0)
        cands.emplace_back(s);
    cands.emplace_back("root");
    return cands;
}

std::string Shell::candidateDesc() const {
    std::string d;
    for (size_t i = 0; i < candidates_.size(); ++i)
        d += (i ? " or " : "") + candidates_[i];
    return d;
}

// A signal was chosen: pin the target with a pidfd now, checked against the
// sampled start time, then either ask for the password (locked) or a light
// confirm (already unlocked).
void Shell::beginSignal(Canvas& c, int sig) {
    pending_ = Pending::Signal;
    pendingSig_ = sig;
    pidfd_ = sec::openPidfd(target_.pid, target_.startTime);
    if (pidfd_ < 0) {
        sec::auditSignal(target_.pid, target_.comm, sig, false,
                         unlocked() ? leaseUser_ : std::string());
        closeOverlay(c);
        return;
    }
    if (unlocked()) openConfirm();
    else openUnlock();
}

void Shell::openUnlock() {
    // A lease that lapsed since the last tick counts as relocked now, so the
    // next tick's relock() does not close the dialog the operator is typing in.
    if (unlocked_ && !unlocked()) {
        unlocked_ = false;
        logf("shell: relocked");
    }
    overlay_ = Overlay::Unlock;
    scrub(password_);
    // Reserve up front so typing never reallocates: a grown std::string leaves
    // the earlier, shorter copies of the password in freed heap, unscrubbed.
    password_.reserve(256);
    status_.clear();
    candidates_ = unlockCandidates();
    ++authGen_;   // a fresh request; supersedes any result still in flight
    dialog_ = {0, 0, 560, 210};
    layoutButtons({{"Cancel", kCancel}}, dialog_, 0);
}

void Shell::openConfirm() {
    overlay_ = Overlay::Confirm;
    dialog_ = {0, 0, 460, 200};
    layoutButtons({{"Confirm", kConfirm}, {"Cancel", kCancel}}, dialog_,
                  pendingSig_ == SIGKILL ? theme_.danger : 0);
}

void Shell::deliverPending(bool renew) {
    const bool ok = sec::sendViaPidfd(pidfd_, pendingSig_);
    sec::auditSignal(target_.pid, target_.comm, pendingSig_, ok, leaseUser_);
    sec::closePidfd(pidfd_);
    pidfd_ = -1;
    // An action refreshes a lease that is still running; it never grants one.
    // Callers check unlocked() (or have just authenticated) before delivering;
    // right after an unlock there is nothing to renew, the unlock record covers
    // the fresh lease.
    if (renew)
        renewLease("lease-refresh", std::string("after ") +
                                        sec::signalName(pendingSig_) + " to pid " +
                                        std::to_string(target_.pid));
}

void Shell::closeOverlay(Canvas& c) {
    resetOverlay();
    renderAll(c);
}

// Overlay teardown without a repaint, for callers that have no canvas.
void Shell::resetOverlay() {
    if (pidfd_ >= 0) {
        sec::closePidfd(pidfd_);
        pidfd_ = -1;
    }
    if (authInFlight_) ++authGen_;   // cancelling: drop any result still coming
    overlay_ = Overlay::None;
    pending_ = Pending::None;
    pendingTerm_ = -1;
    active_ = -1;
    mode_ = Mode::Idle;
    scrub(password_);
    buttons_.clear();
}

// Called after dialog_ dimensions are set: center it and re-place buttons.
namespace {
void center(Rect& d, int screenW, int screenH) {
    d.x = (screenW - d.w) / 2;
    d.y = (screenH - d.h) / 2;
}
} // namespace

bool Shell::dispatchOverlayClick(Canvas& c, int x, int y) {
    // Find the hit button and STOP iterating before doing anything: the handlers
    // below (beginSignal→openUnlock/openConfirm, layoutButtons, closeOverlay) all
    // rebuild buttons_, so acting mid-loop would mutate the container being
    // iterated. Capture the action by value, then act.
    int a = 0;
    bool hit = false;
    for (const Button& b : buttons_) {
        if (x >= b.rect.x && x < b.rect.x + b.rect.w && y >= b.rect.y &&
            y < b.rect.y + b.rect.h) {
            a = b.action;
            hit = true;
            break;
        }
    }
    if (!hit) return false;

    if (a == kCancel) {
        closeOverlay(c);
        return true;
    }
    if (overlay_ == Overlay::SignalMenu) {
        beginSignal(c, a);
        if (overlay_ == Overlay::None) return true;  // pidfd failed → closed
        center(dialog_, c.width(), c.height());
        // Buttons were laid out at (0,0)-based dialog; redo after centering.
        if (overlay_ == Overlay::Confirm)
            layoutButtons({{"Confirm", kConfirm}, {"Cancel", kCancel}}, dialog_,
                          pendingSig_ == SIGKILL ? theme_.danger : 0);
        else if (overlay_ == Overlay::Unlock)
            layoutButtons({{"Cancel", kCancel}}, dialog_, 0);
        renderAll(c);
        return true;
    }
    if (overlay_ == Overlay::Confirm && a == kConfirm) {
        // The lease can lapse while the dialog is up (relock() closes it, but
        // only at the next tick). Never deliver on a lapsed lease: ask for the
        // password instead, which then doubles as the confirmation.
        if (!unlocked()) {
            openUnlock();
            center(dialog_, c.width(), c.height());
            layoutButtons({{"Cancel", kCancel}}, dialog_, 0);
            renderAll(c);
            return true;
        }
        deliverPending(true);
        closeOverlay(c);
        return true;
    }
    return false;
}

// ------------------------------------------------------------- interaction

void Shell::onAuthComplete(Canvas& c) {
    uint64_t v = 0;
    const ssize_t r = read(authFd_, &v, sizeof v);
    (void)r;
    if (authThread_.joinable()) authThread_.join();
    authInFlight_ = false;
    // Discard a result whose request was cancelled (Esc) or superseded (relock,
    // VT switch-away, a newer unlock dialog): it must not grant the session or
    // deliver the pending action after the fact.
    if (authResultGen_ != authGen_) {
        if (overlay_ == Overlay::Unlock) { status_.clear(); renderAll(c); }
        return;
    }
    sec::auditUnlock(authGranted_.empty() ? candidates_.front() : authGranted_,
                     authOk_);
    if (authOk_) {
        grantUnlock();
        leaseUser_ = authGranted_;
        if (pending_ == Pending::Terminal) {
            const int wi = pendingTerm_;
            closeOverlay(c);          // resets pending_/pendingTerm_
            setFocus(wi);
            sec::auditLease("terminal-focus", leaseUser_, widgets_[wi]->file);
            renderAll(c);
        } else if (pending_ == Pending::Edit) {
            closeOverlay(c);          // unlocked; the next drag edits
        } else {
            deliverPending(false);    // password was the confirmation
            closeOverlay(c);
        }
    } else {
        status_ = "Authentication failed. Try again or Esc";
        renderAll(c);
    }
}

bool Shell::onWheel(Canvas& c, int x, int y, int dir) {
    if (overlay_ != Overlay::None || focusedTerm_ < 0) return false;
    if (!unlocked()) { relock(); renderAll(c); return true; }   // relock lapsed
    Widget& w = *widgets_[focusedTerm_];
    if (w.handleWheel(boxOf(w), theme_, x, y, dir)) {   // scrollback moved
        renderWidgets(c);
        return true;
    }
    return false;
}

bool Shell::onPointerMove(Canvas& c, int x, int y) {
    if (overlay_ != Overlay::None) return false;  // dialogs act on click only

    // A focused terminal whose guest app tracks the mouse owns pointer events
    // over its box (motion included).
    if (focusedTerm_ >= 0 && widgets_[focusedTerm_]->wantsMouse()) {
        if (!unlocked()) { relock(); renderAll(c); return true; }   // relock lapsed
        Widget& w = *widgets_[focusedTerm_];
        const Rect b = boxOf(w);
        if (hit(x, y) == focusedTerm_) {   // the terminal is what is visible here
            w.handleMouse(b, theme_, x, y, MouseBtn::Left, MouseEvt::Move);
            return false;
        }
    }

    // Editing (move/resize) mutates and persists root-owned config, so it is
    // gated: a locked/unattended console can look but not rearrange. A drag
    // attempt while locked asks for the password, so the layout is editable
    // on a dashboard with no top or terminal widget too (those used to be the
    // only ways to reach the unlock prompt).
    if (mode_ == Mode::Press &&
        (std::abs(x - pressX_) > kDragThresh || std::abs(y - pressY_) > kDragThresh)) {
        if (unlocked()) {
            mode_ = (resizeX_ || resizeY_) ? Mode::Resize : Mode::Move;
        } else {
            mode_ = Mode::Idle;
            active_ = -1;
            pending_ = Pending::Edit;
            openUnlock();
            center(dialog_, c.width(), c.height());
            layoutButtons({{"Cancel", kCancel}}, dialog_, 0);
            renderAll(c);
            return true;
        }
    }
    // A drag that outlives the lease stops where it is (relock() also cancels
    // it at the next tick; this covers the gap before that).
    if ((mode_ == Mode::Move || mode_ == Mode::Resize) && !unlocked()) {
        relock();
        renderAll(c);
        return true;
    }
    if (mode_ == Mode::Move && active_ >= 0) {
        Widget& w = *widgets_[active_];
        const int gx = std::clamp(colAt(x - grabDx_), 0, cols_ - w.grid.w);
        const int gy = std::clamp(rowAt(y - grabDy_), 0, rows_ - w.grid.h);
        if (gx != w.grid.x || gy != w.grid.y) {
            w.grid.x = gx;
            w.grid.y = gy;
            renderAll(c);
            return true;
        }
        return false;
    }
    if (mode_ == Mode::Resize && active_ >= 0) {
        Widget& w = *widgets_[active_];
        int gw = w.grid.w, gh = w.grid.h;
        if (resizeX_)
            gw = std::clamp(colAt(x) - w.grid.x, kMinW, cols_ - w.grid.x);
        if (resizeY_)
            gh = std::clamp(rowAt(y) - w.grid.y, kMinH, rows_ - w.grid.y);
        if (gw != w.grid.w || gh != w.grid.h) {
            w.grid.w = gw;
            w.grid.h = gh;
            renderAll(c);
            return true;
        }
        return false;
    }
    const int h = hit(x, y);
    if (h != hover_) {
        hover_ = h;
        renderAll(c);
        return true;
    }
    return false;
}

bool Shell::onButton(Canvas& c, bool down, int x, int y) {
    if (overlay_ != Overlay::None)
        return down ? dispatchOverlayClick(c, x, y) : false;

    // A focused terminal whose guest app tracks the mouse gets clicks over its
    // box; click outside falls through (defocus). Release always forwarded so
    // the app sees button-up even if the pointer left the box.
    if (focusedTerm_ >= 0 && widgets_[focusedTerm_]->wantsMouse()) {
        if (!unlocked()) { relock(); renderAll(c); return true; }   // relock lapsed
        Widget& w = *widgets_[focusedTerm_];
        const Rect b = boxOf(w);
        // Inside = the terminal is the widget visible at this point, not just
        // that the point is in its box: a widget raised or moved over part of
        // it must get its own clicks.
        const bool inside = hit(x, y) == focusedTerm_;
        // The release goes to the terminal only when the press did. Forwarding
        // every release swallowed the button-up of a press on another widget:
        // mode_ stayed Press, and the next pointer motion turned it into a
        // move that dragged that widget with no button held.
        if (down ? inside : termPress_) {
            termPress_ = down;
            w.handleMouse(b, theme_, x, y, MouseBtn::Left,
                          down ? MouseEvt::Press : MouseEvt::Release);
            return false;
        }
    }
    if (!down) termPress_ = false;

    if (down) {
        const int h = hit(x, y);
        if (h < 0) {
            if (focusedTerm_ >= 0) {   // click on empty space releases focus
                setFocus(-1);
                renderAll(c);
                return true;
            }
            return false;
        }
        active_ = h;
        pressX_ = x;
        pressY_ = y;
        const Rect b = boxOf(*widgets_[h]);
        resizeX_ = x >= b.x + b.w - kEdgePx;
        resizeY_ = y >= b.y + b.h - kEdgePx;
        grabDx_ = x - b.x;
        grabDy_ = y - b.y;
        mode_ = Mode::Press;
        // Raising persists stacking to config, so it too is gated: don't reorder
        // or write config from a locked console.
        if (unlocked() && widgets_[h]->z != maxZ_) {   // raise to front
            if (maxZ_ >= kMaxZ) {
                // At the ceiling: a z above it would be clamped back at the
                // next load, and two widgets sharing it lose the order just
                // set. Renumber everything 0..n-1 in the current draw order
                // and persist it, once; raising continues from there.
                const std::vector<int> order = drawOrder();
                for (int k = 0; k < static_cast<int>(order.size()); ++k) {
                    Widget& o = *widgets_[order[k]];
                    o.z = k;
                    auditLayoutSave(o, cfg_.saveWidget(o));
                }
                maxZ_ = static_cast<int>(order.size()) - 1;
            }
            widgets_[h]->z = ++maxZ_;
            const bool saved = cfg_.saveWidget(*widgets_[h]);   // persist stacking
            auditLayoutSave(*widgets_[h], saved);
            renderAll(c);
            return true;
        }
        return false;
    }
    // Button up.
    if ((mode_ == Mode::Move || mode_ == Mode::Resize) && !unlocked()) {
        relock();   // lease lapsed mid-drag: do not persist the edit
        renderAll(c);
        return true;
    }
    if (mode_ == Mode::Move || mode_ == Mode::Resize) {
        Widget& w = *widgets_[active_];
        auditLayoutSave(w, cfg_.saveWidget(w));
        w.layout(boxOf(w), text_, theme_);   // terminal recomputes cols/rows
        mode_ = Mode::Idle;
        active_ = -1;
        renderAll(c);
        return true;
    }
    if (mode_ == Mode::Press && active_ >= 0) {  // a click, not a drag
        const int wi = active_;
        Widget& w = *widgets_[wi];
        mode_ = Mode::Idle;
        active_ = -1;
        // A focusable widget (the terminal): gain keyboard focus, gated.
        if (w.wantsFocus()) {
            if (unlocked()) {
                setFocus(wi);
                renewLease("terminal-focus", w.file);
            } else {
                pending_ = Pending::Terminal;
                pendingTerm_ = wi;
                openUnlock();
                center(dialog_, c.width(), c.height());
                layoutButtons({{"Cancel", kCancel}}, dialog_, 0);
            }
            renderAll(c);
            return true;
        }
        const auto act = w.hitAction(theme_, boxOf(w), x, y);
        if (act) {
            openSignalMenu(*act);
            center(dialog_, c.width(), c.height());
            layoutButtons({{"SIGTERM", SIGTERM}, {"SIGHUP", SIGHUP},
                           {"SIGKILL", SIGKILL}, {"Cancel", kCancel}},
                          dialog_, theme_.danger);
            renderAll(c);
            return true;
        }
        if (focusedTerm_ >= 0) {   // click on a non-actionable widget releases
            setFocus(-1);
            renderAll(c);
            return true;
        }
    }
    return false;
}

bool Shell::onKey(Canvas& c, const KeyEvent& ke) {
    // A focused terminal captures the keyboard (F12 releases it).
    if (overlay_ == Overlay::None && focusedTerm_ >= 0) {
        if (!ke.pressed) return false;
        // The relock timer is enforced by tick(); a keystroke can arrive in the
        // gap after expiry but before the next tick. Never feed the root PTY once
        // the unlock has lapsed, relock and drop focus instead.
        if (!unlocked()) { relock(); renderAll(c); return true; }
        if (ke.keysym == XKB_KEY_F12) {
            setFocus(-1);
            renderAll(c);
            return true;
        }
        if (widgets_[focusedTerm_]->feedKey(ke)) {  // scrollback → redraw now
            renderWidgets(c);
            return true;
        }
        return false;   // typed echo arrives via pumpFd
    }
    if (!ke.pressed || overlay_ == Overlay::None) return false;
    if (ke.keysym == XKB_KEY_Escape) {
        closeOverlay(c);
        return true;
    }
    if (overlay_ != Overlay::Unlock) return false;

    if (ke.keysym == XKB_KEY_BackSpace) {
        // Drop the whole last character (a UTF-8 sequence, not one byte), and
        // zero it first: pop_back leaves the byte in the buffer.
        while (!password_.empty()) {
            const auto b = static_cast<unsigned char>(password_.back());
            password_.back() = '\0';
            password_.pop_back();
            if ((b & 0xC0) != 0x80) break;   // stop after the lead byte
        }
    } else if (ke.keysym == XKB_KEY_Return || ke.keysym == XKB_KEY_KP_Enter) {
        if (authInFlight_) return true;   // already checking; ignore
        // Never submit an empty password: with pam_unix's nullok, which many
        // stacks enable, an unlock account that has no password would open
        // the gate on a bare Enter.
        if (password_.empty()) {
            status_ = "Type the password first, or Esc";
            renderAll(c);
            return true;
        }
        // Verify the password against each candidate on a background thread so
        // the ~100ms PAM hash doesn't freeze the render loop. The main loop
        // wakes on authFd_ and calls onAuthComplete.
        status_ = "Authenticating...";
        authInFlight_ = true;
        const uint64_t gen = authGen_;                       // this request's gen
        const std::vector<std::string> cands = candidates_;  // snapshot by value:
        // the worker must NOT read candidates_, a later openUnlock reassigns it
        // and would free the buffer out from under the thread (use-after-free).
        // The plaintext goes to the worker in a heap buffer that is moved, never
        // copied, and the dialog's buffer is scrubbed right after. Reserving
        // keeps it off the small-string buffer: a short password would live
        // inside the string object itself, and each move of the closure on its
        // way into std::thread would copy the bytes and leave the source unwiped.
        std::string heapPw;
        heapPw.reserve(password_.capacity());
        heapPw = password_;
        // std::thread throws when the kernel refuses a new thread (the task
        // limit of fbtop's cgroup, which plugins and terminal jobs share). With
        // no handler that aborted the root daemon; report it as a failed
        // attempt instead.
        try {
        authThread_ = std::thread([this, pw = Secret(std::move(heapPw)), cands, gen]() mutable {
            std::string granted;
            for (const std::string& u : cands)
                if (sec::pamAuthenticate(u, pw.s)) {
                    granted = u;
                    break;
                }
            authGranted_ = granted;
            authOk_ = !granted.empty();
            authResultGen_ = gen;
            scrub(pw.s);   // wipe the plaintext now; ~Secret covers every other exit
            const uint64_t one = 1;
            const ssize_t r = write(authFd_, &one, sizeof one);
            (void)r;
        });
        } catch (const std::system_error& e) {
            logf("unlock: cannot start the PAM check: %s", e.what());
            authInFlight_ = false;
            status_ = "Cannot check the password now. Try again or Esc";
        }
        scrub(password_);
        password_.reserve(256);
    } else if (static_cast<unsigned char>(ke.text[0]) >= 0x20 &&
               static_cast<unsigned char>(ke.text[0]) != 0x7f) {
        // Unsigned compare: char is signed on x86, so every UTF-8 lead byte
        // (>= 0x80) used to fail ">= 0x20" and a password like "contraseña"
        // could never be typed.
        if (password_.size() + std::strlen(ke.text) < password_.capacity())
            password_ += ke.text;
    }
    renderAll(c);
    return true;
}
