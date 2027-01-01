// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#pragma once

// Test seam for authenticate_user. Production code uses the PAM functions
// directly. Tests pass fakes so the conversation and the fail-closed user
// lookup can run without a PAM stack.

#include "auth.hpp"

#include <security/pam_appl.h>

#include <string>

namespace latch {

struct PamCalls {
    int (*start)(const char* service, const char* user, const pam_conv* conv, pam_handle_t** handle) = nullptr;
    int (*authenticate)(pam_handle_t* handle, int flags) = nullptr;
    int (*acct)(pam_handle_t* handle, int flags) = nullptr;
    int (*setcred)(pam_handle_t* handle, int flags) = nullptr;
    int (*end)(pam_handle_t* handle, int status) = nullptr;
    const char* (*strerror)(pam_handle_t* handle, int err) = nullptr;
    bool (*lookup_user)(std::string& name) = nullptr;
};

int pam_conversation(int count, const pam_message** messages, pam_response** responses, void* data);

AuthResult authenticate_with(const PamCalls& calls,
                             const std::string& service,
                             std::string_view password,
                             bool reject_empty);

} // namespace latch
