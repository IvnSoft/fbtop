#include "widgets/Terminal.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

extern char** environ;

#include <libtsm.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "util/Log.h"

namespace {

// Per-draw context handed to the libtsm cell callback.
struct CellCtx {
    Canvas* canvas;
    Text* text;
    int ox, oy;      // pixel origin of cell (0,0)
    int cellW, cellH;
    int fontPx;
    bool full;               // repaint every cell
    uint64_t compareAge;     // cells with age <= this are unchanged
    int curX, curY, prevX, prevY;
    bool focused;
    uint32_t accent;
};

uint32_t rgb(uint8_t r, uint8_t g, uint8_t b) {
    return 0xFF000000u | (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) | b;
}

int cellCb(tsm_screen*, uint64_t /*id*/, const uint32_t* ch, size_t len,
           unsigned int width, unsigned int posx, unsigned int posy,
           const tsm_screen_attr* attr, tsm_age_t age, void* data) {
    auto* d = static_cast<CellCtx*>(data);
    const int px = static_cast<int>(posx), py = static_cast<int>(posy);
    const bool isCur = px == d->curX && py == d->curY;
    const bool isPrev = px == d->prevX && py == d->prevY;
    // libtsm doesn't bump a cell's age when only the cursor moves, so force the
    // old and new cursor cells even when their content is unchanged.
    const bool unchanged = !d->full && age != 0 && age <= d->compareAge;
    if (unchanged && !isCur && !isPrev) return 0;   // cheap skip

    const int x = d->ox + px * d->cellW;
    const int y = d->oy + py * d->cellH;
    uint32_t fg = rgb(attr->fr, attr->fg, attr->fb);
    uint32_t bg = rgb(attr->br, attr->bg, attr->bb);
    if (attr->inverse) std::swap(fg, bg);
    const int w = static_cast<int>(d->cellW * (width ? width : 1));
    d->canvas->fill({x, y, w, d->cellH}, bg);
    if (len > 0 && ch[0] >= 0x20)
        d->text->drawCp(*d->canvas, x, y + d->fontPx, d->fontPx, fg, ch[0]);
    if (isCur && d->focused)
        d->canvas->fill({x, y + d->cellH - 2, d->cellW, 2}, d->accent);
    return 0;
}

// libtsm mouse-mode change: store the requested tracking mode on the widget.
void mouseTrampoline(tsm_vte*, tsm_mouse_track_mode mode, bool pixels, void* data) {
    static_cast<TerminalWidget*>(data)->onMouseMode(static_cast<int>(mode), pixels);
}

// First UTF-8 codepoint of s (0 if empty/invalid).
uint32_t firstCp(const char* s) {
    const auto b0 = static_cast<unsigned char>(s[0]);
    if (b0 == 0) return 0;
    if (b0 < 0x80) return b0;
    const auto c = [&](int k) { return static_cast<unsigned char>(s[k]) & 0x3F; };
    if ((b0 >> 5) == 0x6 && s[1]) return ((b0 & 0x1F) << 6) | c(1);
    if ((b0 >> 4) == 0xE && s[1] && s[2]) return ((b0 & 0x0F) << 12) | (c(1) << 6) | c(2);
    if ((b0 >> 3) == 0x1E && s[1] && s[2] && s[3])
        return ((b0 & 0x07) << 18) | (c(1) << 12) | (c(2) << 6) | c(3);
    return 0xFFFD;
}

// True when pid is a live (not zombie) member of session sid. forkpty makes
// the shell a session leader and an interactive shell gives each job its own
// process group, so the session, not the shell's group, is what holds
// everything the terminal started. A session id stays pinned to its leader's
// pid while any member is left, so sid cannot name an unrelated session as long
// as the shell has not been reaped, and re-checking this before every signal
// keeps a pid that exited and was reused from being hit. Zombies count as gone:
// they cannot be signalled away and would keep the caller waiting.
bool inSession(pid_t pid, pid_t sid) {
    char path[64], buf[512];
    std::snprintf(path, sizeof path, "/proc/%d/stat", static_cast<int>(pid));
    FILE* f = std::fopen(path, "re");
    if (!f) return false;   // already gone
    const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
    std::fclose(f);
    buf[n] = '\0';
    // comm is parenthesized and may contain anything: parse after the LAST
    // ')'. Fields there: state(3) ppid(4) pgrp(5) session(6).
    const char* close = std::strrchr(buf, ')');
    if (!close || close + 2 >= buf + n) return false;
    char state = 0;
    int session = 0;
    if (std::sscanf(close + 2, "%c %*d %*d %d", &state, &session) != 2)
        return false;
    return session == sid && state != 'Z' && state != 'X';
}

// Walk all of /proc once for the live members of session sid. This reads every
// process on the host, which is thousands on a busy node, so teardown does it
// as rarely as it can and follows up on the pids it found instead. pid 1 and
// fbtop itself are never in that session but must never be hit by a misparsed
// line either.
std::vector<pid_t> sessionMembers(pid_t sid) {
    std::vector<pid_t> out;
    DIR* d = opendir("/proc");
    if (!d) return out;
    const pid_t self = getpid();
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        const pid_t pid = static_cast<pid_t>(std::atoi(e->d_name));
        if (pid <= 1 || pid == self) continue;
        if (inSession(pid, sid)) out.push_back(pid);
    }
    closedir(d);
    return out;
}

