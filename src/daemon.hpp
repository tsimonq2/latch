// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#pragma once

#include "compiler.hpp"
#include "config.hpp"

#include <chrono>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace latch {

class Login1 {
public:
    virtual ~Login1() = default;
    virtual bool inhibit(std::string_view what) = 0;
    virtual void release() = 0;
    virtual void set_locked(bool locked) = 0;
    virtual void emit_unlock() {}
};

// What the daemon does with sleep and lock requests. The D-Bus connection
// and the process spawn sit outside, so this can be tested on its own.
class SessionDaemon {
public:
    using Spawn = std::function<void()>;
    using Clock = std::function<std::chrono::steady_clock::time_point()>;
    using Reload = std::function<std::expected<Config, std::string>()>;
    using UnlockChild = std::function<void()>;

    SessionDaemon(Config config, Login1& login, Spawn spawn, Clock clock = {});

    void on_prepare_sleep(bool sleeping, bool child_alive);
    void on_prepare_shutdown(bool shutting_down, bool child_alive);
    void on_child_ready();
    void on_child_adopted(std::chrono::seconds age);
    void on_child_exited();
    // Crash while the session is still locked. Returns true when a replacement
    // locker should be spawned. Never marks the session unlocked.
    bool on_child_crashed();
    // A replacement could not be started. Keep the session locked so recovery
    // can retry.
    void on_spawn_failed();
    void set_recovering(bool recovering);
    void on_ready_timeout();
    void on_lock_request();
    void on_unlock_signal();
    void set_unlock_child(UnlockChild unlock_child);
    void set_reload(Reload reload);
    std::string on_line(std::string_view line);

    int spawns() const;
    bool locked() const;
    bool covered() const;
    bool release_pending() const;
    const Config& config() const;

private:
    void spawn_if_needed();
    void on_prepare(bool starting, bool child_alive, bool enabled, bool relock);
    void apply_config(Config next);
    std::string inhibit_what() const;
    bool wants_inhibit() const;
    void acquire();
    void drop();

    Config config_;
    Login1& login_;
    Spawn spawn_;
    Clock clock_;
    Reload reload_;
    UnlockChild unlock_child_;
    bool holding_ = false;
    std::string held_what_;
    bool release_pending_ = false;
    bool locked_ = false;
    std::chrono::steady_clock::time_point locked_since_{};
    int spawns_ = 0;
    bool saw_ready_ = false;
    bool awaiting_ready_ = false;
    bool recovering_ = false;
    std::vector<std::chrono::steady_clock::time_point> crash_respawns_;
    bool respawn_capped_ = false;
};

// One control line in, one line out. The line includes its trailing newline
// when the caller has one; a missing newline is still accepted.
std::string control_reply(SessionDaemon& daemon, std::string_view line);

} // namespace latch
