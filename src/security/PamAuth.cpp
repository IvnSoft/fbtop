#include "security/PamAuth.h"

#include <security/pam_appl.h>

#include <cstdlib>
#include <cstring>

#include "util/Log.h"

namespace sec {
namespace {

// Feeds the stored password to any echo-off/echo-on prompt; ignores info and
// error messages (the modal renders its own state). Responses are malloc'd
// per the PAM contract, the module frees them.
int conversation(int nMsg, const struct pam_message** msg,
                 struct pam_response** resp, void* appdata) {
    if (nMsg <= 0) return PAM_CONV_ERR;
    const auto* password = static_cast<const std::string*>(appdata);
    auto* replies = static_cast<pam_response*>(std::calloc(nMsg, sizeof(pam_response)));
    if (!replies) return PAM_BUF_ERR;
    for (int i = 0; i < nMsg; ++i) {
        switch (msg[i]->msg_style) {
        case PAM_PROMPT_ECHO_OFF:
        case PAM_PROMPT_ECHO_ON:
            replies[i].resp = strdup(password->c_str());
            if (!replies[i].resp) {   // allocation failed: free all, fail cleanly
                for (int j = 0; j < i; ++j) free(replies[j].resp);
                free(replies);
                return PAM_BUF_ERR;
            }
            break;
        default:
            break;
        }
    }
    *resp = replies;
    return PAM_SUCCESS;
}

} // namespace

bool pamAuthenticate(const std::string& user, const std::string& password) {
    pam_conv conv{conversation, const_cast<std::string*>(&password)};
    pam_handle_t* pamh = nullptr;
    if (pam_start("fbtop", user.c_str(), &conv, &pamh) != PAM_SUCCESS) {
        logf("pam: pam_start failed (is /etc/pam.d/fbtop installed?)");
        return false;
    }
    // PAM_DISALLOW_NULL_AUTHTOK: with `pam_unix nullok` (the Fedora and Debian
    // default stacks) an account whose password field is empty is accepted
    // without the conversation ever being asked, so refusing an empty typed
    // string is not enough: any text would unlock. This flag makes pam_unix
    // refuse the empty password itself.
    int rc = pam_authenticate(pamh, PAM_DISALLOW_NULL_AUTHTOK);
    if (rc == PAM_SUCCESS) rc = pam_acct_mgmt(pamh, PAM_DISALLOW_NULL_AUTHTOK);
    if (rc != PAM_SUCCESS)
        logf("pam: authentication for '%s' rejected (%s)", user.c_str(),
             pam_strerror(pamh, rc));
    pam_end(pamh, rc);
    return rc == PAM_SUCCESS;
}

} // namespace sec
