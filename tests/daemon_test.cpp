// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "check.hpp"
#include "daemon.hpp"

#include <chrono>
#include <expected>
#include <iostream>
#include <vector>
#include <string>
#include <string_view>

namespace {

class FakeLogin1 : public latch::Login1 {
public:
    bool inhibit(std::string_view what) override
    {
        ++inhibits;
        held = true;
        last_what = std::string(what);
        return true;
    }
    void release() override
    {
        ++releases;
        held = false;
        order.push_back("release");
    }
    void set_locked(bool locked) override
    {
        hint = locked;
        order.push_back(locked ? "hint-true" : "hint-false");
    }

    int inhibits = 0;
    int releases = 0;
    bool held = false;
    bool hint = false;
    std::string last_what;
    std::vector<std::string> order;
};

void test_sleep_waits_for_ready()
{
    FakeLogin1 login;
    int spawned = 0;
    latch::Config config;
    latch::SessionDaemon daemon(config, login, [&] { ++spawned; });
    CHECK(login.held);
    daemon.on_prepare_sleep(true, false);
    CHECK(spawned == 1);
    CHECK(login.held);
    daemon.on_child_ready();
    CHECK(!login.held);
    CHECK(login.releases == 1);
    CHECK(login.hint);
    CHECK(login.order.size() >= 2);
    CHECK(login.order[login.order.size() - 2] == "release");
    CHECK(login.order.back() == "hint-true");
    daemon.on_prepare_sleep(false, true);
    CHECK(login.held);
    CHECK(spawned == 1);
    daemon.on_prepare_sleep(true, false);
    daemon.on_ready_timeout();
    CHECK(!login.held);
}

void test_resume_respawns()
{
    FakeLogin1 login;
    int spawned = 0;
    latch::Config config;
    latch::SessionDaemon daemon(config, login, [&] { ++spawned; });
    daemon.on_prepare_sleep(false, false);
    CHECK(spawned == 1);
}

void test_unlock_signal_is_ignored()
{
    FakeLogin1 login;
    latch::Config config;
    latch::SessionDaemon daemon(config, login, [] {});
    daemon.on_lock_request();
    CHECK(daemon.locked());
    daemon.on_unlock_signal();
    CHECK(daemon.locked());
    config.logind.honor_unlock_signal = true;
    latch::SessionDaemon open(config, login, [] {});
    bool asked = false;
    open.set_unlock_child([&] { asked = true; });
    open.on_lock_request();
    open.on_child_ready();
    open.on_unlock_signal();
    CHECK(asked);
    CHECK(open.locked());
    open.on_child_exited();
    CHECK(!open.locked());
}

void test_control_lines()
{
    FakeLogin1 login;
    latch::Config config;
    latch::SessionDaemon daemon(config, login, [] {});
    CHECK(latch::control_reply(daemon, "status\n") == "OK unlocked\n");
    CHECK(latch::control_reply(daemon, "lock") == "WAIT\n");
    CHECK(!daemon.covered());
    CHECK(latch::control_reply(daemon, "status") == "OK starting\n");
    CHECK(daemon.spawns() == 1);
    CHECK(latch::control_reply(daemon, "lock\n") == "WAIT\n");
    CHECK(daemon.spawns() == 1);
    daemon.on_child_ready();
    CHECK(daemon.covered());
    CHECK(latch::control_reply(daemon, "lock") == "OK\n");
    CHECK(daemon.spawns() == 1);
    CHECK(latch::control_reply(daemon, "status") == "OK locked 0\n");
    CHECK(latch::control_reply(daemon, "nope") == "ERR unknown\n");
    CHECK(latch::control_reply(daemon, "reload") == "ERR reload unavailable\n");
}

void test_crash_respawns_and_stays_locked()
{
    FakeLogin1 login;
    int spawned = 0;
    latch::Config config;
    auto now = std::chrono::steady_clock::time_point{};
    latch::SessionDaemon daemon(config, login, [&] { ++spawned; }, [&] { return now; });
    daemon.on_lock_request();
    daemon.on_child_ready();
    CHECK(daemon.locked());
    CHECK(daemon.covered());
    CHECK(login.hint);
    CHECK(daemon.on_child_crashed());
    CHECK(daemon.locked());
    CHECK(!daemon.covered());
    CHECK(login.hint);
    daemon.set_recovering(true);
    CHECK(latch::control_reply(daemon, "status") == "OK recovering\n");
    daemon.on_lock_request();
    CHECK(spawned == 2);

    for (int i = 0; i < 4; ++i) {
        CHECK(daemon.on_child_crashed());
        now += std::chrono::seconds(1);
    }
    CHECK(!daemon.on_child_crashed());
    CHECK(daemon.locked());
    CHECK(login.hint);

    now += std::chrono::seconds(11);
    CHECK(daemon.on_child_crashed());
    CHECK(daemon.locked());
}

void test_cancel_keeps_recovery_locked()
{
    FakeLogin1 login;
    int spawned = 0;
    latch::Config config;
    latch::SessionDaemon daemon(config, login, [&] { ++spawned; });
    daemon.on_lock_request();
    daemon.on_child_ready();
    CHECK(daemon.on_child_crashed());
    daemon.set_recovering(true);
    const int before = spawned;
    daemon.on_prepare_shutdown(false, false);
    CHECK(daemon.locked());
    CHECK(daemon.spawns() >= before);
    config.logind.relock_on_resume = false;
    latch::SessionDaemon resume(config, login, [&] { ++spawned; });
    resume.on_lock_request();
    resume.on_child_ready();
    CHECK(resume.on_child_crashed());
    resume.set_recovering(true);
    resume.on_prepare_sleep(false, false);
    CHECK(resume.locked());
}

void test_lock_request_honors_crash_budget()
{
    FakeLogin1 login;
    int spawned = 0;
    latch::Config config;
    auto now = std::chrono::steady_clock::time_point{};
    latch::SessionDaemon daemon(config, login, [&] { ++spawned; }, [&] { return now; });
    daemon.on_lock_request();
    daemon.on_child_ready();
    for (int i = 0; i < 5; ++i) {
        CHECK(daemon.on_child_crashed());
        now += std::chrono::seconds(1);
    }
    CHECK(!daemon.on_child_crashed());
    const int before = daemon.spawns();
    daemon.on_lock_request();
    daemon.on_lock_request();
    CHECK(daemon.spawns() == before);
    CHECK(daemon.locked());
}

void test_failed_locker_keeps_locked_hint()
{
    FakeLogin1 login;
    login.hint = true;
    latch::Config config;
    latch::SessionDaemon daemon(config, login, [] {});
    daemon.on_lock_request();
    CHECK(!daemon.covered());
    daemon.on_child_exited();
    CHECK(login.hint);
}

void test_lock_age_survives_replacement()
{
    FakeLogin1 login;
    latch::Config config;
    auto now = std::chrono::steady_clock::time_point{};
    latch::SessionDaemon daemon(config, login, [] {}, [&] { return now; });
    daemon.on_lock_request();
    daemon.on_child_ready();
    now += std::chrono::seconds(80);
    CHECK(daemon.on_child_crashed());
    daemon.set_recovering(true);
    daemon.on_lock_request();
    daemon.on_child_ready();
    CHECK(latch::control_reply(daemon, "status") == "OK locked 80\n");
}

void test_child_exit_unlocks()
{
    FakeLogin1 login;
    int spawned = 0;
    latch::Config config;
    auto now = std::chrono::steady_clock::time_point{};
    latch::SessionDaemon daemon(config, login, [&] { ++spawned; }, [&] { return now; });
    daemon.on_lock_request();
    CHECK(daemon.locked());
    CHECK(!daemon.covered());
    daemon.on_child_ready();
    CHECK(daemon.covered());
    now += std::chrono::seconds(9);
    CHECK(latch::control_reply(daemon, "status\n") == "OK locked 9\n");
    daemon.on_child_exited();
    CHECK(!daemon.locked());
    CHECK(!daemon.covered());
    CHECK(!login.hint);
    daemon.on_lock_request();
    CHECK(spawned == 2);

    daemon.set_reload([&]() -> std::expected<latch::Config, std::string> {
        latch::Config next = config;
        next.logind.inhibit_sleep = false;
        next.logind.inhibit_shutdown = false;
        return next;
    });
    CHECK(latch::control_reply(daemon, "reload\r\n") == "OK\n");
    CHECK(!login.held);
}

} // namespace

int main()
{
    test_sleep_waits_for_ready();
    test_resume_respawns();
    test_unlock_signal_is_ignored();
    test_control_lines();
    test_crash_respawns_and_stays_locked();
    test_cancel_keeps_recovery_locked();
    test_lock_request_honors_crash_budget();
    test_failed_locker_keeps_locked_hint();
    test_lock_age_survives_replacement();
    test_child_exit_unlocks();
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
