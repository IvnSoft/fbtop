#include "widgets/ExecSource.h"

#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>
#include <system_error>

#include "util/Log.h"
#include "util/Parse.h"   // parse::finiteDouble (unit-tested)

namespace {

using Clock = std::chrono::steady_clock;

// Children that were SIGKILLed but did not die within the grace period. A
// process blocked in uninterruptible I/O (a hung disk, a dead NFS server) keeps
// a SIGKILL pending until the I/O returns, which may be never; waiting for it
// would wedge the worker and, through the join in ~ExecSource, the render loop
// on the next reload. Such a pid is parked here and reaped with WNOHANG later,
// by any ExecSource, so it does not stay a zombie once it finally exits.
// Process-wide because the source that forked it may be gone by then. Only pids
// this file forked are ever waited for: a blanket waitpid(-1) would steal the
// children PAM waits for. Never destroyed, so a source torn down during static
// destruction still finds it.
struct Abandoned {
    std::mutex mu;
    std::vector<pid_t> pids;
};
Abandoned& abandoned() {
    static Abandoned* a = new Abandoned;
    return *a;
}

void abandonChild(pid_t pid) {
    Abandoned& a = abandoned();
    std::lock_guard<std::mutex> lk(a.mu);
    a.pids.push_back(pid);
}

// Reap every parked child that has exited since the last call.
void reapAbandoned() {
    Abandoned& a = abandoned();
    std::lock_guard<std::mutex> lk(a.mu);
    std::erase_if(a.pids, [](pid_t pid) {
        int status = 0;
        pid_t r;
        do r = waitpid(pid, &status, WNOHANG); while (r < 0 && errno == EINTR);
        if (r == 0) return false;   // still stuck
        if (r == pid) logf("exec: stuck plugin process %d finally exited", static_cast<int>(pid));
        return true;                // reaped, or no longer ours (ECHILD)
    });
}

bool isAbandoned(pid_t pid) {
    Abandoned& a = abandoned();
    std::lock_guard<std::mutex> lk(a.mu);
    return std::find(a.pids.begin(), a.pids.end(), pid) != a.pids.end();
}

// Fork /bin/sh -c cmd as the leader of its own process group (not a new session:
// see TIOCNOTTY below), read
// stdout until EOF or the deadline, killing the group on timeout. Returns raw
// stdout (may be empty). uid/gid != 0 request a privilege drop before exec.
// label names the widget in log lines; the command itself is never logged, as
// it may carry a credential. A child that could not be reaped after its kill
// is parked (see Abandoned) and its pid stored in *stuck.
std::string runOnce(const std::string& cmd, const std::string& label, int timeoutMs,
                    uid_t uid, gid_t gid, const std::atomic<bool>& stop,
                    pid_t* stuck) {
    int pfd[2];
    // O_CLOEXEC so the pipe ends never leak into an unrelated later fork; the
    // child re-points and closes them explicitly below anyway.
    if (pipe2(pfd, O_CLOEXEC) != 0) {
        logf("exec: pipe2 failed (%s), widget empty this cycle", std::strerror(errno));
        return {};
    }
    const pid_t pid = fork();
    if (pid < 0) {
        logf("exec: fork failed (%s), widget empty this cycle", std::strerror(errno));
        close(pfd[0]);
        close(pfd[1]);
        return {};
    }
    if (pid == 0) {
        // Unblock the signals fbtop holds for its signalfd: the mask survives
        // exec, and a plugin (or a `timeout` inside it) relying on SIGTERM or
        // SIGINT would otherwise never see them.
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);
        // Detach from fbtop's controlling terminal. Run by hand from a console,
        // a plugin could otherwise still read and write the operator's terminal
        // through /dev/tty, even after dropping to an unprivileged user. Not
        // setsid(): the parent's setpgid makes the child a group leader, and
        // setsid() fails for one. TIOCNOTTY on a non-leader only drops the
        // terminal, and a process that leads no session cannot acquire another.
        if (int tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC); tty >= 0) {
            ioctl(tty, TIOCNOTTY);
            close(tty);
        }
        // Own process group, so the whole group can be killed. The parent sets
        // it too (below), so it exists before any kill can be aimed at it.
        setpgid(0, 0);
        dup2(pfd[1], STDOUT_FILENO);
        // stdin as well as stderr goes to /dev/null: run by hand, fbtop's stdin
        // is the operator's console, and a plugin has no business reading it.
        if (int dn = open("/dev/null", O_RDWR); dn >= 0) {
            dup2(dn, STDIN_FILENO);
            dup2(dn, STDERR_FILENO);
        }
        close(pfd[0]);
        close(pfd[1]);
        // Belt-and-suspenders against fd inheritance: close everything above
        // stderr before exec, so no daemon fd (evdev, DRM, a sibling PTY, the
        // /dev/null above) can reach the least-trusted plugin even if some fd was
        // opened without O_CLOEXEC. stdin/stdout/stderr are kept.
        close_range(3, ~0U, 0);
        // Optional privilege drop (opt-in via [exec].user). Order matters: drop
        // supplementary groups, then gid, then uid; every step is checked and a
        // final setuid(0) MUST fail, otherwise refuse to run rather than run
        // with more privilege than was asked for.
        if (uid != 0) {
            if (setgroups(0, nullptr) != 0 || setgid(gid) != 0 ||
                setuid(uid) != 0 || setuid(0) == 0)
                _exit(126);
        }
        // Sanitized environment: a root daemon must not leak its environment
        // (tokens, sockets, SUDO_*, etc.) into the least-trusted plugin command.
        static char* const kEnv[] = {
            const_cast<char*>(
                "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"),
            nullptr};
        execle("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char*>(nullptr),
               kEnv);
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    // Set the child's process group from the parent too, racing its own
    // setpgid(0,0). Otherwise, under scheduling pressure, a kill(-pid) below can
    // come before the child has formed its group: -pid resolves to nothing, and
    // falling back to kill(pid) is a second syscall the child can outrun by
    // exec'ing and forking a grandchild in between. EACCES/ESRCH here are
    // expected once the child has already exec'd and are harmless.
    setpgid(pid, pid);
    // Kill the child's group; the pid fallback only matters if setpgid failed.
    const auto killChild = [pid] {
        if (kill(-pid, SIGKILL) != 0 && errno == ESRCH) kill(pid, SIGKILL);
    };