// Older glibc (el9) has no wrappers for these, so use raw syscalls.
int pidfdOpen(pid_t pid) { return static_cast<int>(syscall(SYS_pidfd_open, pid, 0u)); }
int pidfdSend(int fd, int sig) {
    return static_cast<int>(syscall(SYS_pidfd_send_signal, fd, sig, nullptr, 0u));
}

// Send sig to the pids still in session sid, drop the ones that are not, and
// return how many are left. sig 0 just counts. The pidfd is opened BEFORE the
// session check and the signal goes through it: a member that exits and is
// reaped by its own parent between the check and a kill(pid) could have its pid
// reused by an unrelated process, and kill() would hit that one as root. A pidfd
// keeps naming the process it was opened on, so the check and the signal are
// about the same process.
size_t signalMembers(std::vector<pid_t>& pids, pid_t sid, int sig) {
    pids.erase(std::remove_if(pids.begin(), pids.end(),
                              [&](pid_t p) {
                                  const int fd = pidfdOpen(p);
                                  if (fd < 0) {
                                      if (errno == ESRCH) return true;   // gone
                                      // No pidfd for a live process (ENOMEM, a
                                      // seccomp filter): signal by pid as before
                                      // rather than drop it unsignalled, which
                                      // made the sweep below loop forever.
                                      return !inSession(p, sid) || kill(p, sig) != 0;
                                  }
                                  const bool keep = inSession(p, sid) &&
                                                    pidfdSend(fd, sig) == 0;
                                  close(fd);
                                  return !keep;
                              }),
               pids.end());
    return pids.size();
}

// Shells that were SIGKILLed but did not die within the grace (blocked in
// uninterruptible I/O, e.g. a cwd on a dead NFS server). Waiting for one would
// freeze the event loop, so it is parked here and reaped with WNOHANG from any
// terminal's tick. Process-wide because the widget that forked it may be
// destroyed by a reload by then. Main thread only. Only pids this file forked
// are ever waited for: a blanket waitpid(-1) would steal PAM's and the exec
// plugins' children.
std::vector<pid_t>& parkedShells() {
    static auto* v = new std::vector<pid_t>;
    return *v;
}

void reapParkedShells() {
    std::erase_if(parkedShells(), [](pid_t pid) {
        int status = 0;
        pid_t r;
        do r = waitpid(pid, &status, WNOHANG); while (r < 0 && errno == EINTR);
        if (r == 0) return false;   // still stuck
        if (r == pid) logf("terminal: stuck shell %d finally exited", static_cast<int>(pid));
        return true;                // reaped, or no longer ours (ECHILD)
    });
}

} // namespace

