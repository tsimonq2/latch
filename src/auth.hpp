#pragma once

#include "compiler.hpp"

#include <string>
#include <string_view>

namespace latch {

struct AuthResult {
    bool ok = false;
    // Safe to show. Never the password.
    std::string message;
    // True when message carries specific guidance (e.g. from PAM_ERROR_MSG,
    // account expiration, or lockout) rather than a generic auth failure.
    bool has_detail = false;
};

inline bool valid_pam_service_name(std::string_view service)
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

// PAM service `service`, as the current user. An empty password is refused
// before PAM when reject_empty is set.
AuthResult authenticate_user(const std::string& service, std::string_view password, bool reject_empty);

} // namespace latch
