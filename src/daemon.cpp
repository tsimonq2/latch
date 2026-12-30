#include "daemon.hpp"

#include <utility>

namespace latch {
namespace {

std::string one_line(std::string text)
{
    for (char& c : text) {
        if (c == '\n' || c == '\r') {
            c = ' ';
        }
    }
    return text;
}

} // namespace

SessionDaemon::SessionDaemon(Config config, Login1& login, Spawn spawn, Clock clock)
    : config_(std::move(config))
    , login_(login)
    , spawn_(std::move(spawn))
    , clock_(std::move(clock))
{
    if (!clock_) {
        clock_ = [] { return std::chrono::steady_clock::now(); };
    }
    if (wants_inhibit()) {
        acquire();
    }
}

std::string SessionDaemon::inhibit_what() const
{
    const bool sleep = config_.logind.inhibit_sleep;
    const bool shutdown = config_.logind.inhibit_shutdown;
    if (sleep && shutdown) {
        return "sleep:shutdown";
    }
    if (sleep) {
        return "sleep";
    }
    if (shutdown) {
        return "shutdown";
    }
    return {};
}

bool SessionDaemon::wants_inhibit() const
{
    return !inhibit_what().empty();
}

void SessionDaemon::acquire()
{
    const auto what = inhibit_what();
    if (what.empty()) {
        return;
    }
    if (holding_ && held_what_ == what) {
        return;
    }
    if (holding_) {
        login_.release();
        holding_ = false;
        held_what_.clear();
    }
    holding_ = login_.inhibit(what);
    if (holding_) {
        held_what_ = what;
    }
}

void SessionDaemon::drop()
{
    if (!holding_) {
        return;
    }
    login_.release();
    holding_ = false;
    held_what_.clear();
}

void SessionDaemon::spawn_if_needed()
{
    if (saw_ready_ || starting_) {
        return;
    }
    ++spawns_;
    starting_ = true;
    saw_ready_ = false;
    if (spawn_) {
        spawn_();
    }
}

void SessionDaemon::on_prepare(bool starting, bool child_alive, bool enabled, bool relock, std::string_view kind)
{
    if (starting) {
        if (!enabled) {
            // Only drop if we actually hold an inhibitor covering this event;
            // e.g. do not drop a shutdown-only inhibitor on PrepareForSleep.
            if (holding_ && held_what_.find(kind) != std::string::npos) {
                drop();
            }
            return;
        }
        if (child_alive && saw_ready_) {
            drop();
            return;
        }
        if (child_alive && starting_) {
            release_pending_ = true;
            return;
        }
        starting_ = false;
        saw_ready_ = false;
        release_pending_ = true;
        spawn_if_needed();
        return;
    }
    release_pending_ = false;
    if (wants_inhibit()) {
        acquire();
    }
    if (!child_alive) {
        starting_ = false;
        saw_ready_ = false;
        if (compositor_locked_ || (relock && config_.logind.relock_on_resume)) {
            spawn_if_needed();
        }
    }
}

void SessionDaemon::on_prepare_sleep(bool sleeping, bool child_alive)
{
    on_prepare(sleeping, child_alive, config_.logind.inhibit_sleep, true, "sleep");
}

void SessionDaemon::on_prepare_shutdown(bool shutting_down, bool child_alive)
{
    on_prepare(shutting_down, child_alive, config_.logind.inhibit_shutdown, false, "shutdown");
}

void SessionDaemon::on_child_ready()
{
    const bool already_locked = compositor_locked_;
    starting_ = false;
    saw_ready_ = true;
    compositor_locked_ = true;
    if (!already_locked) {
        locked_since_ = clock_();
    }
    login_.set_locked(true);
    if (release_pending_) {
        drop();
        release_pending_ = false;
    }
}

bool SessionDaemon::on_child_exited(bool clean_exit, bool fatal_compositor)
{
    starting_ = false;
    saw_ready_ = false;
    if (!clean_exit && !fatal_compositor && compositor_locked_) {
        // The locker crashed while the compositor is still holding the lock.
        // Keep LockedHint true and tell the runtime to respawn a fresh locker.
        return true;
    }
    const bool was_locked = compositor_locked_;
    compositor_locked_ = false;
    if (was_locked) {
        login_.set_locked(false);
    }
    if (release_pending_) {
        drop();
        release_pending_ = false;
    }
    return false;
}

void SessionDaemon::on_ready_timeout()
{
    if (release_pending_) {
        drop();
        release_pending_ = false;
    }
}

void SessionDaemon::on_spawn_timeout()
{
    starting_ = false;
    saw_ready_ = false;
    if (release_pending_) {
        drop();
        release_pending_ = false;
    }
}

void SessionDaemon::on_lock_request()
{
    spawn_if_needed();
}

void SessionDaemon::on_unlock_signal()
{
    if (!config_.logind.honor_unlock_signal) {
        return;
    }
    const bool active = starting_ || saw_ready_ || compositor_locked_;
    starting_ = false;
    saw_ready_ = false;
    compositor_locked_ = false;
    if (active && unlock_child_) {
        unlock_child_();
    }
    if (active) {
        login_.set_locked(false);
    }
}

void SessionDaemon::set_reload(Reload reload)
{
    reload_ = std::move(reload);
}

void SessionDaemon::set_unlock_child(UnlockChild unlock_child)
{
    unlock_child_ = std::move(unlock_child);
}

void SessionDaemon::apply_config(Config next)
{
    config_ = std::move(next);
    if (release_pending_) {
        return;
    }
    if (wants_inhibit()) {
        acquire();
    } else {
        drop();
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
        if (saw_ready_ || compositor_locked_) {
            const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(clock_() - locked_since_).count();
            return "OK locked " + std::to_string(seconds < 0 ? 0 : seconds) + "\n";
        }
        if (starting_) {
            return "OK starting\n";
        }
        return "OK unlocked\n";
    }
    if (line == "reload") {
        if (!reload_) {
            return "ERR reload unavailable\n";
        }
        auto next = reload_();
        if (!next) {
            return "ERR " + one_line(next.error()) + "\n";
        }
        apply_config(std::move(*next));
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
    return saw_ready_ || compositor_locked_;
}

bool SessionDaemon::starting() const
{
    return starting_;
}

bool SessionDaemon::release_pending() const
{
    return release_pending_;
}

const Config& SessionDaemon::config() const
{
    return config_;
}

std::string control_reply(SessionDaemon& daemon, std::string_view line)
{
    return daemon.on_line(line);
}

} // namespace latch
