#pragma once
// Minimal timestamped stdout logging. journald picks this up verbatim when
// running as a service; no dependency, no format machinery. A write to a stdout
// that has gone away fails with EPIPE and the line is lost: main blocks SIGPIPE
// so that never kills the process.
#include <cstdarg>
#include <cstdio>
#include <ctime>

// printf-checked, so a mismatched argument is a compile warning, not a crash.
__attribute__((format(printf, 1, 2)))
inline void logf(const char* fmt, ...) {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    std::printf("[%5ld.%03ld] ", ts.tv_sec, ts.tv_nsec / 1000000);
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::printf("\n");
    std::fflush(stdout);
}