void TerminalWidget::configure(const TomlLite& t) {
    shell_ = t.getString("terminal", "shell", "/bin/bash");
    command_ = t.getString("terminal", "command", "");
    // Clamp resource-affecting values: a negative scrollback would narrow to a
    // huge unsigned max in libtsm and try an enormous allocation.
    fontPx_ = t.getIntIn("terminal", "font_px", 14, 6, 128);
    scrollback_ = t.getIntIn("terminal", "scrollback", 2000, 0, 100000);
    hint_ = t.getString("terminal", "hint", "true") != "false";
}

void TerminalWidget::createTsm() {
    if (screen_) return;
    if (tsm_screen_new(&screen_, nullptr, nullptr) < 0) {
        logf("terminal: tsm_screen_new failed");
        return;
    }
    tsm_screen_set_max_sb(screen_, static_cast<unsigned>(scrollback_));
    if (tsm_vte_new(&vte_, screen_, &TerminalWidget::writeCb, this, nullptr,
                    nullptr) < 0) {
        // Roll back the screen so the widget reports "no terminal" cleanly. If we
        // left screen_ set with vte_ null, layout() would still launch a PTY that
        // pump() can never drain (it early-returns on !vte_), and the readable/HUP
        // master would spin the event loop.
        logf("terminal: tsm_vte_new failed, terminal disabled");
        tsm_screen_unref(screen_);
        screen_ = nullptr;
        return;
    }
    tsm_vte_set_mouse_cb(vte_, mouseTrampoline, this);
}

void TerminalWidget::launchPty() {
    winsize ws{};
    ws.ws_col = static_cast<unsigned short>(cols_);
    ws.ws_row = static_cast<unsigned short>(rows_);
    // Build the child environment HERE, in the parent: setenv() in a child forked
    // from a multithreaded process is not async-signal-safe and can deadlock on
    // the allocator lock. Copy the current env, overriding TERM, then execle.
    std::vector<char*> envp;
    for (char** e = environ; e && *e; ++e)
        if (std::strncmp(*e, "TERM=", 5) != 0) envp.push_back(*e);
    char termVar[] = "TERM=xterm-256color";
    envp.push_back(termVar);
    envp.push_back(nullptr);
    child_ = forkpty(&ptyFd_, nullptr, nullptr, &ws);
    if (child_ < 0) {
        // forkpty fails under exactly the pressure a respawning shell or a
        // fork-heavy plugin creates (pid limits, ENOMEM, no free ptys). Nothing
        // else would ever relaunch a widget with no fd, so retry it on the same
        // backoff as a shell that died at once.
        logf("terminal: forkpty failed: %s", std::strerror(errno));
        ptyFd_ = -1;
        scheduleRespawn("forkpty failed");
        return;
    }
    if (child_ == 0) {
        // fbtop blocks TERM/INT/HUP/USR1/USR2 process-wide for its signalfd, and
        // a blocked mask survives exec: the shell and everything it ran ignored
        // Ctrl+C and kill. Unblock before exec.
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);
        if (!command_.empty())
            execle("/bin/sh", "sh", "-c", command_.c_str(),
                   static_cast<char*>(nullptr), envp.data());
        else
            execle(shell_.c_str(), shell_.c_str(),
                   static_cast<char*>(nullptr), envp.data());
        _exit(127);
    }
    spawnedAt_ = std::chrono::steady_clock::now();
    fcntl(ptyFd_, F_SETFL, O_NONBLOCK);
    // Close-on-exec on the master: forkpty does not set it, so without this the
    // PTY master leaks into exec-plugin children and into sibling terminals'
    // shells across later forks, a dropped-privilege plugin could then read and
    // write this root shell's terminal.
    fcntl(ptyFd_, F_SETFD, FD_CLOEXEC);
    // Name the shell, never the configured command: it can carry a secret, and
    // the journal is readable by more people than the 0600 widget file.
    logf("terminal: %s pid %d (%dx%d)",
         command_.empty() ? shell_.c_str() : "[terminal].command", child_, cols_, rows_);
}

