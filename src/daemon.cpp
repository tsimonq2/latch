// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "daemon.hpp"

#include <iostream>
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
    if (saw_ready_ || awaiting_ready_ || respawn_capped_) {
        return;
    }
    ++spawns_;
    if (!locked_) {
        locked_since_ = clock_();
    }
    locked_ = true;
    saw_ready_ = false;
    awaiting_ready_ = true;
    if (spawn_) {
        spawn_();
    }
}

void SessionDaemon::on_prepare(bool starting, bool child_alive, bool enabled, bool relock)
{
    if (starting) {
        if (!enabled) {
            drop();
            return;
        }
        if (child_alive && saw_ready_) {
            drop();
            return;
        }
        if (child_alive && !saw_ready_) {
            release_pending_ = true;
            return;
        }
        if (recovering_ || locked_) {
            release_pending_ = true;
            spawn_if_needed();
            return;
        }
        locked_ = false;
        saw_ready_ = false;
        awaiting_ready_ = false;
        release_pending_ = true;
        spawn_if_needed();
        return;
    }
    release_pending_ = false;
    if (wants_inhibit()) {
        acquire();
    }
    if (!child_alive) {
        if (recovering_ || locked_) {
            if (relock && config_.logind.relock_on_resume) {
                spawn_if_needed();
            }
            return;
        }
        locked_ = false;
        saw_ready_ = false;
        awaiting_ready_ = false;
        if (relock && config_.logind.relock_on_resume) {
            spawn_if_needed();
        }
    }
}

void SessionDaemon::on_prepare_sleep(bool sleeping, bool child_alive)
{
    on_prepare(sleeping, child_alive, config_.logind.inhibit_sleep, true);
}

void SessionDaemon::on_prepare_shutdown(bool shutting_down, bool child_alive)
{
    on_prepare(shutting_down, child_alive, config_.logind.inhibit_shutdown, false);
}

void SessionDaemon::on_child_adopted(std::chrono::seconds age)
{
    locked_ = true;
    saw_ready_ = true;
    awaiting_ready_ = false;
    recovering_ = false;
    locked_since_ = clock_() - (age.count() > 0 ? age : std::chrono::seconds(0));
    if (release_pending_) {
        drop();
        release_pending_ = false;
    }
}

void SessionDaemon::on_child_ready()
{
    saw_ready_ = true;
    awaiting_ready_ = false;
    recovering_ = false;
    locked_ = true;
    if (release_pending_) {
        drop();
        release_pending_ = false;
    }
    login_.set_locked(true);
}

void SessionDaemon::on_child_exited()
{
    const bool was_covered = saw_ready_;
    locked_ = false;
    saw_ready_ = false;
    awaiting_ready_ = false;
    crash_respawns_.clear();
    respawn_capped_ = false;
    if (was_covered) {
        login_.set_locked(false);
    }
}

void SessionDaemon::on_spawn_failed()
{
    awaiting_ready_ = false;
}

void SessionDaemon::set_recovering(bool recovering)
{
    recovering_ = recovering;
}

bool SessionDaemon::on_child_crashed()
{
    if (!locked_ && !saw_ready_) {
        return false;
    }
    locked_ = true;
    saw_ready_ = false;
    awaiting_ready_ = false;
    const auto now = clock_();
    const auto window = std::chrono::seconds(10);
    std::erase_if(crash_respawns_, [&](const auto& when) { return now - when > window; });
    if (crash_respawns_.size() >= 5) {
        if (!respawn_capped_) {
            std::cerr << "latch: locker crashed too often; not respawning\n";
            respawn_capped_ = true;
        }
        return false;
    }
    respawn_capped_ = false;
    crash_respawns_.push_back(now);
    return true;
}

void SessionDaemon::on_ready_timeout()
{
    if (release_pending_) {
        std::cerr << "latch: screen was not covered before sleep; releasing sleep delay\n";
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
    if (!config_.logind.honor_unlock_signal || (!locked_ && !saw_ready_)) {
        return;
    }
    if (unlock_child_) {
        unlock_child_();
    }
}

void SessionDaemon::set_unlock_child(UnlockChild unlock_child)
{
    unlock_child_ = std::move(unlock_child);
}

void SessionDaemon::set_reload(Reload reload)
{
    reload_ = std::move(reload);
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
        if (saw_ready_) {
            return "OK\n";
        }
        on_lock_request();
        return "WAIT\n";
    }
    if (line == "status") {
        if (recovering_ && !saw_ready_) {
            return "OK recovering\n";
        }
        if ((awaiting_ready_ || locked_) && !saw_ready_) {
            return "OK starting\n";
        }
        if (saw_ready_) {
            const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(clock_() - locked_since_).count();
            return "OK locked " + std::to_string(seconds < 0 ? 0 : seconds) + "\n";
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
    return locked_;
}

bool SessionDaemon::covered() const
{
    return saw_ready_;
}

const Config& SessionDaemon::config() const
{
    return config_;
}

bool SessionDaemon::release_pending() const
{
    return release_pending_;
}

std::string control_reply(SessionDaemon& daemon, std::string_view line)
{
    return daemon.on_line(line);
}

} // namespace latch
