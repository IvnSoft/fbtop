#include "security/Signals.h"

#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string_view>

#include <systemd/sd-journal.h>

#include "util/Log.h"
#include "util/Parse.h"

namespace sec {
namespace {
// Older glibc (el9) has no wrappers for these, so use raw syscalls everywhere.
int pidfdOpen(int pid) { return static_cast<int>(syscall(SYS_pidfd_open, pid, 0u)); }
int pidfdSend(int pidfd, int sig) {
    return static_cast<int>(syscall(SYS_pidfd_send_signal, pidfd, sig, nullptr, 0u));
}
constexpr const char* kSignalMsgId = "8f2a9c1e5b7d4a3f9e0c1d2b3a4f5e6d";
constexpr const char* kUnlockMsgId = "1c2d3e4f5a6b7c8d9e0f1a2b3c4d5e6f";
constexpr const char* kLeaseMsgId = "6b0e4d2a9c3f4e7181d5a2c7f09b3e64";
} // namespace

int openPidfd(int pid, unsigned long long startTime) {
    const int fd = pidfdOpen(pid);
    if (fd < 0) {
        logf("signal: pidfd_open(%d) failed: %s", pid, std::strerror(errno));
        return -1;
    }
    // The pidfd now pins whichever process has the pid. Read its start time:
    // if the sampled process exited and the pid was reused, it differs, and if
    // the pinned process has since exited too, the read fails. Either way,
    // refuse rather than signal a process nobody chose.
    char path[64], buf[512];
    std::snprintf(path, sizeof path, "/proc/%d/stat", pid);
    unsigned long long now = 0;
    if (FILE* f = std::fopen(path, "re")) {
        const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
        std::fclose(f);
        now = parse::statStartTime(std::string_view(buf, n));
    }
    if (startTime == 0 || now != startTime) {
        logf("signal: pid %d is no longer the process that was shown, not signalling",
             pid);
        close(fd);
        errno = ESRCH;
        return -1;
    }
    return fd;
}

bool sendViaPidfd(int pidfd, int sig) {
    if (pidfd < 0) return false;
    return pidfdSend(pidfd, sig) == 0;
}

void closePidfd(int pidfd) {
    if (pidfd >= 0) close(pidfd);
}

const char* signalName(int sig) {
    switch (sig) {
    case SIGTERM: return "SIGTERM";
    case SIGHUP: return "SIGHUP";
    case SIGKILL: return "SIGKILL";
    case SIGUSR1: return "SIGUSR1";
    case SIGUSR2: return "SIGUSR2";
    default: return "SIGNAL";
    }
}

void auditSignal(int pid, const std::string& comm, int sig, bool ok,
                 const std::string& user) {
    const char* who = user.empty() ? "(none)" : user.c_str();
    sd_journal_send(
        "MESSAGE=fbtop sent %s to pid %d (%s) under %s's unlock: %s", signalName(sig),
        pid, comm.c_str(), who, ok ? "delivered" : "failed", "FBTOP_USER=%s", who,
        "MESSAGE_ID=%s", kSignalMsgId,
        "FBTOP_ACTION=signal", "TARGET_PID=%d", pid,
        "TARGET_COMM=%s", comm.c_str(), "SIGNAL=%s", signalName(sig),
        "RESULT=%s", ok ? "ok" : "fail", "PRIORITY=%d", ok ? 5 : 4, nullptr);
    logf("audit: signal %s pid %d (%s) → %s", signalName(sig), pid, comm.c_str(),
         ok ? "ok" : "fail");
}

void auditUnlock(const std::string& user, bool ok) {
    sd_journal_send(
        "MESSAGE=fbtop unlock by %s: %s", user.c_str(), ok ? "granted" : "denied",
        "MESSAGE_ID=%s", kUnlockMsgId, "FBTOP_ACTION=unlock",
        "FBTOP_USER=%s", user.c_str(), "RESULT=%s", ok ? "ok" : "fail",
        "PRIORITY=%d", ok ? 5 : 4, nullptr);
    logf("audit: unlock by %s → %s", user.c_str(), ok ? "ok" : "fail");
}

void auditLease(const char* action, const std::string& user,
                const std::string& detail, bool ok) {
    sd_journal_send(
        "MESSAGE=fbtop %s by %s: %s%s", action, user.c_str(), detail.c_str(),
        ok ? "" : " (failed)",
        "MESSAGE_ID=%s", kLeaseMsgId, "FBTOP_ACTION=%s", action,
        "FBTOP_USER=%s", user.c_str(), "FBTOP_DETAIL=%s", detail.c_str(),
        "RESULT=%s", ok ? "ok" : "fail", "PRIORITY=%d", ok ? 5 : 4, nullptr);
    logf("audit: %s by %s: %s → %s", action, user.c_str(), detail.c_str(),
         ok ? "ok" : "fail");
}

} // namespace sec
