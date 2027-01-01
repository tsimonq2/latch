// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#pragma once

#include "compiler.hpp"

#include <string>
#include <string_view>

namespace latch {

struct AuthResult {
    bool ok = false;
    // Safe to show. Never the password.
    std::string message;
};

// PAM service `service`, as the current user. An empty password is refused
// before PAM when reject_empty is set.
AuthResult authenticate_user(const std::string& service, std::string_view password, bool reject_empty);

bool valid_pam_service_name(std::string_view service);
bool pam_service_present(std::string_view service);
bool pam_service_present_at(std::string_view service, std::string_view wrapper_dir, std::string_view pam_d,
                            std::string_view pam_lib, std::string_view pam_conf);

} // namespace latch
