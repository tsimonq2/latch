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
    std::string fail_message;
    bool checking = false;
    bool caps_lock = false;
};

struct SessionRequest {
    bool require_lock = false;
    // Write one newline here once the session is actually covered.
    int ready_fd = -1;
    // Optional private pipe fd from the daemon; receiving 'U' unlocks cleanly.
    int unlock_fd = -1;
    std::function<bool(std::string_view password)> authenticate;
    // Optional richer auth hook: returns ok and fills safe diagnostic detail on failure.
    std::function<bool(std::string_view password, std::string& detail)> authenticate_detailed;
    // Optional key representing the current displayed clock/date; when set,
    // timer ticks only repaint when this value changes.
    std::function<std::string()> clock_tick_key;
    std::function<void(const PaintRequest& request, uint8_t* pixels, int stride)> paint;
    std::function<void()> on_ready;
    std::function<void()> on_unlock;
};

// Connects to WAYLAND_DISPLAY and stays there until the session unlocks,
// another locker already holds it, or the compositor has no lock protocol.
int run_session(const SessionRequest& request);

} // namespace latch
