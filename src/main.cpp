// fbtop: DRM output + VT lifecycle + libinput + damage-tracked software
// rendering. Widgets are config-declared instances on a cell grid; left-drag
// moves them (grid-snapped), edge-drag resizes, release persists to the
// widget's TOML file. No key quits it; stop it with SIGTERM.
//
// Run as root on a text-mode box:
//   fbtop [--card /dev/dri/card0] [--vt 8] [--seconds N] [--font /path.ttf]
//         [--config /etc/fbtop]

#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <clocale>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>

#include "config/Config.h"
#include "display/DrmOutput.h"
#include "display/Vt.h"
#include "input/Input.h"
#include "render/Canvas.h"
#include "render/Text.h"
#include "ui/Shell.h"
#include "ui/Theme.h"
#include <xkbcommon/xkbcommon-keysyms.h>

#include "util/Log.h"

namespace {

constexpr uint32_t KEY_F2_CODE = 60;

// Console number for an F-key's evdev code (F1-F10 = 59-68, F11 = 87,
// F12 = 88), or 0. With the tty keyboard in K_OFF the kernel no longer handles
// Ctrl+Alt+Fn, so fbtop does.
int fkeyVt(uint32_t code) {
    if (code >= 59 && code <= 68) return static_cast<int>(code) - 58;
    if (code == 87) return 11;
    if (code == 88) return 12;
    return 0;
}
constexpr int kConsoleVt = 2;   // F2 target; config knob later
constexpr int kRepeatDelayMs = 250;   // hold-to-repeat initial delay
constexpr int kRepeatRateMs = 33;     // ~30 chars/sec thereafter

// Modifiers and locks must not auto-repeat.
bool isModifierSym(uint32_t ks) {
    switch (ks) {
    case XKB_KEY_Shift_L: case XKB_KEY_Shift_R:
    case XKB_KEY_Control_L: case XKB_KEY_Control_R:
    case XKB_KEY_Alt_L: case XKB_KEY_Alt_R:
    case XKB_KEY_Super_L: case XKB_KEY_Super_R:
    case XKB_KEY_Caps_Lock: case XKB_KEY_Num_Lock:
    case XKB_KEY_ISO_Level3_Shift:
        return true;
    default:
        return false;
    }
}

void armTimer(int fd, int ms) {
    itimerspec its{};
    its.it_value.tv_sec = ms / 1000;
    its.it_value.tv_nsec = static_cast<long>(ms % 1000) * 1000000L;
    timerfd_settime(fd, 0, &its, nullptr);
}

const char* kFontCandidates[] = {
    "/usr/share/fonts/dejavu-sans-mono-fonts/DejaVuSansMono.ttf",  // Fedora
    "/usr/share/fonts/dejavu/DejaVuSansMono.ttf",                  // Rocky/RHEL
    "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",         // Debian/Ubuntu
    "/usr/share/fonts/TTF/DejaVuSansMono.ttf",                     // Arch
    "/usr/share/fonts/liberation-mono/LiberationMono-Regular.ttf", // Fedora
    "/usr/share/fonts/liberation/LiberationMono-Regular.ttf",      // RHEL
    "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf", // Debian/Ubuntu
    "/usr/share/fonts/TTF/LiberationMono-Regular.ttf",             // Arch
};

std::string findFont(const std::string& override) {
    if (!override.empty()) return override;
    for (const char* p : kFontCandidates)
        if (access(p, R_OK) == 0) return p;
    return {};
}

bool addEpoll(int ep, int fd) {
    epoll_event e{};
    e.events = EPOLLIN;
    e.data.fd = fd;
    return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) == 0;
}

} // namespace

