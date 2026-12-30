#include "check.hpp"
#include "daemon.hpp"

#include <chrono>
#include <expected>
#include <iostream>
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
    }
    void set_locked(bool locked) override { hint = locked; }

    int inhibits = 0;
    int releases = 0;
    bool held = false;
    bool hint = false;
    std::string last_what;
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

void test_sleep_does_not_drop_shutdown_only_inhibitor()
{
    FakeLogin1 login;
    latch::Config config;
    config.logind.inhibit_sleep = false;
    config.logind.inhibit_shutdown = true;
    latch::SessionDaemon daemon(config, login, [] {});
    CHECK(login.held);
    CHECK(login.last_what == "shutdown");
    daemon.on_prepare_sleep(true, false);
    CHECK(login.held);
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
    int unlocks = 0;
    daemon.set_unlock_child([&] { ++unlocks; });
    daemon.on_lock_request();
    daemon.on_child_ready();
    CHECK(daemon.locked());
    daemon.on_unlock_signal();
    CHECK(daemon.locked());
    CHECK(unlocks == 0);

    config.logind.honor_unlock_signal = true;
    latch::SessionDaemon open(config, login, [] {});
    open.set_unlock_child([&] { ++unlocks; });
    open.on_lock_request();
    open.on_child_ready();
    open.on_unlock_signal();
    CHECK(!open.locked());
    CHECK(unlocks == 1);
    CHECK(!login.hint);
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
    CHECK(latch::control_reply(daemon, "status") == "OK starting\n");
    daemon.on_child_ready();
    CHECK(latch::control_reply(daemon, "status") == "OK locked 0\n");
    CHECK(latch::control_reply(daemon, "nope") == "ERR unknown\n");
    CHECK(latch::control_reply(daemon, "reload") == "ERR reload unavailable\n");
}

void test_child_exit_and_crash_respawn()
{
    FakeLogin1 login;
    int spawned = 0;
    latch::Config config;
    auto now = std::chrono::steady_clock::time_point{};
    latch::SessionDaemon daemon(config, login, [&] { ++spawned; }, [&] { return now; });
    daemon.on_lock_request();
    CHECK(daemon.starting());
    CHECK(!daemon.locked());
    daemon.on_child_ready();
    CHECK(daemon.locked());
    now += std::chrono::seconds(9);
    CHECK(latch::control_reply(daemon, "status\n") == "OK locked 9\n");

    // Abnormal crash while locked: compositor keeps lock, daemon must respawn
    // and must NOT clear LockedHint.
    CHECK(daemon.on_child_exited(false, false));
    CHECK(daemon.locked());
    CHECK(login.hint);

    // Fatal compositor exit (e.g. compositor gone) stops respawn and clears state.
    CHECK(!daemon.on_child_exited(false, true));
    CHECK(!daemon.locked());
    CHECK(!login.hint);

    // Normal lock + clean unlock clears state and allows locking again.
    daemon.on_lock_request();
    CHECK(spawned == 2);
    daemon.on_child_ready();
    CHECK(!daemon.on_child_exited(true, false));
    CHECK(!daemon.locked());
    CHECK(!login.hint);
    daemon.on_lock_request();
    CHECK(spawned == 3);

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
    test_sleep_does_not_drop_shutdown_only_inhibitor();
    test_resume_respawns();
    test_unlock_signal_is_ignored();
    test_control_lines();
    test_child_exit_and_crash_respawn();
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
