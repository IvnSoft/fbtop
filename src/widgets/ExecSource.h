#pragma once
// Runs a shell command on an interval in a background thread, so a slow or
// hung plugin can never stall the render loop (the research's explicit
// warning). Each run has a hard timeout; on timeout the child's whole process
// group is killed. That reaches the plugin's own group only: a part of it that
// starts its own session or group (setsid, a self-daemonizing tool) leaves the
// group and keeps running. Tracking
// those would take a child subreaper, whose orphans fbtop would then have to
// reap blindly, and blind reaping steals the children PAM waits for.
// The widget reads the latest parsed sample non-blocking.
//
// Two protocols, auto-detected from the first non-space byte:
//   tier 1 (line): first stdout line is a number (optionally with a trailing
//     unit/%), an optional second line is display text.
//   tier 2 (JSON): a flat object {"value": <num>, "text": "...",
//     "state": "good|warn|danger"}, waybar-style. Parsed by a small built-in
//     extractor (no JSON dependency); nested objects are not supported.
#include <sys/types.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

class ExecSource {
public:
    struct Sample {
        double value = 0;
        std::string text;
        std::string state;   // "good" | "warn" | "danger" (JSON tier); else empty
        bool ok = false;
    };

    ~ExecSource();
    ExecSource() = default;
    ExecSource(const ExecSource&) = delete;
    ExecSource& operator=(const ExecSource&) = delete;

    // user: optional account to drop to before exec (setgroups/setgid/setuid).
    // Empty or "root" = no drop (runs as the daemon). An unknown user fails
    // closed: the plugin is not started. label names the widget in the
    // journal; the command text is never logged, as it may hold a credential.
    void start(std::string cmd, int intervalMs, int timeoutMs,
               std::string user = {}, std::string label = "exec");
    [[nodiscard]] Sample latest();
    // Stop soon: a run in progress kills its plugin within ~50 ms instead of
    // waiting out its timeout. The destructor still joins, but never waits on
    // a killed plugin the kernel cannot finish off (blocked in I/O): that one
    // is given up on after a short grace and reaped later if it ever exits.
    void requestStop() { stop_.store(true); }

private:
    void run();

    std::string cmd_;
    std::string label_ = "exec";
    int intervalMs_ = 2000;
    int timeoutMs_ = 1500;
    uid_t uid_ = 0;   // 0 = no privilege drop
    gid_t gid_ = 0;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::mutex mu_;
    Sample latest_;
};