void TerminalWidget::layout(Rect px, Text& text, const Theme& theme) {
    fontPx_ = fontPx_ > 0 ? fontPx_ : 14;
    cellW_ = std::max(1, text.measure(fontPx_, "M"));
    cellH_ = fontPx_ + 3;
    const int pad = 6;
    const int header = theme.labelPx + 10;
    const int cols = std::max(1, (px.w - 2 * pad) / cellW_);
    const int rows = std::max(1, (px.h - header - pad) / cellH_);
    if (!screen_) {
        cols_ = cols;
        rows_ = rows;
        createTsm();
        if (screen_) {
            tsm_screen_resize(screen_, cols_, rows_);
            launchPty();
        }
        return;
    }
    if (cols != cols_ || rows != rows_) {
        cols_ = cols;
        rows_ = rows;
        needFull_ = true;   // reflow → repaint whole grid next draw
        tsm_screen_resize(screen_, cols_, rows_);
        if (ptyFd_ >= 0) {
            winsize ws{};
            ws.ws_col = static_cast<unsigned short>(cols_);
            ws.ws_row = static_cast<unsigned short>(rows_);
            ioctl(ptyFd_, TIOCSWINSZ, &ws);   // kernel sends SIGWINCH to the shell
        }
    }
}

void TerminalWidget::restartAfterExit() {
    teardownChild();
    const auto now = std::chrono::steady_clock::now();
    if (now - spawnedAt_ < std::chrono::seconds(2)) {
        // Died right away (bad shell path, a one-shot command): back off.
        scheduleRespawn("exited within 2 s of starting");
    } else {
        backoff_ = std::chrono::milliseconds(0);
        launchPty();
    }
    needFull_ = true;
}

bool TerminalWidget::pump() {
    if (ptyFd_ < 0 || !vte_) return false;
    // Bounded per call. A producer that writes faster than libtsm parses (`yes`,
    // `cat` of a large log) keeps the master readable, and an unbounded loop
    // never got back to the event loop: no input, no repaint, no relock tick,
    // no SIGTERM, no VT-switch acknowledgement. epoll is level-triggered, so
    // whatever is left wakes the loop again right after the other ready fds.
    constexpr size_t kMaxBytes = 256 * 1024;
    constexpr auto kMaxTime = std::chrono::milliseconds(8);
    const auto start = std::chrono::steady_clock::now();
    size_t total = 0;
    char buf[4096];
    bool any = false;
    for (;;) {
        const ssize_t n = read(ptyFd_, buf, sizeof buf);
        if (n > 0) {
            inPump_ = true;
            tsm_vte_input(vte_, buf, static_cast<size_t>(n));
            inPump_ = false;
            any = true;
            total += static_cast<size_t>(n);
            if (total >= kMaxBytes ||
                std::chrono::steady_clock::now() - start >= kMaxTime)
                break;
        } else if (n == 0 || (n < 0 && errno == EIO)) {
            // Shell exited: reap it and relaunch so the widget stays alive.
            // On Linux a master-PTY read after the child's last slave fd closes
            // returns -1/EIO, NOT 0, so EIO is the usual "shell exited" signal
            // here. Treating only n==0 as EOF left the dead fd readable (EPOLLHUP)
            // and spun the event loop at 100% CPU while never respawning.
            restartAfterExit();
            return true;    // fd changed → the caller re-syncs epoll
        } else {
            break;          // EAGAIN / EINTR: done for now
        }
    }
    return any;
}

