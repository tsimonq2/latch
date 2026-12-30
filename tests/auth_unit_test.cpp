#include "auth_test.hpp"
#include "check.hpp"

#include <security/pam_appl.h>

#include <cstring>
#include <iostream>
#include <string>

namespace {

struct Script {
    bool lookup_ok = true;
    int start_rc = PAM_SUCCESS;
    int auth_rc = PAM_SUCCESS;
    int acct_rc = PAM_SUCCESS;
    int setcred_flags = -1;
    int end_status = -999;
    int prompt = PAM_PROMPT_ECHO_OFF;
    const char* error_msg = nullptr;
    bool saw_password = false;
};

Script script;

bool lookup_user(std::string& name)
{
    if (!script.lookup_ok) {
        return false;
    }
    name = "ada";
    return true;
}

int pam_start(const char*, const char*, const pam_conv* conv, pam_handle_t** handle)
{
    if (script.start_rc != PAM_SUCCESS) {
        return script.start_rc;
    }
    *handle = reinterpret_cast<pam_handle_t*>(1);
    pam_message msg_prompt{script.prompt, "Password:"};
    pam_message msg_error{PAM_ERROR_MSG, script.error_msg != nullptr ? script.error_msg : ""};
    const pam_message* messages[2] = {&msg_prompt, &msg_error};
    const int count = script.error_msg != nullptr ? 2 : 1;
    pam_response* responses = nullptr;
    const int conversed = conv->conv(count, messages, &responses, conv->appdata_ptr);
    if (conversed != PAM_SUCCESS) {
        return conversed;
    }
    if (responses != nullptr && responses[0].resp != nullptr) {
        script.saw_password = std::strcmp(responses[0].resp, "secret") == 0;
        explicit_bzero(responses[0].resp, std::strlen(responses[0].resp));
        free(responses[0].resp);
    }
    free(responses);
    return PAM_SUCCESS;
}

int pam_authenticate(pam_handle_t*, int) { return script.auth_rc; }
int pam_acct(pam_handle_t*, int) { return script.acct_rc; }
int pam_setcred(pam_handle_t*, int flags)
{
    script.setcred_flags = flags;
    return PAM_SUCCESS;
}
int pam_end(pam_handle_t*, int status)
{
    script.end_status = status;
    return PAM_SUCCESS;
}
const char* pam_strerror(pam_handle_t*, int) { return "no"; }

latch::PamCalls calls()
{
    return {pam_start, pam_authenticate, pam_acct, pam_setcred, pam_end, pam_strerror, lookup_user};
}

} // namespace

int main()
{
    const auto empty = latch::authenticate_with(calls(), "latch", "", true);
    CHECK(!empty.ok);
    CHECK(empty.message == "empty password");

    const auto bad_service = latch::authenticate_with(calls(), "../latch", "secret", true);
    CHECK(!bad_service.ok);
    CHECK(bad_service.message == "invalid pam service");

    script.lookup_ok = false;
    const auto no_user = latch::authenticate_with(calls(), "latch", "secret", true);
    CHECK(!no_user.ok);
    CHECK(no_user.message == "cannot resolve current user");
    script.lookup_ok = true;

    script.prompt = PAM_PROMPT_ECHO_ON;
    const auto echo = latch::authenticate_with(calls(), "latch", "secret", true);
    CHECK(!echo.ok);
    script.prompt = PAM_PROMPT_ECHO_OFF;

    const auto ok = latch::authenticate_with(calls(), "latch", "secret", true);
    CHECK(ok.ok);
    CHECK(script.saw_password);
    CHECK(script.setcred_flags == PAM_REINITIALIZE_CRED);
    CHECK(script.end_status == PAM_SUCCESS);

    script.auth_rc = PAM_AUTH_ERR;
    const auto wrong = latch::authenticate_with(calls(), "latch", "secret", true);
    CHECK(!wrong.ok);
    CHECK(!wrong.has_detail);
    CHECK(script.end_status == PAM_AUTH_ERR);

    script.error_msg = "Account locked due to 3 failed logins";
    const auto locked_out = latch::authenticate_with(calls(), "latch", "secret", true);
    CHECK(!locked_out.ok);
    CHECK(locked_out.has_detail);
    CHECK(locked_out.message == "Account locked due to 3 failed logins");
    script.error_msg = nullptr;
    script.auth_rc = PAM_SUCCESS;

    script.acct_rc = PAM_NEW_AUTHTOK_REQD;
    const auto password_expired = latch::authenticate_with(calls(), "latch", "secret", true);
    CHECK(password_expired.ok);
    CHECK(script.end_status == PAM_SUCCESS);

    script.acct_rc = PAM_ACCT_EXPIRED;
    const auto expired = latch::authenticate_with(calls(), "latch", "secret", true);
    CHECK(!expired.ok);
    CHECK(expired.has_detail);
    CHECK(script.end_status == PAM_ACCT_EXPIRED);

    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
