#pragma once
// VT ownership: dedicated virtual terminal in graphics mode with VT_PROCESS
// switching. The kernel delivers relsig/acqsig (SIGUSR1/SIGUSR2 here) when
// the operator Ctrl+Alt+Fn's away and back; main routes those to
// DrmOutput::dropMaster()/resumeMaster() and calls ack()/ackAcquire().
#include <termios.h>

#include <string>

class Vt {
public:
    ~Vt();
    Vt() = default;
    Vt(const Vt&) = delete;
    Vt& operator=(const Vt&) = delete;

    bool acquire(int vtNum);   // activate VT, KD_GRAPHICS, VT_PROCESS
    void ackRelease();         // VT_RELDISP(1) after dropping DRM master
    void ackAcquire();         // VT_RELDISP(VT_ACKACQ) on switch-back
    void switchTo(int vtNum);  // jump to another VT (console escape hatch)
    [[nodiscard]] bool isActive() const;   // our VT is the one in front
    [[nodiscard]] int number() const { return vt_; }
    void release();            // KD_TEXT, VT_AUTO, switch back to previous VT

private:
    int fd_ = -1;
    int vt_ = 0;
    int prevVt_ = 0;
    termios origTermios_{};
    bool termiosSaved_ = false;
    int origKbMode_ = -1;      // KDGKBMODE before K_OFF; -1 = not changed
};