    std::string out;
    // Cap total stdout: a runaway/malicious plugin can otherwise stream gigabytes
    // within the timeout window and OOM the root daemon. 64 KiB is far more than
    // any legitimate number/JSON sample.
    constexpr size_t kMaxOut = 64 * 1024;
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    bool timedOut = false;
    bool capped = false;
    bool stopped = false;
    for (;;) {
        const auto now = Clock::now();
        if (now >= deadline) {
            timedOut = true;
            break;
        }
        // Wait in short slices and check for a stop request: a reload or
        // shutdown used to join this thread while a slow plugin ran out its
        // full timeout (up to interval_ms), freezing the render loop, input and
        // VT switching meanwhile.
        if (stop.load()) {
            stopped = true;
            break;
        }
        const int ms = std::min(50, static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()));
        pollfd p{pfd[0], POLLIN, 0};
        const int r = poll(&p, 1, ms);
        if (r <= 0) {
            if (r == 0 || errno == EINTR) continue;   // slice over: re-check
            break;
        }
        char buf[512];
        const ssize_t n = read(pfd[0], buf, sizeof buf);
        if (n > 0) {
            size_t take = static_cast<size_t>(n);
            if (out.size() + take > kMaxOut) take = kMaxOut - out.size();
            out.append(buf, take);
            if (out.size() >= kMaxOut) { capped = true; break; }
        }
        else if (n == 0) break;        // EOF: child closed stdout
        else if (errno != EAGAIN && errno != EINTR) break;
    }
    close(pfd[0]);
    if (timedOut || capped || stopped) {
        killChild();
        if (!stopped)
            logf("exec \"%s\": command %s, killed", label.c_str(),
                 capped ? "exceeded 64 KiB output cap" : "timed out");
    }
    // Bound the child's lifetime to the same deadline, not just the read loop. A
    // plugin that closes its stdout early (EOF above) but keeps running would
    // otherwise make a blocking waitpid() hang until it exits on its own, e.g.
    // `exec 1>&-; sleep inf` runs forever, wedging this worker thread and, since
    // ~ExecSource joins it, hanging shutdown. Reap without blocking; SIGKILL the
    // group once the deadline passes.
    // A killed child normally dies within milliseconds, but one blocked in
    // uninterruptible I/O does not die until that I/O returns. Wait a bounded
    // grace for it (short when stopping, so a reload stays quick), then park
    // the pid rather than wait on it here.
    constexpr std::chrono::milliseconds kKillGrace{2000};
    constexpr std::chrono::milliseconds kStopGrace{200};
    int status = 0;
    bool killed = timedOut || capped || stopped;
    auto killedAt = Clock::now();
    for (;;) {
        // Notice the exit without reaping (WNOWAIT): while the shell is a
        // zombie its pid, which is also the group id, cannot be reused, so the
        // group kill below can only reach what the plugin left behind. A
        // plugin that backgrounds a job (`sleep 600 >/dev/null & echo 1`) used
        // to leave one such process per interval, forever.
        // This is the ONLY place the exit is observed. A WNOHANG waitpid
        // here as well could reap the shell between the two calls and skip
        // the group kill.
        siginfo_t si{};
        if (waitid(P_PID, static_cast<id_t>(pid), &si,
                   WEXITED | WNOHANG | WNOWAIT) != 0) {
            if (errno == EINTR) continue;
            break;                                  // ECHILD/other: gone
        }
        if (si.si_pid == pid) {
            // Not logged: the zombie leader is itself still a group member, so
            // this kill succeeds whether or not anything was left behind.
            kill(-pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            break;                                  // reaped
        }
        const auto now = Clock::now();
        if (!killed && (now >= deadline || stop.load())) {  // still running
            killChild();
            killed = true;
            killedAt = now;
            logf("exec \"%s\": command still running after closing stdout, killed",
                 label.c_str());
        } else if (killed && now - killedAt >= (stop.load() ? kStopGrace : kKillGrace)) {
            abandonChild(pid);
            if (stuck) *stuck = pid;
            logf("exec \"%s\": process %d did not exit after SIGKILL (blocked in the "
                 "kernel?), no new run until it does", label.c_str(),
                 static_cast<int>(pid));
            return {};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    // A run that had to be killed did not finish, so whatever it printed first
    // is not a sample. Accepting it let a plugin that prints and then hangs
    // refresh its value forever, so the "no data" marker never appeared. This
    // includes a plugin killed at the deadline after closing its stdout early
    // (`printf '1\n'; exec 1>&-; sleep inf`), which the read loop saw as a
    // clean EOF.
    if (killed) return {};
    return out;
}

// The {value, text, state} protocol: members of the object's top level only
// (parse::jsonTopField), so a key name inside a string or a nested object is
// never mistaken for the member.
ExecSource::Sample parseJson(const std::string& j) {
    ExecSource::Sample s;
    parse::JsonField f;
    if (parse::jsonTopField(j, "value", f) && f.kind == parse::JsonField::Number) {
        s.value = f.num;
        s.ok = true;
    }
    if (parse::jsonTopField(j, "text", f) && f.kind == parse::JsonField::String) {
        s.text = std::move(f.str);
        s.ok = true;
    }
    if (parse::jsonTopField(j, "state", f) && f.kind == parse::JsonField::String)
        s.state = std::move(f.str);
    return s;
}

ExecSource::Sample parseSample(const std::string& out) {
    // Skip leading whitespace to detect the protocol.
    size_t start = 0;
    while (start < out.size() &&
           (out[start] == ' ' || out[start] == '\n' || out[start] == '\t' ||
            out[start] == '\r'))
        ++start;
    if (start >= out.size()) return {};
    if (out[start] == '{') return parseJson(out.substr(start));

    ExecSource::Sample s;
    const size_t nl = out.find('\n', start);
    const std::string first = out.substr(start, nl - start);
    if (double v = 0; parse::finiteDouble(first.c_str(), v)) {  // numeric, not nan/inf
        s.value = v;
        s.ok = true;
    }
    if (nl != std::string::npos) {
        std::string second = out.substr(nl + 1);
        if (const size_t nl2 = second.find('\n'); nl2 != std::string::npos)
            second.resize(nl2);
        while (!second.empty() && (second.back() == '\r' || second.back() == ' '))
            second.pop_back();
        s.text = second;
    }
    return s;
}

} // namespace

void ExecSource::start(std::string cmd, int intervalMs, int timeoutMs,
                       std::string user, std::string label) {
    cmd_ = std::move(cmd);
    label_ = std::move(label);
    intervalMs_ = intervalMs > 0 ? intervalMs : 2000;
    timeoutMs_ = timeoutMs > 0 ? timeoutMs : 1500;
    if (!user.empty() && user != "root") {
        if (const passwd* pw = getpwnam(user.c_str())) {   // resolve in parent
            uid_ = pw->pw_uid;
            gid_ = pw->pw_gid;
        } else {
            logf("exec: user '%s' not found, refusing to run this plugin",
                 user.c_str());
            return;   // fail closed: do not run as root when a drop was asked for
        }
    }
    // std::thread throws when the kernel refuses a new thread (the cgroup's
    // task limit, shared with plugins and terminal jobs). Uncaught, that
    // aborted the daemon on a reload; the widget shows "no data" instead.
    try {
        thread_ = std::thread([this] { run(); });
    } catch (const std::system_error& e) {
        logf("exec \"%s\": cannot start its worker thread: %s", label_.c_str(), e.what());
    }
}

void ExecSource::run() {
    pid_t stuck = 0;   // this source's last child that would not die, if any
    while (!stop_.load()) {
        reapAbandoned();
        // While the previous run is still stuck, another would most likely
        // block on the same hung device, piling up one unkillable process per
        // interval. Skip the run instead: the widget goes stale and says
        // "no data", which is the truth.
        if (stuck != 0 && !isAbandoned(stuck)) stuck = 0;
        if (stuck == 0) {
            ExecSource::Sample s = parseSample(
                runOnce(cmd_, label_, timeoutMs_, uid_, gid_, stop_, &stuck));
            if (stop_.load()) break;   // a killed run's partial output is not a sample
            std::lock_guard<std::mutex> lk(mu_);
            latest_ = std::move(s);
        }
        // Sleep the interval in small slices so stop is responsive.
        for (long long slept = 0; slept < intervalMs_ && !stop_.load(); slept += 50)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

ExecSource::Sample ExecSource::latest() {
    std::lock_guard<std::mutex> lk(mu_);
    return latest_;
}

ExecSource::~ExecSource() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    // A child this source parked may have exited meanwhile; collect it now
    // rather than leave a zombie until some other exec widget runs.
    reapAbandoned();
}
