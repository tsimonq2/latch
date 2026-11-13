#include "check.hpp"
#include "daemon.hpp"

#include <iostream>
#include <string>

namespace {

class FakeLogin1 : public latch::Login1 {
public:
    bool inhibit() override
    {
        ++inhibits;
        held = true;
        return true;
    }
    void release() override
    {
        ++releases;
        held = false;
    }
    void set_locked(bool locked) override { hint = locked; }

    int inhibits = 0;
    int releases = 0;
    bool held = false;
    bool hint = false;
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
    open.on_lock_request();
    open.on_unlock_signal();
    CHECK(!open.locked());
}

void test_control_lines()
{
    FakeLogin1 login;
    latch::Config config;
    latch::SessionDaemon daemon(config, login, [] {});
    CHECK(latch::control_reply(daemon, "status\n") == "OK unlocked\n");
    CHECK(latch::control_reply(daemon, "lock") == "OK\n");
    CHECK(daemon.spawns() == 1);
    CHECK(latch::control_reply(daemon, "lock\n") == "OK\n");
    CHECK(daemon.spawns() == 1);
    CHECK(latch::control_reply(daemon, "status") == "OK locked 0\n");
    CHECK(latch::control_reply(daemon, "nope") == "ERR unknown\n");
}

} // namespace

int main()
{
    test_sleep_waits_for_ready();
    test_resume_respawns();
    test_unlock_signal_is_ignored();
    test_control_lines();
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