bool TerminalWidget::feedKey(const KeyEvent& ke) {
    if (!vte_ || !ke.pressed) return false;
    // Scrollback: Shift+PageUp/PageDown move the view; a redraw is needed now
    // (no pty output follows).
    if (ke.mods & 1) {
        const unsigned step = static_cast<unsigned>(rows_ > 1 ? rows_ - 1 : 1);
        if (ke.keysym == XKB_KEY_Page_Up) {
            tsm_screen_sb_up(screen_, step);
            return true;
        }
        if (ke.keysym == XKB_KEY_Page_Down) {
            tsm_screen_sb_down(screen_, step);
            return true;
        }
    }
    // xkb already resolves the codepoint (e.g. Ctrl+C → 0x03), so when there
    // is text, pass it as the unicode and drop shift/ctrl from the mods (they
    // are baked into the codepoint); keep alt/logo for meta prefixes. Keys
    // with no text (arrows, F-keys, Ctrl+arrow) go by keysym + full mods.
    unsigned int m = 0;
    if (ke.mods & 4) m |= TSM_ALT_MASK;
    if (ke.mods & 8) m |= TSM_LOGO_MASK;
    const uint32_t cp = firstCp(ke.text);
    uint32_t uni;
    if (cp) {
        uni = cp;
    } else {
        if (ke.mods & 1) m |= TSM_SHIFT_MASK;
        if (ke.mods & 2) m |= TSM_CONTROL_MASK;
        uni = TSM_VTE_INVALID;
    }
    tsm_vte_handle_keyboard(vte_, ke.keysym, 0, m, uni);
    return false;   // echo arrives via pump()
}

void TerminalWidget::draw(DrawCtx ctx, Rect px) const {
    Canvas& c = ctx.canvas;
    const Theme& t = ctx.theme;
    const int pad = 6;
    const int header = t.labelPx + 10;
    // Chrome (bg fill, frame, title) only on a full redraw; incremental frames
    // leave it untouched and let cellCb repaint just the changed/cursor cells.
    if (needFull_) {
        c.fill(px, 0xFF000000u);
        c.frame(px, focused_ ? t.accent : t.panelBorder);
        std::string hdr = titleOr("TERMINAL");
        if (focused_) hdr += "  (F12 to release)";
        else if (hint_) hdr += "  (click to focus)";
        ctx.text.draw(c, px.x + 8, px.y + t.labelPx + 2, t.labelPx, t.textDim, hdr);
    }
    if (!screen_) return;

    const unsigned cx = tsm_screen_get_cursor_x(screen_);
    const unsigned cy = tsm_screen_get_cursor_y(screen_);
    CellCtx cc{&c, &ctx.text, px.x + pad, px.y + header, cellW_, cellH_, fontPx_,
               needFull_, lastAge_, static_cast<int>(cx), static_cast<int>(cy),
               prevCurX_, prevCurY_, focused_, t.accent};
    lastAge_ = tsm_screen_draw(screen_, cellCb, &cc);
    prevCurX_ = static_cast<int>(cx);
    prevCurY_ = static_cast<int>(cy);
    needFull_ = false;
}

namespace {
// Map the widget pixel (x,y) to a terminal cell (clamped). Returns false if
// outside the cell area (above the header / left of the pad).
bool toCell(Rect box, const Theme& t, int cellW, int cellH, int cols, int rows,
            int x, int y, unsigned& cx, unsigned& cy, int& lx, int& ly) {
    const int pad = 6, header = t.labelPx + 10;
    lx = x - (box.x + pad);
    ly = y - (box.y + header);
    if (lx < 0 || ly < 0) return false;
    cx = std::min(cols - 1, lx / cellW);
    cy = std::min(rows - 1, ly / cellH);
    return true;
}
} // namespace

void TerminalWidget::handleMouse(Rect box, const Theme& t, int x, int y,
                                 MouseBtn b, MouseEvt e) {
    if (!vte_ || trackMode_ == 0) return;
    unsigned cx = 0, cy = 0;
    int lx = 0, ly = 0;
    if (!toCell(box, t, cellW_, cellH_, cols_, rows_, x, y, cx, cy, lx, ly))
        return;
    const unsigned button = b == MouseBtn::Right    ? TSM_MOUSE_BUTTON_RIGHT
                            : b == MouseBtn::Middle ? TSM_MOUSE_BUTTON_MIDDLE
                                                    : TSM_MOUSE_BUTTON_LEFT;
    const unsigned event = e == MouseEvt::Press     ? TSM_MOUSE_EVENT_PRESSED
                           : e == MouseEvt::Release ? TSM_MOUSE_EVENT_RELEASED
                                                    : TSM_MOUSE_EVENT_MOVED;
    tsm_vte_handle_mouse(vte_, cx, cy, static_cast<unsigned>(lx),
                         static_cast<unsigned>(ly), button, event, 0);
}

