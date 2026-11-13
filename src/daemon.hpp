#pragma once

#include "compiler.hpp"
#include "config.hpp"

#include <functional>
#include <string>
#include <string_view>

namespace latch {

class Login1 {
public:
    virtual ~Login1() = default;
    virtual bool inhibit() = 0;
    virtual void release() = 0;
    virtual void set_locked(bool locked) = 0;
};

// What the daemon does with sleep and lock requests. The D-Bus connection
// and the process spawn sit outside, so this can be tested on its own.
class SessionDaemon {
public:
    using Spawn = std::function<void()>;

    SessionDaemon(Config config, Login1& login, Spawn spawn);

    void on_prepare_sleep(bool sleeping, bool child_alive);
    void on_child_ready();
    void on_ready_timeout();
    void on_lock_request();
    void on_unlock_signal();
    std::string on_line(std::string_view line);

    int spawns() const;
    bool locked() const;

private:
    void spawn_if_needed();

    Config config_;
    Login1& login_;
    Spawn spawn_;
    bool holding_ = false;
    bool release_pending_ = false;
    bool locked_ = false;
    int locked_for_ = 0;
    int spawns_ = 0;
    bool saw_ready_ = false;
};

// One control line in, one line out. The line includes its trailing newline
// when the caller has one; a missing newline is still accepted.
std::string control_reply(SessionDaemon& daemon, std::string_view line);

} // namespace latch
