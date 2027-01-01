// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "auth.hpp"

#include "auth_test.hpp"
#include "secret.hpp"

#include <security/pam_appl.h>

#include <pwd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace latch {
namespace {

struct Conversation {
    SecretBuffer password;
    std::string error_msg;
    std::string info_msg;
};

void lower_ascii(std::string& text)
{
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
}

bool pam_conf_has_service(const std::filesystem::path& path, std::string_view service)
{
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        const auto start = line.find_first_not_of(" \t");
        if (start == std::string::npos || line[start] == '#') {
            continue;
        }
        const auto end = line.find_first_of(" \t", start);
        auto name = line.substr(start, end == std::string::npos ? std::string::npos : end - start);
        lower_ascii(name);
        if (name == service) {
            return true;
        }
    }
    return false;
}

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
    std::vector<char> buf(1024);
    passwd storage{};
    passwd* result = nullptr;
    while (true) {
        const int rc = getpwuid_r(geteuid(), &storage, buf.data(), buf.size(), &result);
        if (rc == ERANGE) {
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
        if (style == PAM_ERROR_MSG || style == PAM_TEXT_INFO) {
            if (messages[i]->msg != nullptr && messages[i]->msg[0] != '\0') {
                std::string text = messages[i]->msg;
                for (char& c : text) {
                    if (c == '\n' || c == '\r') {
                        c = ' ';
                    }
                }
                if (style == PAM_ERROR_MSG) {
                    conversation->error_msg = std::move(text);
                } else {
                    conversation->info_msg = std::move(text);
                }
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
        return result;
    }
    std::string user;
    if (calls.lookup_user == nullptr || !calls.lookup_user(user)) {
        result.message = "cannot resolve current user";
        return result;
    }
    Conversation conversation;
    if (!password.empty() && !conversation.password.append_utf8(password)) {
        result.message = "password is too long";
        return result;
    }
    pam_conv conv{pam_conversation, &conversation};
    pam_handle_t* handle = nullptr;
    const int started = calls.start(service.c_str(), user.c_str(), &conv, &handle);
    if (started != PAM_SUCCESS) {
        result.message = "pam_start failed";
        return result;
    }
    const int authenticated = calls.authenticate(handle, 0);
    conversation.password.wipe();
    int account = PAM_SUCCESS;
    if (authenticated == PAM_SUCCESS) {
        account = calls.acct(handle, 0);
    }
    if (authenticated == PAM_SUCCESS && (account == PAM_SUCCESS || account == PAM_NEW_AUTHTOK_REQD)) {
        calls.setcred(handle, PAM_REINITIALIZE_CRED);
        result.ok = true;
        if (account == PAM_NEW_AUTHTOK_REQD) {
            result.message = "password expired, change it after unlocking";
        }
    } else {
        const int err = authenticated != PAM_SUCCESS ? authenticated : account;
        if (!conversation.error_msg.empty()) {
            result.message = conversation.error_msg;
        } else if (!conversation.info_msg.empty()) {
            result.message = conversation.info_msg;
        } else {
            const char* text = calls.strerror != nullptr ? calls.strerror(handle, err) : nullptr;
            result.message = text != nullptr ? text : std::string();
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

bool valid_pam_service_name(std::string_view service)
{
    if (service.empty() || service == "." || service == "..") {
        return false;
    }
    for (unsigned char c : service) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
                        c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool pam_service_present_at(std::string_view service, std::string_view wrapper_dir, std::string_view pam_d,
                            std::string_view pam_lib, std::string_view pam_conf)
{
    if (!valid_pam_service_name(service)) {
        return false;
    }
    // pam_start() lowercases the service name before it looks for the file.
    std::string folded(service);
    lower_ascii(folded);
    const std::filesystem::path name{folded};
    const auto present = [](const std::filesystem::path& path) {
        std::error_code ec;
        return std::filesystem::exists(path, ec) && !ec;
    };
    if (!wrapper_dir.empty() && present(std::filesystem::path(wrapper_dir) / name)) {
        return true;
    }
    if ((!pam_d.empty() && present(std::filesystem::path(pam_d) / name)) ||
        (!pam_lib.empty() && present(std::filesystem::path(pam_lib) / name))) {
        return true;
    }
    return !pam_conf.empty() && pam_conf_has_service(pam_conf, folded);
}

bool pam_service_present(std::string_view service)
{
    const char* wrapper = std::getenv("PAM_WRAPPER_SERVICE_DIR");
    return pam_service_present_at(service, wrapper == nullptr ? "" : wrapper, "/etc/pam.d", "/usr/lib/pam.d",
                                  "/etc/pam.conf");
}

} // namespace latch