bool TerminalWidget::handleWheel(Rect box, const Theme& t, int x, int y, int dir) {
    if (!vte_ || !screen_) return false;
    if (trackMode_ != 0) {   // guest app wants the wheel → send as a wheel button
        unsigned cx = 0, cy = 0;
        int lx = 0, ly = 0;
        if (!toCell(box, t, cellW_, cellH_, cols_, rows_, x, y, cx, cy, lx, ly))
            return false;
        const unsigned button = dir > 0 ? TSM_MOUSE_BUTTON_WHEEL_UP
                                        : TSM_MOUSE_BUTTON_WHEEL_DOWN;
        tsm_vte_handle_mouse(vte_, cx, cy, static_cast<unsigned>(lx),
                             static_cast<unsigned>(ly), button,
                             TSM_MOUSE_EVENT_PRESSED, 0);
        return false;   // echo via pump()
    }
    // Otherwise scroll our own scrollback, 3 lines per notch like most
    // terminals. Half a screen per notch was far too coarse: a quick roll on a
    // high-resolution wheel delivers dozens of notches in a fraction of a
    // second, which jumped through the whole scrollback and back, so it looked
    // as if nothing scrolled. Shift+PageUp/PageDown keep the page steps.
    const unsigned step = 3;
    if (dir > 0) tsm_screen_sb_up(screen_, step);
    else tsm_screen_sb_down(screen_, step);
    return true;
}

void TerminalWidget::writeCb(tsm_vte* /*vte*/, const char* u8, size_t len,
                             void* data) {
    auto* self = static_cast<TerminalWidget*>(data);
    if (self->ptyFd_ < 0) return;
    // Write all of it: a short write would silently drop keystrokes/escape
    // bytes, which under PTY backpressure could truncate a typed command. Retry
    // on EINTR and on EAGAIN (bounded poll) rather than blocking the render loop
    // indefinitely.
    size_t off = 0;
    while (off < len) {
        const ssize_t w = write(self->ptyFd_, u8 + off, len - off);
        if (w > 0) {
            off += static_cast<size_t>(w);
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // Inside pump() these are libtsm's replies to the guest's own
            // queries (cursor position, device attributes). A guest that
            // prints queries without reading the answers fills its input
            // queue, and waiting here for each reply, inside one
            // tsm_vte_input call, held the event loop for seconds despite
            // pump()'s budget. Such a guest has no use for the replies: drop.
            if (self->inPump_) break;
            pollfd p{self->ptyFd_, POLLOUT, 0};
            if (poll(&p, 1, 100) <= 0) break;   // give up rather than stall
        } else {
            break;                              // real error / teardown
        }
    }
}

void TerminalWidget::reapParked() { reapParkedShells(); }

void TerminalWidget::tick() {
    // The master reports EIO only once every slave fd is closed. A background
    // job started from the shell keeps the slave open after the shell exits, so
    // pump() alone never saw the exit: the shell sat as a zombie, the job kept
    // running as root with nothing sweeping the session, and focused keystrokes
    // went to that job. Ask the kernel directly. WNOWAIT leaves the zombie in
    // place, so the session id stays pinned to it for teardownChild's sweep.
    if (child_ > 0) {
        siginfo_t si{};
        if (waitid(P_PID, static_cast<id_t>(child_), &si,
                   WEXITED | WNOHANG | WNOWAIT) == 0 &&
            si.si_pid == child_) {
            logf("terminal: shell %d exited, ending its session", child_);
            restartAfterExit();
            return;
        }
    }
    if (respawnPending_ && std::chrono::steady_clock::now() >= respawnAt_) {
        respawnPending_ = false;
        launchPty();      // the caller re-syncs epoll after every tick
        needFull_ = true;
    }
}

