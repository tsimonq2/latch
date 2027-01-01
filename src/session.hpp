// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#pragma once

#include "compiler.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace latch {

struct PaintRequest {
    std::string output_name;
    int width = 0;
    int height = 0;
    int logical_width = 0;
    int logical_height = 0;
    bool show_field = false;
    bool focused = false;
    int typed = 0;
    bool failed = false;
    bool checking = false;
    bool caps_lock = false;
    std::string fail_message;
};

struct AuthReply {
    bool ok = false;
    std::string message;
};

struct SessionRequest {
    bool require_lock = false;
    // Write one newline here once the session is actually covered.
    int ready_fd = -1;
    int unlock_fd = -1;
    // Test seam: skip the auth eventfd write so the completion path is exercised.
    bool fail_auth_notify = false;
    std::function<AuthReply(std::string_view password)> authenticate;
    std::function<void(const PaintRequest& request, uint8_t* pixels, int stride)> paint;
    std::function<void()> on_ready;
    std::function<void()> on_unlock;
};

// Connects to WAYLAND_DISPLAY and stays there until the session unlocks,
// another locker already holds it, or the compositor has no lock protocol.
int run_session(const SessionRequest& request);

} // namespace latch
