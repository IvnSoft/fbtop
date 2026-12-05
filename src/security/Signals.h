#pragma once
// Process-signal delivery via pidfd. The pid shown on screen comes from the
// last sample, which can be minutes old by the time a signal is chosen, so a
// pid alone could name a different process by then. openPidfd pins whatever
// holds the pid now and then checks it is the sampled process (same start
// time); after that the pidfd refers to that process only, and a send after it
// exits fails with ESRCH instead of hitting a recycled pid (the CVE-2019-6133
// class of bug). Every attempt is audited to journald.
#include <string>

namespace sec {

// Opens a pidfd for pid if it is still the process that started at startTime
// (/proc/<pid>/stat field 22), or returns -1: gone, no permission, or the pid
// now belongs to a different process.
int openPidfd(int pid, unsigned long long startTime);

// Sends sig via an open pidfd; returns true on success. Sets errno otherwise.
bool sendViaPidfd(int pidfd, int sig);

void closePidfd(int pidfd);

// Structured audit records with stable MESSAGE_IDs; journald adds the trusted
// _UID/_PID/_SYSTEMD_UNIT fields for provenance.
// user: the account whose unlock authorised the signal (empty: none open yet).
void auditSignal(int pid, const std::string& comm, int sig, bool ok,
                 const std::string& user);
void auditUnlock(const std::string& user, bool ok);
// Something done under an unlock lease after the unlock itself: focusing the
// terminal, an action renewing the lease, a layout save. user is the account
// whose password opened the lease; action is a fixed word (FBTOP_ACTION).
void auditLease(const char* action, const std::string& user,
                const std::string& detail, bool ok = true);

const char* signalName(int sig);

} // namespace sec
