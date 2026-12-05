#pragma once
// PAM authenticator for the unlock gate. Verifies a password against the
// system's "fbtop" PAM service (see packaging/pam.fbtop → /etc/pam.d/fbtop,
// which includes system-auth). Runs auth + account phases only; never opens
// a session (avoids pam_systemd side effects). Blocking, so callers keep the
// call short, v1 runs it inline on Enter; a worker thread is the later
// refinement the design notes.
#include <string>

namespace sec {

// Returns true only on full PAM_SUCCESS of both authenticate and acct_mgmt.
// The password is used and not retained.
bool pamAuthenticate(const std::string& user, const std::string& password);

} // namespace sec