void TerminalWidget::scheduleRespawn(const char* why) {
    backoff_ = std::min<std::chrono::milliseconds>(
        std::chrono::seconds(30),
        backoff_.count() ? backoff_ * 2 : std::chrono::milliseconds(1000));
    respawnAt_ = std::chrono::steady_clock::now() + backoff_;
    respawnPending_ = true;
    logf("terminal: %s, retrying in %lld ms", why,
         static_cast<long long>(backoff_.count()));
}

void TerminalWidget::teardownChild() {
    if (ptyFd_ >= 0) {
        close(ptyFd_);
        ptyFd_ = -1;
    }
    if (child_ > 0) {
        // End the whole session, not just the shell. Killing the shell alone
        // left its background jobs, and any foreground job ignoring SIGHUP,
        // running as root and detached once a reload rebuilt the terminal: the
        // shell died by SIGKILL before it could pass the hangup on. So hang up
        // the session first, as a real terminal hangup would (SIGCONT so stopped
        // jobs see it), give it a short grace to exit cleanly, then SIGKILL
        // whatever is left, including a child forked mid-teardown. Both waits
        // are bounded because this runs on the event loop. A job that called
        // setsid() has left the session and is not ours to find.
        using namespace std::chrono_literals;
        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        std::vector<pid_t> members = sessionMembers(child_);
        if (!members.empty()) {
            signalMembers(members, child_, SIGHUP);
            signalMembers(members, child_, SIGCONT);
            while (signalMembers(members, child_, 0) > 0 &&
                   Clock::now() - start < 100ms)
                std::this_thread::sleep_for(10ms);
            // Kill the known pids until they are gone, then one fresh /proc
            // walk for anything forked meanwhile; repeat only if it found
            // some. The limit is wall clock from the start of teardown rather
            // than a pass count, because a /proc walk costs more the more
            // processes the host runs. Past it the SIGKILLs are already
            // pending (a job stuck in D state dies when it wakes), so stop
            // waiting rather than stall the event loop.
            for (;;) {
                while (signalMembers(members, child_, SIGKILL) > 0) {
                    if (Clock::now() - start >= 250ms) break;
                    std::this_thread::sleep_for(5ms);
                }
                if (!members.empty()) break;   // out of time
                if (Clock::now() - start >= 250ms) break;
                members = sessionMembers(child_);
                if (members.empty()) break;
            }
        }
        // Fall back to the child pid if the group is already gone, and retry the
        // reap across EINTR, otherwise an interrupted waitpid leaves a zombie
        // until process exit, or a missed kill turns teardown into a hang.
        if (killpg(child_, SIGKILL) != 0 && errno == ESRCH) kill(child_, SIGKILL);
        // Reap without blocking. A shell in uninterruptible I/O does not die
        // until that I/O returns, which may be never, and a blocking waitpid
        // here froze the whole dashboard. Give it a short grace, then park it
        // for a later tick to collect.
        int status = 0;
        const auto reapBy = Clock::now() + 200ms;
        for (;;) {
            const pid_t r = waitpid(child_, &status, WNOHANG);
            if (r == child_) break;                         // reaped
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) break;                               // ECHILD: not ours
            if (Clock::now() >= reapBy) {
                logf("terminal: shell %d did not exit after SIGKILL (blocked in "
                     "the kernel?), reaping it later", child_);
                parkedShells().push_back(child_);
                break;
            }
            std::this_thread::sleep_for(5ms);
        }
        child_ = -1;
    }
}

TerminalWidget::~TerminalWidget() {
    teardownChild();
    if (vte_) tsm_vte_unref(vte_);
    if (screen_) tsm_screen_unref(screen_);
}
