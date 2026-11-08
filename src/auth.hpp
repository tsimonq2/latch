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

} // namespace latch
