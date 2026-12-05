#include "display/Vt.h"

#include <fcntl.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstring>

#include "util/Log.h"

bool Vt::acquire(int vtNum) {
    vt_ = vtNum;
    const std::string path = "/dev/tty" + std::to_string(vtNum);
    // O_NOCTTY: don't adopt this VT as our controlling terminal.
    fd_ = open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOCTTY);
    if (fd_ < 0) {
        logf("vt: open %s failed: %s", path.c_str(), std::strerror(errno));
        return false;
    }
    // One fbtop per VT. A second instance (a by-hand run on tty8 while the
    // service owns it) would otherwise reset the first one's console on its way
    // out, and K_OFF found below could not tell a dead owner from a live one.
    // flock on the tty node: the kernel drops it when the holder dies, however
    // it dies, so a crash never leaves a stale lock behind. Checked before
    // anything is changed, and the fd is closed here rather than kept, so that
    // release() has nothing to undo on the other instance's console.
    if (flock(fd_, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK)
            logf("vt: tty%d is already owned by another fbtop; stop it or pick "
                 "another console with --vt", vtNum);
        else
            logf("vt: lock %s failed: %s", path.c_str(), std::strerror(errno));
        close(fd_);
        fd_ = -1;
        return false;
    }
    // Raw mode: input comes via evdev, so stop the tty line discipline from
    // turning Ctrl+C/Z/\ into signals or echoing keys onto the screen.
    if (tcgetattr(fd_, &origTermios_) == 0) {
        termiosSaved_ = true;
        termios raw = origTermios_;
        cfmakeraw(&raw);
        tcsetattr(fd_, TCSANOW, &raw);
    }
    vt_stat st{};
    if (ioctl(fd_, VT_GETSTATE, &st) == 0) prevVt_ = st.v_active;

    if (ioctl(fd_, VT_ACTIVATE, vtNum) != 0 ||
        ioctl(fd_, VT_WAITACTIVE, vtNum) != 0) {
        logf("vt: activate tty%d failed: %s", vtNum, std::strerror(errno));
        return false;
    }
    if (ioctl(fd_, KDSETMODE, KD_GRAPHICS) != 0) {
        logf("vt: KD_GRAPHICS failed: %s", std::strerror(errno));
        return false;
    }
    // Keyboard off at the tty level: fbtop reads keys through evdev, and in the
    // default (XLATE/UNICODE) mode the kernel still acts on them, so
    // Ctrl+Alt+Del rebooted the host from a locked console and every keystroke,
    // the unlock password included, queued up unread in this tty's input buffer.
    // With K_OFF the kernel's console-switch keys are
    // gone too; main implements Ctrl+Alt+Fn itself, the way X and Weston do.
    // SysRq is not a keymap function and is unaffected: that stays the
    // kernel.sysrq sysctl's job (SECURITY.md).
    if (int km = 0; ioctl(fd_, KDGKBMODE, &km) == 0) {
        // We hold the VT lock, so no other fbtop is running here and a K_OFF
        // we find was most likely left by one that died without restoring it
        // (a by-hand run that was killed or crashed; the service's TTYReset
        // resets it for us). Saving that would restore a dead keyboard on a
        // clean exit, so put back the kernel's normal Unicode mode instead.
        if (km == K_OFF) {
            logf("vt: tty%d keyboard was already off with no fbtop on it, will "
                 "restore Unicode mode on exit", vtNum);
            km = K_UNICODE;
        }
        if (ioctl(fd_, KDSKBMODE, K_OFF) == 0)
            origKbMode_ = km;
        else
            logf("vt: K_OFF failed (%s), kernel keyboard stays active",
                 std::strerror(errno));
    }
    vt_mode m{};
    m.mode = VT_PROCESS;
    m.relsig = SIGUSR1;
    m.acqsig = SIGUSR2;
    if (ioctl(fd_, VT_SETMODE, &m) != 0) {
        logf("vt: VT_SETMODE failed: %s", std::strerror(errno));
        return false;
    }
    logf("vt: owning tty%d (was on tty%d), graphics mode, VT_PROCESS", vtNum, prevVt_);
    return true;
}

void Vt::ackRelease() {
    if (fd_ >= 0) ioctl(fd_, VT_RELDISP, 1);
    logf("vt: released (switch-away acked)");
}

void Vt::ackAcquire() {
    if (fd_ >= 0) ioctl(fd_, VT_RELDISP, VT_ACKACQ);
    logf("vt: reacquired");
}

void Vt::switchTo(int vtNum) {
    if (fd_ < 0) return;
    logf("vt: hotkey switch to tty%d", vtNum);
    ioctl(fd_, VT_ACTIVATE, vtNum);
    // The kernel now sends us relsig; the normal release path handles it.
}

bool Vt::isActive() const {
    vt_stat st{};
    return fd_ >= 0 && ioctl(fd_, VT_GETSTATE, &st) == 0 && st.v_active == vt_;
}

void Vt::release() {
    if (fd_ < 0) return;
    vt_mode m{};
    m.mode = VT_AUTO;
    ioctl(fd_, VT_SETMODE, &m);
    ioctl(fd_, KDSETMODE, KD_TEXT);
    if (origKbMode_ >= 0) {
        ioctl(fd_, KDSKBMODE, origKbMode_);
        origKbMode_ = -1;
    }
    if (termiosSaved_) tcsetattr(fd_, TCSANOW, &origTermios_);
    // Only restore the previous VT if OURS is the one currently showing.
    // Otherwise the operator has switched away deliberately and we would yank
    // them off their current console when the service stops.
    vt_stat st{};
    if (prevVt_ > 0 && prevVt_ != vt_ &&
        ioctl(fd_, VT_GETSTATE, &st) == 0 && st.v_active == vt_) {
        ioctl(fd_, VT_ACTIVATE, prevVt_);
        ioctl(fd_, VT_WAITACTIVE, prevVt_);
    }
    close(fd_);
    fd_ = -1;
    logf("vt: restored text mode, back on tty%d", prevVt_ > 0 ? prevVt_ : vt_);
}

Vt::~Vt() { release(); }
