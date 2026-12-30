#include "auth.hpp"

#include "auth_test.hpp"
#include "secret.hpp"

#include <security/pam_appl.h>

#include <pwd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace latch {
namespace {

struct Conversation {
    SecretBuffer password;
    std::string error_msg;
    std::string info_msg;
};

void free_responses(pam_response* responses, int count)
{
    if (responses == nullptr) {
        return;
    }
    for (int i = 0; i < count; ++i) {
        if (responses[i].resp != nullptr) {
            explicit_bzero(responses[i].resp, std::strlen(responses[i].resp));
            free(responses[i].resp);
            responses[i].resp = nullptr;
        }
    }
    free(responses);
}

bool lookup_user_real(std::string& name)
{
    constexpr std::size_t kMaxPasswdBuf = 1024 * 1024;
    std::vector<char> buf(1024);
    passwd storage{};
    passwd* result = nullptr;
    while (true) {
        const int rc = getpwuid_r(geteuid(), &storage, buf.data(), buf.size(), &result);
        if (rc == ERANGE) {
            if (buf.size() >= kMaxPasswdBuf) {
                return false;
            }
            buf.resize(buf.size() * 2);
            continue;
        }
        if (rc != 0 || result == nullptr || result->pw_name == nullptr || result->pw_name[0] == '\0') {
            return false;
        }
        name = result->pw_name;
        return true;
    }
}

const PamCalls kRealCalls{
    pam_start, pam_authenticate, pam_acct_mgmt, pam_setcred, pam_end, pam_strerror, lookup_user_real,
};

std::string sanitize_pam_text(const char* raw)
{
    if (raw == nullptr) {
        return {};
    }
    std::string out;
    out.reserve(128);
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(raw); *p != '\0' && out.size() < 200; ++p) {
        if (*p == '\n' || *p == '\r' || *p == '\t') {
            if (!out.empty() && out.back() != ' ') {
                out.push_back(' ');
            }
        } else if (*p >= 0x20 && *p != 0x7f) {
            out.push_back(static_cast<char>(*p));
        }
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

} // namespace

int pam_conversation(int count, const pam_message** messages, pam_response** responses, void* data)
{
    auto* conversation = static_cast<Conversation*>(data);
    if (count <= 0 || messages == nullptr || responses == nullptr || conversation == nullptr) {
        return PAM_CONV_ERR;
    }
    *responses = nullptr;
    auto* allocated = static_cast<pam_response*>(calloc(static_cast<size_t>(count), sizeof(pam_response)));
    if (allocated == nullptr) {
        return PAM_BUF_ERR;
    }
    for (int i = 0; i < count; ++i) {
        if (messages[i] == nullptr) {
            free_responses(allocated, i);
            return PAM_CONV_ERR;
        }
        const int style = messages[i]->msg_style;
        if (style == PAM_ERROR_MSG) {
            if (auto clean = sanitize_pam_text(messages[i]->msg); !clean.empty()) {
                conversation->error_msg = std::move(clean);
            }
            continue;
        }
        if (style == PAM_TEXT_INFO) {
            if (auto clean = sanitize_pam_text(messages[i]->msg); !clean.empty()) {
                conversation->info_msg = std::move(clean);
            }
            continue;
        }
        if (style != PAM_PROMPT_ECHO_OFF) {
            free_responses(allocated, i);
            return PAM_CONV_ERR;
        }
        const auto secret = conversation->password.view();
        allocated[i].resp = static_cast<char*>(malloc(secret.size() + 1));
        if (allocated[i].resp == nullptr) {
            free_responses(allocated, i);
            return PAM_BUF_ERR;
        }
        if (!secret.empty()) {
            std::memcpy(allocated[i].resp, secret.data(), secret.size());
        }
        allocated[i].resp[secret.size()] = '\0';
    }
    *responses = allocated;
    return PAM_SUCCESS;
}

AuthResult authenticate_with(const PamCalls& calls,
                             const std::string& service,
                             std::string_view password,
                             bool reject_empty)
{
    AuthResult result;
    if (reject_empty && password.empty()) {
        result.message = "empty password";
        return result;
    }
    if (!valid_pam_service_name(service)) {
        result.message = "invalid pam service";
        result.has_detail = true;
        return result;
    }
    std::string user;
    if (calls.lookup_user == nullptr || !calls.lookup_user(user)) {
        result.message = "cannot resolve current user";
        result.has_detail = true;
        return result;
    }
    Conversation conversation;
    if (!password.empty() && !conversation.password.append_utf8(password)) {
        result.message = "password is too long";
        result.has_detail = true;
        return result;
    }
    pam_conv conv{pam_conversation, &conversation};
    pam_handle_t* handle = nullptr;
    const int started = calls.start(service.c_str(), user.c_str(), &conv, &handle);
    if (started != PAM_SUCCESS) {
        if (handle != nullptr && calls.end != nullptr) {
            calls.end(handle, started);
        }
        result.message = "pam_start failed";
        result.has_detail = true;
        return result;
    }
    const int authenticated = calls.authenticate(handle, 0);
    conversation.password.wipe();
    int account = PAM_SUCCESS;
    if (authenticated == PAM_SUCCESS) {
        account = calls.acct(handle, 0);
    }
    // PAM_NEW_AUTHTOK_REQD means the password has expired and should be changed,
    // not that the account is disabled. A screen locker cannot run pam_chauthtok,
    // so refusing unlock here would permanently lock the user out of their session.
    const bool account_ok = (account == PAM_SUCCESS || account == PAM_NEW_AUTHTOK_REQD);
    if (authenticated == PAM_SUCCESS && account_ok) {
        calls.setcred(handle, PAM_REINITIALIZE_CRED);
        result.ok = true;
    } else {
        const int err = authenticated != PAM_SUCCESS ? authenticated : account;
        if (!conversation.error_msg.empty()) {
            result.message = conversation.error_msg;
            result.has_detail = true;
        } else if (!conversation.info_msg.empty() && err != PAM_AUTH_ERR) {
            result.message = conversation.info_msg;
            result.has_detail = true;
        } else {
            const char* text = calls.strerror != nullptr ? calls.strerror(handle, err) : nullptr;
            result.message = text != nullptr ? text : "authentication failed";
            // Ordinary PAM_AUTH_ERR lets the UI show ui.fail_text; specific account/lockout
            // errors surface the PAM diagnostic so the user knows why unlock was denied.
            result.has_detail = (err != PAM_AUTH_ERR && err != PAM_CRED_INSUFFICIENT);
        }
    }
    const int status = result.ok ? PAM_SUCCESS : (authenticated != PAM_SUCCESS ? authenticated : account);
    calls.end(handle, status);
    return result;
}

AuthResult authenticate_user(const std::string& service, std::string_view password, bool reject_empty)
{
    return authenticate_with(kRealCalls, service, password, reject_empty);
}

} // namespace latch