int main(int argc, char** argv) {
    std::string card = "/dev/dri/card0", fontOverride, configDir = "/etc/fbtop";
    int vtNum = 8, seconds = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--card" && i + 1 < argc) card = argv[++i];
        else if (a == "--vt" && i + 1 < argc) {
            // Strict: atoi turned "tty9" or "" into 0, which opened /dev/tty0,
            // whatever console is in front. The one-fbtop-per-console lock was
            // then taken on tty0, and the failure path reset that console's
            // VT mode under whoever owned it (the running service, a desktop).
            const char* v = argv[++i];
            char* end = nullptr;
            errno = 0;
            const long n = std::strtol(v, &end, 10);
            if (errno != 0 || end == v || *end != '\0' || n < 1 || n > 63) {
                logf("--vt wants a console number from 1 to 63, got '%s'", v);
                return 2;
            }
            vtNum = static_cast<int>(n);
        }
        else if (a == "--seconds" && i + 1 < argc) seconds = std::atoi(argv[++i]);
        else if (a == "--font" && i + 1 < argc) fontOverride = argv[++i];
        else if (a == "--config" && i + 1 < argc) configDir = argv[++i];
    }
    logf("fbtop starting: card=%s vt=%d config=%s", card.c_str(), vtNum, configDir.c_str());

    // Pin numeric parsing to the C locale: fbtop parses /proc, sensor and exec
    // values with strtod/atof/sscanf, and a PAM module that calls
    // setlocale(LC_ALL, "") could otherwise shift LC_NUMERIC process-wide and
    // make "1.5" parse as 1 in a comma-decimal locale.
    std::setlocale(LC_NUMERIC, "C");

    sigset_t mask;
    sigemptyset(&mask);
    // NB: SIGCHLD is intentionally NOT handled here, PAM's unix_chkpwd and the
    // terminal/exec children are reaped by their own creators; a blanket
    // waitpid here would steal PAM's child and make every unlock fail.
    for (int s : {SIGTERM, SIGINT, SIGHUP, SIGUSR1, SIGUSR2}) sigaddset(&mask, s);
    // SIGPIPE is blocked as well, but kept out of the signalfd: logf writes to
    // stdout on every event, and if that stream goes away (journald restarting
    // without keeping its stream fds, a by-hand `| less` that exits) the default
    // action would kill the dashboard over a lost log line. Blocked, the write
    // just fails with EPIPE. Blocking rather than SIG_IGN on purpose: an ignored
    // disposition survives exec into every terminal and plugin child, while the
    // mask is reset in both child paths and pending signals are not inherited.
    sigset_t blocked = mask;
    sigaddset(&blocked, SIGPIPE);
    if (sigprocmask(SIG_BLOCK, &blocked, nullptr) != 0) {
        logf("sigprocmask failed: %s", std::strerror(errno));
        return 1;
    }
    // SFD_NONBLOCK: epoll can flag the signalfd readable and the signal then be
    // consumed before we read (SIGCHLD race), a blocking read would hang.
    const int sigFd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (sigFd < 0) {
        logf("signalfd failed: %s", std::strerror(errno));
        return 1;
    }

    Config config(configDir);
    if (!config.loadOrBootstrap()) return 1;

    // Check what can be checked before taking the console. A start that took
    // tty8 and then failed (no display connected, every widget file deleted)
    // exited, and systemd restarted it 2 s later: the console was pulled to
    // tty8 and back every 2 s, forever, because starts that far apart never
    // reach the unit's start limit. Instead wait here, without touching the
    // console, until the missing piece shows up. SIGTERM/SIGINT end the wait;
    // SIGHUP re-reads the config.
    const auto waitSignal = [&mask](int secs) {
        timespec ts{secs, 0};
        siginfo_t si{};
        const int s = sigtimedwait(&mask, &si, &ts);
        return s > 0 ? s : 0;
    };
    const auto waitStart = std::chrono::steady_clock::now();
    for (std::string lastWhy;;) {
        std::string why;
        if (!config.hasWidgetFiles())
            why = "no widget files in " + configDir + "/widgets";
        else if (!DrmOutput::hasConnectedOutput(card, why))
            why = why.empty() ? "no connected display on " + card : why;
        if (why.empty()) break;
        // A by-hand --seconds run ends on time even if it never got going.
        if (seconds > 0 && std::chrono::steady_clock::now() - waitStart >=
                               std::chrono::seconds(seconds)) {
            logf("%s; --seconds elapsed, exiting", why.c_str());
            return 0;
        }
        if (why != lastWhy) {
            logf("%s; waiting before taking the console (checking every 10 s)", why.c_str());
            lastWhy = why;
        }
        const int sig = waitSignal(10);
        if (sig == SIGTERM || sig == SIGINT) return 0;
        if (sig == SIGHUP) config.loadOrBootstrap();
    }

    // Declared before the Vt, so it runs AFTER the console has been handed
    // back: a start that still fails once it holds the console waits 10 s
    // before exiting, so a restart loop cannot keep pulling the console over.
    struct ExitDelay {
        const sigset_t* mask;
        bool armed = false;
        ~ExitDelay() {
            if (!armed) return;
            // The full 10 s: a SIGHUP or a VT signal arriving meanwhile must
            // not cut it short. Only SIGTERM/SIGINT (a stop) end it early.
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            for (;;) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                    until - std::chrono::steady_clock::now()).count();
                if (left <= 0) return;
                timespec ts{static_cast<time_t>(left / 1000),
                            static_cast<long>(left % 1000) * 1000000L};
                siginfo_t si{};
                const int sig = sigtimedwait(mask, &si, &ts);
                if (sig == SIGTERM || sig == SIGINT) return;
            }
        }
    } exitDelay{&mask};
    const auto failHoldingConsole = [&exitDelay] {
        exitDelay.armed = true;
        return 1;
    };

    Vt vt;
    if (!vt.acquire(vtNum)) return failHoldingConsole();

    DrmOutput out;
    if (!out.open(card) || !out.modeset(config.displayMode()))
        return failHoldingConsole();

    Input input;
    if (!input.open(config.kbLayout())) return failHoldingConsole();

    Text text;
    if (const std::string font = findFont(fontOverride); !font.empty())
        text.open(font);
    else
        logf("text: no usable font found, running without text");

    const Theme& theme = kDefaultTheme;
    Canvas canvas;
    canvas.reset(out.width(), out.height());

    Shell shell(config, text, theme);
    if (!shell.load(out.width(), out.height())) {
        logf("no widgets configured, nothing to show");
        return failHoldingConsole();
    }
    shell.tick();  // prime samplers
    shell.renderAll(canvas);
    out.present(canvas, canvas.takeDamage());

    int curX = out.width() / 2, curY = out.height() / 2;
    double fracX = 0, fracY = 0;   // sub-pixel motion not yet applied
    const int cursorHideSec = config.cursorHideSeconds();  // 0 = never hide
    int idleTicks = 0;
    bool cursorShown = true;
    // Only paint the pointer when it's meant to be shown; otherwise a redraw
    // (e.g. terminal output) would keep resurrecting an idle-hidden cursor.
    const auto drawCur = [&] {
        if (cursorShown)
            out.drawCursor(canvas, curX, curY, shell.overResizeZone(curX, curY));
    };
    drawCur();

    // TFD_NONBLOCK: epoll can flag a timerfd readable and then a same-batch
    // event disarm it (timerfd_settime clears pending expirations), a blocking
    // read would then hang the whole loop. Non-blocking turns that into EAGAIN.
    const int refreshMs = config.refreshMs();
    const int timerFd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (timerFd < 0) {
        logf("timerfd_create failed: %s", std::strerror(errno));
        return failHoldingConsole();
    }
    itimerspec its{};
    its.it_interval.tv_sec = refreshMs / 1000;
    its.it_interval.tv_nsec = static_cast<long>(refreshMs % 1000) * 1000000L;
    its.it_value = its.it_interval;
    if (timerfd_settime(timerFd, 0, &its, nullptr) != 0) {
        logf("timerfd_settime failed: %s, no refresh timer", std::strerror(errno));
        return failHoldingConsole();
    }
    // Idle-hide is specified in seconds; convert to redraw ticks.
    const int idleLimit = cursorHideSec > 0
                              ? std::max(1, cursorHideSec * 1000 / refreshMs)
                              : 0;

    const int ep = epoll_create1(EPOLL_CLOEXEC);
    if (!addEpoll(ep, sigFd) || !addEpoll(ep, timerFd) || !addEpoll(ep, input.fd())) {
        logf("epoll setup failed: %s", std::strerror(errno));
        return failHoldingConsole();
    }
    std::set<int> termFds;
    for (int fd : shell.terminalFds())
        if (addEpoll(ep, fd)) termFds.insert(fd);
    const int authFd = shell.authFd();
    if (authFd >= 0 && !addEpoll(ep, authFd))
        logf("epoll: cannot watch auth fd (%s), unlock may not complete",
             std::strerror(errno));

    // Software key-repeat: libinput delivers one press + one release, so we
    // re-inject the held key on a timer until it is released.
    const int repeatFd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (repeatFd < 0 || !addEpoll(ep, repeatFd))
        logf("repeat timer unavailable (%s), key-repeat disabled",
             std::strerror(errno));   // non-fatal: single presses still work
    KeyEvent repeatKey;
    bool repeating = false;
    // Stop repeating and wipe the held key: its text may be a password
    // character, and repeatKey would otherwise keep it until the next press.
    const auto stopRepeat = [&] {
        repeating = false;
        armTimer(repeatFd, 0);
        explicit_bzero(&repeatKey, sizeof repeatKey);
    };

    // Route a key to the shell (overlay/terminal) or to global hotkeys.
    const auto applyKey = [&](const KeyEvent& ke, bool& changed) {
        // Ctrl+Alt+Fn switches consoles from anywhere, a focused terminal or an
        // open dialog included, as it did when the kernel handled it.
        if (const int n = fkeyVt(ke.code);
            n > 0 && ke.pressed && (ke.mods & 6) == 6) {
            if (n != vt.number()) vt.switchTo(n);
            return;
        }
        if (shell.wantsKeys()) {
            changed |= shell.onKey(canvas, ke);
            return;
        }
        if (ke.pressed && ke.code == KEY_F2_CODE)
            vt.switchTo(kConsoleVt);   // Ctrl+Alt+F8 returns
        // No ESC-to-quit: a stray key must never kill the dashboard service;
        // stop it with `systemctl stop fbtop` (SIGTERM) instead.
    };

    // Resync epoll with the live terminal fds after a config reload or a shell
    // respawn: drop fds no longer present and add new ones. EPOLL_CTL_ADD on a
    // still-watched fd returns EEXIST (harmless); a closed fd auto-leaves epoll.
    const auto resyncTermFds = [&] {
        const auto live = shell.terminalFds();
        const std::set<int> liveSet(live.begin(), live.end());
        for (auto it = termFds.begin(); it != termFds.end();) {
            if (!liveSet.count(*it)) {
                epoll_ctl(ep, EPOLL_CTL_DEL, *it, nullptr);
                it = termFds.erase(it);
            } else {
                ++it;
            }
        }
        for (int nfd : live) {
            addEpoll(ep, nfd);
            termFds.insert(nfd);
        }
    };

    int ticks = 0;
    bool quit = false;
    bool resumePending = false;   // set if resumeMaster failed on VT switch-back
    // Whether fbtop's VT is the one in front, from the switch signals. Input is
    // dropped on this, not on the DRM state: with the VT in front but master not
    // retaken (a failed resume), fbtop is still the only thing reading the
    // keyboard, since K_OFF keeps the kernel out, so dropping keys there left
    // the operator on a black console with no Ctrl+Alt+Fn way out.
    bool vtInFront = true;        // acquire() waited for the VT to be active
    const auto startTime = std::chrono::steady_clock::now();
    while (!quit) {
        epoll_event evs[8];
        const int n = epoll_wait(ep, evs, 8, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            logf("epoll_wait failed: %s", std::strerror(errno));
            break;
        }
        for (int i = 0; i < n; ++i) {
            const int fd = evs[i].data.fd;
            if (fd == sigFd) {
                signalfd_siginfo si{};
                if (read(sigFd, &si, sizeof si) != sizeof si) continue;
                switch (si.ssi_signo) {
                case SIGUSR1:
                    stopRepeat();    // a held key's release event is lost across
                                     // a VT switch; stop rather than get stuck
                    shell.relock();  // never leave actions unlocked off-screen
                    out.dropMaster();
                    vt.ackRelease();
                    // The kernel completes the switch inside VT_RELDISP, so our VT
                    // is normally gone from the front by now, and a retry must not
                    // outlive the switch. If it is still in front, the switch did
                    // not happen and no acquire signal will follow: keep taking
                    // keys and retake the display as after a failed resume.
                    vtInFront = vt.isActive();
                    resumePending = vtInFront;
                    break;
                case SIGUSR2:
                    vt.ackAcquire();
                    // Signals are read lowest-number first, so a switch-back and a
                    // later switch-away that queued while the loop was busy arrive
                    // as USR1 then USR2. Only take the display back if our VT is
                    // really in front, or fbtop paints over the console the
                    // operator is on.
                    if (!vt.isActive()) break;
                    vtInFront = true;   // keys are ours again, even if resume fails
                    shell.renderAll(canvas);   // drop anything relock() closed
                    // If resume fails (transient DRM-master contention), don't
                    // leave a live-but-black dashboard: flag a retry on the next
                    // ticks until it takes.
                    if (out.resumeMaster(canvas)) {
                        resumePending = false;
                        drawCur();
                    } else {
                        logf("drm: resume failed, will retry each tick");
                        resumePending = true;
                    }
                    break;
                case SIGHUP:
                    // Live config reload: re-read global settings + widget files
                    // and rebuild the layout in place, then resync the terminal
                    // fds epoll watches (some may have appeared or gone).
                    logf("shell: SIGHUP, reloading config");
                    if (config.loadOrBootstrap()) {
                        shell.reload(canvas);
                        resyncTermFds();
                        out.present(canvas, canvas.takeDamage());
                        drawCur();
                    }
                    break;
                default:
                    logf("signal %d, shutting down", si.ssi_signo);
                    quit = true;
                }
            } else if (fd == timerFd) {
                uint64_t expirations = 0;
                if (read(timerFd, &expirations, sizeof expirations) != sizeof expirations)
                    continue;
                if (resumePending && vt.isActive()) {   // retry a failed resume
                    if (out.resumeMaster(canvas)) { resumePending = false; drawCur(); }
                }
                shell.tick();
                resyncTermFds();   // a backed-off terminal may have relaunched
                if (out.active() && !out.ensureScanout(canvas)) drawCur();
#ifdef FBTOP_SELFTEST
                if (getenv("FBTOP_RESIZE_TEST")) shell.selfTestResize(canvas, ticks);
#endif
                shell.renderWidgets(canvas);
                out.present(canvas, canvas.takeDamage());
                // Hide the pointer after an idle period (config; 0 = never).
                if (idleLimit > 0 && cursorShown && ++idleTicks >= idleLimit) {
                    shell.clearHover(canvas);
                    out.present(canvas, canvas.takeDamage());
                    out.hideCursor(canvas);
                    cursorShown = false;
                }
                ++ticks;
                // --seconds is wall-clock, measured on the monotonic clock, not
                // a count of refresh ticks (which scaled with refresh_ms and drift
                // under load).
                if (seconds > 0 &&
                    std::chrono::steady_clock::now() - startTime >=
                        std::chrono::seconds(seconds)) {
                    logf("deadline reached (%ds, %d ticks)", seconds, ticks);
                    quit = true;
                }
            } else if (fd == input.fd() && !vtInFront) {
                // Switched away: evdev still delivers every key and click typed on
                // the other console. Drain and drop them, or F2 there yanked the
                // operator to tty2 and their typing filled a hidden dialog.
                // Ctrl+Alt+Fn back to this VT is handled by the console in front,
                // not by us. The dropped frame wipes its keys as it goes: they
                // can be a password typed at that console's login prompt.
                (void)input.drain();
                if (repeating) stopRepeat();
            } else if (fd == input.fd()) {
                const InputFrame f = input.drain();
                bool changed = false;
                if (f.anyPointer) {
                    idleTicks = 0;
                    cursorShown = true;   // movement reveals it again
                    // Carry the fraction: libinput reports slow, accelerated
                    // motion as sub-pixel deltas, and truncating each frame
                    // dropped it (1000 moves of 0.9 px left the pointer where
                    // it was), so precise pointing at a resize edge or a row
                    // in `top` did nothing.
                    fracX += f.dx;
                    fracY += f.dy;
                    const int stepX = static_cast<int>(fracX), stepY = static_cast<int>(fracY);
                    fracX -= stepX;
                    fracY -= stepY;
                    curX = std::clamp(curX + stepX, 0, out.width() - 1);
                    curY = std::clamp(curY + stepY, 0, out.height() - 1);
                    changed |= shell.onPointerMove(canvas, curX, curY);
                }
                for (bool down : f.leftClicks)
                    changed |= shell.onButton(canvas, down, curX, curY);
                if (f.scroll != 0) {
                    idleTicks = 0;
                    cursorShown = true;
                    // One step per detent: a fast spin drains several in one frame.
                    for (int k = 0; k < std::abs(f.scroll); ++k)
                        changed |= shell.onWheel(canvas, curX, curY, f.scroll > 0 ? 1 : -1);
                }
                for (const KeyEvent& ke : f.keys) {
                    applyKey(ke, changed);
                    if (ke.pressed && !isModifierSym(ke.keysym)) {
                        repeatKey = ke;
                        repeating = true;
                        armTimer(repeatFd, kRepeatDelayMs);
                    } else if (!ke.pressed && repeating && ke.code == repeatKey.code) {
                        stopRepeat();
                    }
                }
                if (changed) out.present(canvas, canvas.takeDamage());
                if (f.anyPointer || changed) drawCur();
            } else if (fd == repeatFd) {
                uint64_t expirations = 0;
                if (read(repeatFd, &expirations, sizeof expirations) != sizeof expirations)
                    continue;
                if (repeating) {
                    bool changed = false;
                    applyKey(repeatKey, changed);
                    armTimer(repeatFd, kRepeatRateMs);
                    if (changed) {
                        out.present(canvas, canvas.takeDamage());
                        drawCur();
                    }
                }
            } else if (fd == authFd) {
                shell.onAuthComplete(canvas);
                out.present(canvas, canvas.takeDamage());
                drawCur();
            } else if (termFds.count(fd)) {
                if (shell.pumpFd(canvas, fd)) {
                    out.present(canvas, canvas.takeDamage());
                    drawCur();
                }
                // A shell may have exited and respawned (forkpty often reuses the
                // just-closed fd number, and a closed fd auto-leaves epoll), so
                // the new terminal must be re-added even if its integer matches.
                resyncTermFds();
            }
        }
    }

    logf("stats: %d ticks", ticks);
    out.restoreAndClose();
    vt.release();
    close(ep);
    close(timerFd);
    close(repeatFd);
    close(sigFd);
    logf("clean exit");
    return 0;
}
