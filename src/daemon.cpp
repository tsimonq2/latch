#include "daemon.hpp"

namespace latch {

SessionDaemon::SessionDaemon(Config config, Login1& login, Spawn spawn)
    : config_(std::move(config))
    , login_(login)
    , spawn_(std::move(spawn))
{
    if (config_.logind.inhibit_sleep || config_.logind.inhibit_shutdown) {
        holding_ = login_.inhibit();
    }
}

void SessionDaemon::spawn_if_needed()
{
    if (locked_) {
        return;
    }
    ++spawns_;
    locked_ = true;
    locked_for_ = 0;
    saw_ready_ = false;
    if (spawn_) {
        spawn_();
    }
}

void SessionDaemon::on_prepare_sleep(bool sleeping, bool child_alive)
{
    if (sleeping) {
        if (child_alive || locked_) {
            if (holding_) {
                login_.release();
                holding_ = false;
            }
            return;
        }
        release_pending_ = true;
        spawn_if_needed();
        return;
    }
    if (!holding_ && (config_.logind.inhibit_sleep || config_.logind.inhibit_shutdown)) {
        holding_ = login_.inhibit();
    }
    if (config_.logind.relock_on_resume && !child_alive && !locked_) {
        spawn_if_needed();
    }
}

void SessionDaemon::on_child_ready()
{
    saw_ready_ = true;
    locked_ = true;
    login_.set_locked(true);
    if (release_pending_ && holding_) {
        login_.release();
        holding_ = false;
        release_pending_ = false;
    }
}

void SessionDaemon::on_ready_timeout()
{
    if (release_pending_ && holding_) {
        login_.release();
        holding_ = false;
        release_pending_ = false;
    }
}

void SessionDaemon::on_lock_request()
{
    spawn_if_needed();
}

void SessionDaemon::on_unlock_signal()
{
    if (config_.logind.honor_unlock_signal) {
        locked_ = false;
        login_.set_locked(false);
    }
}

std::string SessionDaemon::on_line(std::string_view line)
{
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.remove_suffix(1);
    }
    if (line == "lock") {
        on_lock_request();
        return "OK\n";
    }
    if (line == "status") {
        if (locked_) {
            return "OK locked " + std::to_string(locked_for_) + "\n";
        }
        return "OK unlocked\n";
    }
    if (line == "reload") {
        return "OK\n";
    }
    return "ERR unknown\n";
}

int SessionDaemon::spawns() const
{
    return spawns_;
}

bool SessionDaemon::locked() const
{
    return locked_;
}

std::string control_reply(SessionDaemon& daemon, std::string_view line)
{
    return daemon.on_line(line);
}

} // namespace latch
