#include "auth.hpp"

#include <security/pam_appl.h>

#include <pwd.h>
#include <unistd.h>

#include <cstring>
#include <string>

namespace latch {
namespace {

struct Conversation {
    std::string password;
};

int converse(int count, const pam_message** messages, pam_response** responses, void* data)
{
    auto* conversation = static_cast<Conversation*>(data);
    if (count <= 0 || messages == nullptr || responses == nullptr) {
        return PAM_CONV_ERR;
    }
    *responses = static_cast<pam_response*>(calloc(static_cast<size_t>(count), sizeof(pam_response)));
    if (*responses == nullptr) {
        return PAM_BUF_ERR;
    }
    for (int i = 0; i < count; ++i) {
        const int style = messages[i]->msg_style;
        if (style == PAM_PROMPT_ECHO_OFF || style == PAM_PROMPT_ECHO_ON) {
            (*responses)[i].resp = strdup(conversation->password.c_str());
        } else {
            (*responses)[i].resp = strdup("");
        }
        if ((*responses)[i].resp == nullptr) {
            return PAM_BUF_ERR;
        }
    }
    return PAM_SUCCESS;
}

void wipe(std::string& text)
{
    if (!text.empty()) {
        explicit_bzero(text.data(), text.size());
        text.clear();
    }
}

} // namespace

AuthResult authenticate_user(const std::string& service, std::string_view password, bool reject_empty)
{
    AuthResult result;
    if (reject_empty && password.empty()) {
        result.message = "empty password";
        return result;
    }
    Conversation conversation;
    conversation.password.assign(password.begin(), password.end());
    const passwd* entry = getpwuid(geteuid());
    const char* user = entry && entry->pw_name ? entry->pw_name : "root";
    pam_conv conv{converse, &conversation};
    pam_handle_t* handle = nullptr;
    const int started = pam_start(service.c_str(), user, &conv, &handle);
    if (started != PAM_SUCCESS) {
        wipe(conversation.password);
        result.message = "pam_start failed";
        return result;
    }
    const int authenticated = pam_authenticate(handle, 0);
    int account = PAM_SUCCESS;
    if (authenticated == PAM_SUCCESS) {
        account = pam_acct_mgmt(handle, 0);
    }
    if (authenticated == PAM_SUCCESS && account == PAM_SUCCESS) {
        pam_setcred(handle, PAM_ESTABLISH_CRED);
        result.ok = true;
    } else {
        result.message = pam_strerror(handle, authenticated != PAM_SUCCESS ? authenticated : account);
    }
    pam_end(handle, result.ok ? PAM_SUCCESS : authenticated);
    wipe(conversation.password);
    return result;
}

} // namespace latch
