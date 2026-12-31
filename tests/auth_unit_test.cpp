#include "auth_test.hpp"
#include "check.hpp"

#include <security/pam_appl.h>

#include <cstring>
#include <filesystem>
#include <fstream>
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
    const char* info_msg = nullptr;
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
    pam_message prompt{script.prompt, "Password:"};
    pam_message error{PAM_ERROR_MSG, script.error_msg != nullptr ? script.error_msg : ""};
    pam_message info{PAM_TEXT_INFO, script.info_msg != nullptr ? script.info_msg : ""};
    const pam_message* messages[3] = {&prompt, &error, &info};
    int count = 1;
    if (script.error_msg != nullptr) {
        messages[count++] = &error;
    }
    if (script.info_msg != nullptr) {
        messages[count++] = &info;
    }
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
    CHECK(!latch::valid_pam_service_name(""));
    CHECK(!latch::valid_pam_service_name("../nope"));
    CHECK(latch::valid_pam_service_name("latch"));
    CHECK(!latch::pam_service_present("latch-service-that-does-not-exist"));
    const std::string too_long(256, 'a');
    CHECK(latch::valid_pam_service_name(too_long));
    CHECK(!latch::pam_service_present(too_long));
    const auto root = make_temp_dir("latch-auth-unit-pam");
    const auto wrapper = root / "wrapper";
    const auto pam_d = root / "pam.d";
    const auto pam_lib = root / "lib-pam.d";
    const auto pam_conf = root / "pam.conf";
    std::filesystem::create_directories(wrapper);
    std::filesystem::create_directories(pam_d);
    std::filesystem::create_directories(pam_lib);
    {
        std::ofstream(wrapper / "wrap-svc") << "auth required pam_permit.so\n";
        std::ofstream(pam_d / "etc-svc") << "auth required pam_permit.so\n";
        std::ofstream(pam_lib / "lib-svc") << "auth required pam_permit.so\n";
        std::ofstream conf(pam_conf);
        conf << "# comment\nconf-svc auth required pam_permit.so\n";
    }
    CHECK(latch::pam_service_present_at("wrap-svc", wrapper.string(), pam_d.string(), pam_lib.string(),
                                        pam_conf.string()));
    CHECK(latch::pam_service_present_at("etc-svc", wrapper.string(), pam_d.string(), pam_lib.string(),
                                        pam_conf.string()));
    CHECK(latch::pam_service_present_at("lib-svc", wrapper.string(), pam_d.string(), pam_lib.string(),
                                        pam_conf.string()));
    CHECK(latch::pam_service_present_at("conf-svc", wrapper.string(), pam_d.string(), pam_lib.string(),
                                        pam_conf.string()));
    CHECK(!latch::pam_service_present_at("missing-svc", wrapper.string(), pam_d.string(), pam_lib.string(),
                                         pam_conf.string()));
    CHECK(latch::pam_service_present_at("ETC-Svc", "", pam_d.string(), "", ""));
    CHECK(latch::pam_service_present_at("Conf-SVC", "", "", "", pam_conf.string()));
    CHECK(!latch::pam_service_present_at("wrap-svc", "", pam_d.string(), pam_lib.string(), pam_conf.string()));
    std::filesystem::remove_all(root);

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
    CHECK(script.end_status == PAM_AUTH_ERR);
    CHECK(wrong.message.find("secret") == std::string::npos);

    script.error_msg = "Account locked";
    const auto locked_out = latch::authenticate_with(calls(), "latch", "secret", true);
    CHECK(!locked_out.ok);
    CHECK(locked_out.message == "Account locked");
    script.error_msg = nullptr;

    script.info_msg = "Password will expire";
    const auto informed = latch::authenticate_with(calls(), "latch", "secret", true);
    CHECK(!informed.ok);
    CHECK(informed.message == "Password will expire");
    script.info_msg = nullptr;
    script.auth_rc = PAM_SUCCESS;

    script.acct_rc = PAM_NEW_AUTHTOK_REQD;
    const auto password_expired = latch::authenticate_with(calls(), "latch", "secret", true);
    CHECK(password_expired.ok);
    CHECK(password_expired.message == "password expired, change it after unlocking");
    CHECK(script.end_status == PAM_SUCCESS);

    script.acct_rc = PAM_ACCT_EXPIRED;
    const auto expired = latch::authenticate_with(calls(), "latch", "secret", true);
    CHECK(!expired.ok);
    CHECK(script.end_status == PAM_ACCT_EXPIRED);

    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
