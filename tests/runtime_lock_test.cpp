// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "check.hpp"
#include "config.hpp"
#include "control.hpp"
#include "locker_record.hpp"
#include "runtime.hpp"

#include <QCoreApplication>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <csignal>
#include <signal.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

std::filesystem::path make_runtime_dir()
{
    char tmpl[] = "/tmp/latch-lock-test-XXXXXX";
    char* dir = mkdtemp(tmpl);
    if (dir == nullptr) {
        return {};
    }
    return dir;
}

bool wait_for_socket(const std::filesystem::path& sock)
{
    for (int i = 0; i < 100; ++i) {
        if (std::filesystem::exists(sock)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

int read_count(const std::filesystem::path& path)
{
    std::ifstream in(path);
    int count = 0;
    in >> count;
    return count;
}

bool wait_for_count(const std::filesystem::path& path, int want, std::chrono::milliseconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (read_count(path) >= want) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return read_count(path) >= want;
}

bool live_starting_record()
{
    const auto record = latch::read_locker_record();
    return record.has_value() && !record->covered && latch::record_is_live(*record);
}

// The fake locker can publish its spawn count before the daemon writes the
// starting record. Wait until that record names a live process.
bool wait_for_starting_record(std::chrono::milliseconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (live_starting_record()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (live_starting_record()) {
        return true;
    }
    std::fprintf(stderr, "timed out waiting for a live starting locker record\n");
    return false;
}

bool wait_for_status(const std::string& prefix, std::chrono::milliseconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    std::string reply;
    while (std::chrono::steady_clock::now() < deadline) {
        if (latch::ask_daemon("status", reply) && reply.rfind(prefix, 0) == 0) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::fprintf(stderr, "wanted status %s, last reply %s", prefix.c_str(), reply.c_str());
    return false;
}

pid_t start_daemon(const std::filesystem::path& locker, const std::filesystem::path& config_file = {},
                   latch::Config config = {})
{
    const pid_t pid = fork();
    if (pid != 0) {
        if (pid > 0) {
            (void)setpgid(pid, pid);
        }
        return pid;
    }
    if (setpgid(0, 0) != 0) {
        _exit(127);
    }
    if (std::getenv("FAKE_IGNORE_SIGCHLD") != nullptr) {
        std::signal(SIGCHLD, SIG_IGN);
    }
    const char* log = std::getenv("FAKE_DAEMON_LOG");
    if (freopen("/dev/null", "w", stdout) == nullptr ||
        freopen(log == nullptr ? "/dev/null" : log, "a", stderr) == nullptr) {
        _exit(127);
    }
    int argc = 1;
    char arg0[] = "runtime_lock_test";
    char* argv[] = {arg0, nullptr};
    QCoreApplication app(argc, argv);
    const char* pam = std::getenv("FAKE_PAM_SERVICE");
    const int rc = latch::run_daemon(config, {}, locker, config_file,
                                    pam == nullptr ? std::string{} : std::string(pam));
    _exit(rc);
}

void stop_daemon(pid_t pid)
{
    if (pid > 0) {
        kill(-pid, SIGTERM);
        kill(pid, SIGTERM);
        bool reaped = false;
        for (int i = 0; i < 20; ++i) {
            int status = 0;
            const pid_t got = waitpid(pid, &status, WNOHANG);
            if (got == pid) {
                reaped = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (!reaped) {
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            int status = 0;
            waitpid(pid, &status, 0);
        }
        kill(-pid, SIGKILL);
    }
}

void run_case(const char* mode, const std::string& expect, bool expect_ok)
{
    const auto dir = make_runtime_dir();
    CHECK(!dir.empty());
    setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
    setenv("FAKE_LOCKER_MODE", mode, 1);
    unsetenv("FAKE_LOCKER_COUNT");
    const auto locker = std::filesystem::path(FAKE_LOCKER_PATH);
    const pid_t daemon = start_daemon(locker);
    CHECK(daemon > 0);
    const auto sock = dir / "latch" / "control.sock";
    CHECK(wait_for_socket(sock));
    std::string reply;
    const auto started = std::chrono::steady_clock::now();
    const bool talked = latch::ask_daemon("lock", reply);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(talked);
    CHECK(reply == expect);
    if (expect_ok) {
        CHECK(elapsed < std::chrono::seconds(2));
        std::string again;
        CHECK(latch::ask_daemon("lock", again));
        CHECK(again == "OK\n");
    } else if (std::string(mode) == "hang") {
        CHECK(elapsed >= std::chrono::seconds(4));
        CHECK(elapsed < std::chrono::seconds(8));
    }
    stop_daemon(daemon);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void run_recovery_case(const char* mode, int want_spawns, std::chrono::milliseconds wait)
{
    const auto dir = make_runtime_dir();
    CHECK(!dir.empty());
    setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
    setenv("FAKE_LOCKER_MODE", mode, 1);
    const auto count_file = dir / "spawns";
    setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
    const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
    CHECK(daemon > 0);
    CHECK(wait_for_socket(dir / "latch" / "control.sock"));
    std::string reply;
    CHECK(latch::ask_daemon("lock", reply));
    CHECK(reply == "OK\n");
    CHECK(wait_for_count(count_file, want_spawns, wait));
    CHECK(read_count(count_file) >= want_spawns);
    // The fake locker counts itself before it reports ready.
    CHECK(wait_for_status("OK locked", std::chrono::milliseconds(1000)));
    stop_daemon(daemon);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// Sends a lock request and leaves the reply unread.
int send_lock(const std::filesystem::path& sock)
{
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto text = sock.string();
    std::memcpy(address.sun_path, text.c_str(), text.size() + 1);
    CHECK(connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0);
    CHECK(write(fd, "lock\n", 5) == 5);
    return fd;
}

int count_lines(const std::filesystem::path& path, const std::string& needle)
{
    std::ifstream in(path);
    int count = 0;
    for (std::string line; std::getline(in, line);) {
        count += line.find(needle) != std::string::npos ? 1 : 0;
    }
    return count;
}

// The locker crashes after its executable was removed. Lock requests during
// that recovery each try to spawn, but only one retry may stay scheduled. The
// crash budget is used up at once, so the next retry comes 10 seconds later:
// one attempt from one chain, several attempts from several chains.
void run_retry_chain_case()
{
    const auto dir = make_runtime_dir();
    CHECK(!dir.empty());
    setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
    setenv("FAKE_LOCKER_MODE", "ready", 1);
    const auto log = dir / "daemon.log";
    const auto pid_file = dir / "locker.pid";
    setenv("FAKE_DAEMON_LOG", log.c_str(), 1);
    setenv("FAKE_LOCKER_PIDFILE", pid_file.c_str(), 1);
    setenv("FAKE_LOCKER_COUNT", (dir / "spawns").c_str(), 1);
    const auto program = dir / "locker.sh";
    std::filesystem::copy_file(FAKE_LOCKER_PATH, program);
    const pid_t daemon = start_daemon(program);
    CHECK(daemon > 0);
    const auto sock = dir / "latch" / "control.sock";
    CHECK(wait_for_socket(sock));
    std::string reply;
    CHECK(latch::ask_daemon("lock", reply));
    CHECK(reply == "OK\n");
    std::filesystem::remove(program);
    const int locker = read_count(pid_file);
    CHECK(locker > 0);
    const auto crashed = std::chrono::steady_clock::now();
    if (locker > 0) {
        CHECK(signal_child(locker, SIGKILL));
    }
    const std::string missing = "locker executable is missing";
    std::vector<int> clients;
    for (int i = 0; i < 6; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        clients.push_back(send_lock(sock));
    }
    std::this_thread::sleep_until(crashed + std::chrono::milliseconds(9000));
    const int before = count_lines(log, missing);
    CHECK(before >= 2);
    std::this_thread::sleep_until(crashed + std::chrono::milliseconds(11700));
    const int retries = count_lines(log, missing) - before;
    if (retries != 1) {
        std::cerr << "retries after the budget reset: " << retries << ", before: " << before << "\n";
    }
    CHECK(retries == 1);
    CHECK(latch::ask_daemon("status", reply));
    CHECK(reply == "OK recovering\n");
    for (const int fd : clients) {
        close(fd);
    }
    stop_daemon(daemon);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// A locker can release the screen and stay alive until a PAM check returns.
// The daemon must stop reporting the lock, leave that locker alone, and be able
// to lock again at once.
void run_release_case()
{
    const auto dir = make_runtime_dir();
    CHECK(!dir.empty());
    setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
    setenv("FAKE_LOCKER_MODE", "ready", 1);
    const auto count_file = dir / "spawns";
    setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
    const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
    CHECK(daemon > 0);
    CHECK(wait_for_socket(dir / "latch" / "control.sock"));
    std::string reply;
    CHECK(latch::ask_daemon("lock", reply));
    CHECK(reply == "OK\n");
    const auto held = latch::read_locker_record();
    CHECK(held.has_value());
    const pid_t old = held ? held->pid : -1;
    // Another process must not be able to drop this locker's record.
    latch::clear_locker_record(getpid());
    CHECK(latch::read_locker_record().has_value());
    latch::clear_locker_record(old);
    CHECK(wait_for_status("OK unlocked", std::chrono::milliseconds(1000)));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(signal_child(old, 0));

    const auto started = std::chrono::steady_clock::now();
    CHECK(latch::ask_daemon("lock", reply));
    CHECK(reply == "OK\n");
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(2));
    CHECK(read_count(count_file) == 2);
    const auto next = latch::read_locker_record();
    CHECK(next.has_value() && next->pid != old);

    // The old locker's exit says nothing about the new lock.
    signal_child(old, SIGKILL);
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));
    CHECK(wait_for_status("OK locked", std::chrono::milliseconds(200)));
    CHECK(read_count(count_file) == 2);
    CHECK(!latch::process_start(old).has_value());
    stop_daemon(daemon);
    unsetenv("FAKE_LOCKER_COUNT");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

pid_t start_sleeper()
{
    const pid_t pid = fork();
    if (pid == 0) {
        execlp("sleep", "sleep", "60", nullptr);
        _exit(127);
    }
    CHECK(pid > 0);
    return pid;
}

// Two compositors can share one runtime directory. A lock on one must not
// replace, adopt or recover the lock on the other.
void run_two_display_case()
{
    const auto dir = make_runtime_dir();
    CHECK(!dir.empty());
    setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
    setenv("FAKE_LOCKER_MODE", "ready", 1);
    unsetenv("FAKE_LOCKER_COUNT");
    setenv("WAYLAND_DISPLAY", "wayland-a", 1);
    const pid_t first = start_sleeper();
    const pid_t second = start_sleeper();
    CHECK(latch::write_locker_record(first, 100));
    setenv("WAYLAND_DISPLAY", "wayland-b", 1);
    CHECK(!latch::write_locker_record(second, 200));
    auto record = latch::read_locker_record();
    CHECK(record.has_value() && record->pid == first && record->locked_at == 100);
    CHECK(record.has_value() && record->display == dir.string() + "/wayland-a");

    // This daemon serves display b, so the lock on a is not its own.
    const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
    CHECK(daemon > 0);
    CHECK(wait_for_socket(dir / "latch" / "control.sock"));
    CHECK(wait_for_status("OK unlocked", std::chrono::milliseconds(1000)));
    std::string reply;
    CHECK(latch::ask_daemon("lock", reply));
    CHECK(reply == "OK\n");
    record = latch::read_locker_record();
    CHECK(record.has_value() && record->pid == first);

    // An unlock on a must not end the coverage on b.
    latch::clear_locker_record(first);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(wait_for_status("OK locked", std::chrono::milliseconds(200)));
    stop_daemon(daemon);

    // A dead locker cannot keep the record.
    CHECK(latch::write_locker_record(first, 100));
    signal_child(first, SIGKILL);
    reap_child(first);
    CHECK(latch::write_locker_record(second, 200));
    signal_child(second, SIGKILL);
    reap_child(second);
    unsetenv("WAYLAND_DISPLAY");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// A lock request times out, and its caller locks directly while the daemon still
// tries to recover. An unlock there ends the recovery. A crash there does not.
void run_direct_during_recovery_case(bool crash)
{
    const auto dir = make_runtime_dir();
    CHECK(!dir.empty());
    setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
    setenv("FAKE_LOCKER_MODE", "hang", 1);
    const auto count_file = dir / "spawns";
    setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
    const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
    CHECK(daemon > 0);
    CHECK(wait_for_socket(dir / "latch" / "control.sock"));
    std::string reply;
    CHECK(latch::ask_daemon("lock", reply));
    CHECK(reply == "ERR lock timed out\n");
    CHECK(wait_for_count(count_file, 2, std::chrono::milliseconds(1000)));
    const pid_t direct = start_sleeper();
    CHECK(latch::write_locker_record(direct, latch::epoch_seconds()));
    CHECK(wait_for_status("OK locked", std::chrono::milliseconds(1000)));
    const int spawns = read_count(count_file);
    if (crash) {
        signal_child(direct, SIGKILL);
        reap_child(direct);
        CHECK(wait_for_count(count_file, spawns + 1, std::chrono::milliseconds(1000)));
        CHECK(wait_for_status("OK recovering", std::chrono::milliseconds(200)));
    } else {
        latch::clear_locker_record(direct);
        CHECK(wait_for_status("OK unlocked", std::chrono::milliseconds(1000)));
        signal_child(direct, SIGKILL);
        reap_child(direct);
        // Longer than the readiness timeout of an attempt that was left over.
        std::this_thread::sleep_for(std::chrono::milliseconds(5500));
        CHECK(wait_for_status("OK unlocked", std::chrono::milliseconds(200)));
        CHECK(read_count(count_file) == spawns);
    }
    stop_daemon(daemon);
    unsetenv("FAKE_LOCKER_COUNT");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// The daemon restarts before its locker has covered the screen. The next daemon
// must keep that locker, and replace it only when it never covers the screen.
void run_restart_while_starting_case(bool covers)
{
    const auto dir = make_runtime_dir();
    CHECK(!dir.empty());
    setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
    setenv("FAKE_LOCKER_MODE", "hang-then-ready", 1);
    const auto count_file = dir / "spawns";
    setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
    const auto sock = dir / "latch" / "control.sock";
    const pid_t before = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
    CHECK(before > 0);
    CHECK(wait_for_socket(sock));
    const int client = send_lock(sock);
    CHECK(wait_for_count(count_file, 1, std::chrono::milliseconds(1000)));
    CHECK(wait_for_starting_record(std::chrono::milliseconds(1000)));
    const auto starting = latch::read_locker_record();
    CHECK(starting.has_value() && !starting->covered);
    const pid_t locker = starting ? starting->pid : -1;
    // Only the daemon stops, as with KillMode=process.
    signal_child(before, SIGKILL);
    reap_child(before);
    close(client);
    std::error_code ec;
    std::filesystem::remove(sock, ec);

    const pid_t after = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
    CHECK(after > 0);
    CHECK(wait_for_socket(sock));
    CHECK(wait_for_status("OK recovering", std::chrono::milliseconds(500)));
    CHECK(signal_child(locker, 0));
    CHECK(read_count(count_file) == 1);
    if (covers) {
        CHECK(latch::write_locker_record(locker, latch::epoch_seconds() - 70));
        CHECK(wait_for_status("OK locked 7", std::chrono::milliseconds(1000)));
        std::this_thread::sleep_for(std::chrono::milliseconds(5500));
        CHECK(signal_child(locker, 0));
        CHECK(read_count(count_file) == 1);
        latch::clear_locker_record(locker);
        CHECK(wait_for_status("OK unlocked", std::chrono::milliseconds(1000)));
    } else {
        CHECK(wait_for_count(count_file, 2, std::chrono::milliseconds(7000)));
        CHECK(wait_for_status("OK locked", std::chrono::milliseconds(1000)));
        const auto next = latch::read_locker_record();
        CHECK(next.has_value() && next->covered && next->pid != locker);
    }
    if (before > 0) {
        kill(-before, SIGKILL);
    }
    stop_daemon(after);
    unsetenv("FAKE_LOCKER_COUNT");
    std::filesystem::remove_all(dir, ec);
}

// The locker covers the screen before the daemon records that it started, and
// the daemon stops before it reads the ready byte. The next daemon must adopt
// the locker, not watch it as one that is still starting and then kill it.
void run_covered_before_record_case()
{
    const auto dir = make_runtime_dir();
    CHECK(!dir.empty());
    setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
    setenv("FAKE_LOCKER_MODE", "hang", 1);
    const auto count_file = dir / "spawns";
    setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
    const auto sock = dir / "latch" / "control.sock";
    const pid_t before = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
    CHECK(before > 0);
    CHECK(wait_for_socket(sock));
    const int client = send_lock(sock);
    CHECK(wait_for_count(count_file, 1, std::chrono::milliseconds(1000)));
    CHECK(wait_for_starting_record(std::chrono::milliseconds(1000)));
    const auto starting = latch::read_locker_record();
    CHECK(starting.has_value() && !starting->covered);
    const pid_t locker = starting ? starting->pid : -1;
    CHECK(latch::write_locker_record(locker, latch::epoch_seconds() - 70));
    // The daemon's own record of the start comes too late and must be refused.
    CHECK(!latch::write_locker_record(locker, 0, false));
    // Only the daemon stops, as with KillMode=process.
    signal_child(before, SIGKILL);
    reap_child(before);
    close(client);
    std::error_code ec;
    std::filesystem::remove(sock, ec);

    const pid_t after = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
    CHECK(after > 0);
    CHECK(wait_for_socket(sock));
    CHECK(wait_for_status("OK locked 7", std::chrono::milliseconds(1000)));
    // Longer than the readiness watchdog of a locker that is still starting.
    std::this_thread::sleep_for(std::chrono::milliseconds(5500));
    CHECK(signal_child(locker, 0));
    CHECK(wait_for_status("OK locked", std::chrono::milliseconds(200)));
    CHECK(read_count(count_file) == 1);
    if (before > 0) {
        kill(-before, SIGKILL);
    }
    stop_daemon(after);
    signal_child(locker, SIGKILL);
    unsetenv("FAKE_LOCKER_COUNT");
    std::filesystem::remove_all(dir, ec);
}

// A locker that fails without taking the lock leaves nothing to recover.
void run_failed_start_case()
{
    const auto dir = make_runtime_dir();
    CHECK(!dir.empty());
    setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
    setenv("FAKE_LOCKER_MODE", "exit", 1);
    const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
    CHECK(daemon > 0);
    CHECK(wait_for_socket(dir / "latch" / "control.sock"));
    std::string reply;
    CHECK(latch::ask_daemon("lock", reply));
    CHECK(reply == "ERR lock failed\n");
    CHECK(latch::locker_record_absent());
    stop_daemon(daemon);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

} // namespace

int main(int argc, char** argv)
{
    setenv("DBUS_SYSTEM_BUS_ADDRESS", "unix:path=/nonexistent/latch-test-bus", 1);
    if (argc > 1 && std::string(argv[1]) == "retry-chain") {
        run_retry_chain_case();
        return latch_failures == 0 ? 0 : 1;
    }
    if (argc > 1 && std::string(argv[1]) == "handover") {
        run_release_case();
        run_two_display_case();
        run_direct_during_recovery_case(false);
        run_direct_during_recovery_case(true);
        run_restart_while_starting_case(true);
        run_restart_while_starting_case(false);
        run_covered_before_record_case();
        run_failed_start_case();
        return latch_failures == 0 ? 0 : 1;
    }
    run_case("ready", "OK\n", true);
    {
        const auto dir = make_runtime_dir();
        CHECK(!dir.empty());
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "ready", 1);
        const auto args = dir / "args";
        setenv("FAKE_LOCKER_ARGS", args.c_str(), 1);
        setenv("FAKE_PAM_SERVICE", "other", 1);
        const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(daemon > 0);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        std::string reply;
        CHECK(latch::ask_daemon("lock", reply));
        CHECK(reply == "OK\n");
        std::ifstream in(args);
        std::string text((std::istreambuf_iterator<char>(in)), {});
        CHECK(text.find("--pam-service other") != std::string::npos);
        stop_daemon(daemon);
        unsetenv("FAKE_PAM_SERVICE");
        unsetenv("FAKE_LOCKER_ARGS");
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    run_case("exit", "ERR lock failed\n", false);
    run_case("hang", "ERR lock timed out\n", false);
    {
        const auto dir = make_runtime_dir();
        CHECK(!dir.empty());
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "hang", 1);
        const auto count_file = dir / "spawns";
        setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
        const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(daemon > 0);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        std::string first;
        CHECK(latch::ask_daemon("lock", first));
        CHECK(first == "ERR lock timed out\n");
        CHECK(wait_for_count(count_file, 2, std::chrono::milliseconds(3000)));
        std::string status;
        CHECK(latch::ask_daemon("status", status));
        CHECK(status != "OK unlocked\n");
        CHECK(status == "OK recovering\n" || status == "OK starting\n" || status.rfind("OK locked", 0) == 0);
        stop_daemon(daemon);
        unsetenv("FAKE_LOCKER_COUNT");
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    {
        const auto dir = make_runtime_dir();
        CHECK(!dir.empty());
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "close-ready", 1);
        const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(daemon > 0);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        std::string lock_reply;
        const bool talked = latch::ask_daemon("lock", lock_reply);
        CHECK(talked);
        std::string status;
        CHECK(latch::ask_daemon("status", status));
        CHECK(!status.empty());
        stop_daemon(daemon);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    {
        const auto dir = make_runtime_dir();
        CHECK(!dir.empty());
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "hang-then-ready", 1);
        const auto count_file = dir / "spawns";
        setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
        const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(daemon > 0);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        std::string first;
        CHECK(latch::ask_daemon("lock", first));
        CHECK(first == "ERR lock timed out\n");
        CHECK(wait_for_count(count_file, 1, std::chrono::milliseconds(500)));
        std::string second;
        CHECK(latch::ask_daemon("lock", second));
        CHECK(second == "OK\n");
        CHECK(read_count(count_file) >= 2);
        stop_daemon(daemon);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    run_case("hang-ignore-term", "ERR lock timed out\n", false);
    {
        const auto dir = make_runtime_dir();
        CHECK(!dir.empty());
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "hang-ignore-term", 1);
        const auto count_file = dir / "spawns";
        setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
        const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(daemon > 0);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        std::string first;
        CHECK(latch::ask_daemon("lock", first));
        CHECK(first == "ERR lock timed out\n");
        CHECK(read_count(count_file) == 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(read_count(count_file) == 1);
        std::string second;
        CHECK(latch::ask_daemon("lock", second));
        CHECK(second == "ERR lock timed out\n" || second == "ERR lock failed\n");
        CHECK(read_count(count_file) == 2);
        stop_daemon(daemon);
        unsetenv("FAKE_LOCKER_COUNT");
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    {
        const auto dir = make_runtime_dir();
        CHECK(!dir.empty());
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "ready-late", 1);
        const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(daemon > 0);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        std::string reply;
        CHECK(latch::ask_daemon("lock", reply));
        CHECK(reply == "OK\n");
        stop_daemon(daemon);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    setenv("LATCH_FORCE_CHILD_POLL", "1", 1);
    run_recovery_case("crash", 2, std::chrono::milliseconds(1500));
    unsetenv("LATCH_FORCE_CHILD_POLL");
    run_recovery_case("crash", 2, std::chrono::milliseconds(1500));
    run_recovery_case("crash-fail", 3, std::chrono::milliseconds(1500));
    run_recovery_case("crash-exit0", 3, std::chrono::milliseconds(1500));
    run_recovery_case("hang-replace", 3, std::chrono::milliseconds(8000));
    {
        const auto dir = make_runtime_dir();
        CHECK(!dir.empty());
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "ready", 1);
        setenv("FAKE_IGNORE_SIGCHLD", "1", 1);
        const auto count_file = dir / "spawns";
        setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
        const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(daemon > 0);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        std::string reply;
        CHECK(latch::ask_daemon("lock", reply));
        CHECK(reply == "OK\n");
        pid_t locker = -1;
        for (int i = 0; i < 50 && locker < 0; ++i) {
            const auto task = std::filesystem::path("/proc") / std::to_string(daemon) / "task";
            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator("/proc", ec)) {
                std::ifstream stat(entry.path() / "stat");
                std::string line;
                if (!std::getline(stat, line)) {
                    continue;
                }
                const auto close = line.rfind(')');
                if (close == std::string::npos) {
                    continue;
                }
                std::istringstream rest(line.substr(close + 2));
                std::string state;
                std::string ppid;
                if (rest >> state >> ppid && ppid == std::to_string(daemon)) {
                    locker = static_cast<pid_t>(std::stoi(entry.path().filename().string()));
                    break;
                }
            }
            if (locker < 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        CHECK(locker > 0);
        CHECK(signal_child(locker, SIGKILL));
        CHECK(wait_for_count(count_file, 2, std::chrono::milliseconds(2000)));
        std::string status;
        CHECK(latch::ask_daemon("status", status));
        CHECK(status.rfind("OK locked", 0) == 0 || status == "OK recovering\n" || status == "OK starting\n");
        CHECK(status != "OK unlocked\n");
        stop_daemon(daemon);
        unsetenv("FAKE_IGNORE_SIGCHLD");
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    {
        const auto dir = make_runtime_dir();
        CHECK(!dir.empty());
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "crash", 1);
        const auto count_file = dir / "spawns";
        setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
        const auto args = dir / "args";
        setenv("FAKE_LOCKER_ARGS", args.c_str(), 1);
        const auto config_file = dir / "user.yaml";
        {
            std::ofstream out(config_file);
            out << "version: 1\nui:\n  prompt: \"Snapshot me\"\n";
        }
        latch::LoadRequest request;
        request.only_file = config_file;
        auto loaded = latch::load_config(request);
        CHECK(loaded.has_value());
        const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH), config_file, loaded->config);
        CHECK(daemon > 0);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        std::string reply;
        CHECK(latch::ask_daemon("lock", reply));
        CHECK(reply == "OK\n");
        {
            std::ofstream out(config_file);
            out << "version: 1\nui:\n  nope: true\n";
        }
        CHECK(wait_for_count(count_file, 2, std::chrono::milliseconds(2000)));
        std::ifstream in(args);
        std::string text((std::istreambuf_iterator<char>(in)), {});
        const auto snapshot = dir / "latch" / "validated.yaml";
        CHECK(text.find(snapshot.string()) != std::string::npos);
        CHECK(text.find(config_file.string()) == std::string::npos);
        struct stat info {};
        CHECK(stat(snapshot.c_str(), &info) == 0);
        CHECK((info.st_mode & 0777) == 0600);
        std::ifstream snap(snapshot);
        std::string body((std::istreambuf_iterator<char>(snap)), {});
        CHECK(body.find("Snapshot me") != std::string::npos);
        std::string status;
        CHECK(latch::ask_daemon("status", status));
        CHECK(status != "OK unlocked\n");
        stop_daemon(daemon);
        unsetenv("FAKE_LOCKER_COUNT");
        unsetenv("FAKE_LOCKER_ARGS");
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    {
        const auto dir = make_runtime_dir();
        CHECK(!dir.empty());
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "file-unlock", 1);
        const auto count_file = dir / "spawns";
        const auto pid_file = dir / "locker.pid";
        const auto unlock_file = dir / "unlock";
        setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
        setenv("FAKE_LOCKER_PIDFILE", pid_file.c_str(), 1);
        setenv("FAKE_UNLOCK_TRIGGER", unlock_file.c_str(), 1);
        const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(daemon > 0);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        std::string reply;
        CHECK(latch::ask_daemon("lock", reply));
        CHECK(reply == "OK\n");
        const int first_locker = read_count(pid_file);
        CHECK(first_locker > 0);
        // Simulate KillMode=process: stop the daemon process alone so the
        // locker survives.
        signal_child(daemon, SIGTERM);
        int status = 0;
        reap_child(daemon, &status);
        if (first_locker > 0) {
            CHECK(signal_child(first_locker, 0));
        }
        const pid_t restarted = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(restarted > 0);
        bool answered = false;
        std::string status_reply;
        for (int i = 0; i < 50; ++i) {
            if (latch::ask_daemon("status", status_reply)) {
                answered = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(answered);
        CHECK(status_reply.rfind("OK locked", 0) == 0);
        CHECK(read_count(count_file) == 1);
        // A clean unlock of the adopted locker must unlock the daemon without
        // starting a replacement locker.
        {
            std::ofstream(unlock_file) << "go\n";
        }
        bool unlocked = false;
        for (int i = 0; i < 60; ++i) {
            if (latch::ask_daemon("status", status_reply) && status_reply == "OK unlocked\n") {
                unlocked = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        CHECK(unlocked);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(read_count(count_file) == 1);
        stop_daemon(restarted);
        if (first_locker > 0) {
            signal_child(first_locker, SIGKILL);
        }
        // An adopted locker that is killed is a crash. The daemon must replace
        // it and must never report the session unlocked.
        {
            std::error_code gone;
            std::filesystem::remove(count_file, gone);
            std::filesystem::remove(pid_file, gone);
            std::filesystem::remove(unlock_file, gone);
            const auto wait_status = [&status_reply] {
                for (int i = 0; i < 50; ++i) {
                    if (latch::ask_daemon("status", status_reply)) {
                        return true;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                return false;
            };
            const pid_t before = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
            CHECK(before > 0);
            CHECK(wait_status());
            CHECK(latch::ask_daemon("lock", reply));
            CHECK(reply == "OK\n");
            const int adopted = read_count(pid_file);
            CHECK(adopted > 0);
            signal_child(before, SIGTERM);
            reap_child(before, &status);
            const pid_t after = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
            CHECK(after > 0);
            CHECK(wait_status());
            CHECK(status_reply.rfind("OK locked", 0) == 0);
            CHECK(read_count(count_file) == 1);
            if (adopted > 0) {
                CHECK(signal_child(adopted, SIGKILL));
            }
            bool said_unlocked = false;
            for (int i = 0; i < 40; ++i) {
                if (latch::ask_daemon("status", status_reply) && status_reply == "OK unlocked\n") {
                    said_unlocked = true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
            CHECK(!said_unlocked);
            CHECK(read_count(count_file) == 2);
            CHECK(status_reply.rfind("OK locked", 0) == 0);
            stop_daemon(after);
            std::filesystem::remove(dir / "latch" / "locker", gone);
        }
        // Now kill both daemon and locker: the next daemon must respawn.
        setenv("FAKE_LOCKER_MODE", "ready", 1);
        std::error_code ec;
        std::filesystem::remove(count_file, ec);
        std::filesystem::remove(pid_file, ec);
        const pid_t d2 = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(d2 > 0);
        answered = false;
        for (int i = 0; i < 50; ++i) {
            if (latch::ask_daemon("status", status_reply)) {
                answered = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(answered);
        CHECK(latch::ask_daemon("lock", reply));
        CHECK(reply == "OK\n");
        const int second_locker = read_count(pid_file);
        CHECK(second_locker > 0);
        signal_child(d2, SIGKILL);
        reap_child(d2, &status);
        if (second_locker > 0) {
            signal_child(second_locker, SIGKILL);
        }
        const pid_t d3 = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(d3 > 0);
        answered = false;
        for (int i = 0; i < 50; ++i) {
            if (latch::ask_daemon("status", status_reply)) {
                answered = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(answered);
        CHECK(wait_for_count(count_file, 2, std::chrono::milliseconds(3000)));
        bool recovered = false;
        for (int i = 0; i < 60; ++i) {
            if (latch::ask_daemon("status", status_reply) && status_reply.rfind("OK locked", 0) == 0) {
                recovered = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        CHECK(recovered);
        stop_daemon(d3);
        unsetenv("FAKE_LOCKER_COUNT");
        unsetenv("FAKE_LOCKER_PIDFILE");
        unsetenv("FAKE_UNLOCK_TRIGGER");
        std::filesystem::remove_all(dir, ec);
    }
    {
        // The locker is already dead when the next lock request arrives. The
        // daemon must wait for the slow replacement before it answers OK.
        const auto dir = make_runtime_dir();
        CHECK(!dir.empty());
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "ready-then-slow", 1);
        const auto count_file = dir / "spawns";
        const auto pid_file = dir / "locker.pid";
        const auto mark = dir / "replacement-ready";
        setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
        setenv("FAKE_LOCKER_PIDFILE", pid_file.c_str(), 1);
        setenv("FAKE_LOCKER_READY_MARK", mark.c_str(), 1);
        // Polling leaves the dead child for the lock request to find.
        setenv("LATCH_FORCE_CHILD_POLL", "1", 1);
        const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(daemon > 0);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        std::string reply;
        CHECK(latch::ask_daemon("lock", reply));
        CHECK(reply == "OK\n");
        const int locker = read_count(pid_file);
        CHECK(locker > 0);
        if (locker > 0) {
            CHECK(signal_child(locker, SIGKILL));
            for (int i = 0; i < 1000; ++i) {
                std::ifstream stat(std::filesystem::path("/proc") / std::to_string(locker) / "stat");
                std::string line;
                if (!std::getline(stat, line) || line.find(") Z") != std::string::npos) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        std::error_code ec;
        CHECK(!std::filesystem::exists(mark, ec));
        CHECK(latch::ask_daemon("lock", reply));
        CHECK(std::filesystem::exists(mark, ec));
        CHECK(reply == "OK\n");
        CHECK(read_count(count_file) == 2);
        stop_daemon(daemon);
        unsetenv("LATCH_FORCE_CHILD_POLL");
        unsetenv("FAKE_LOCKER_COUNT");
        unsetenv("FAKE_LOCKER_PIDFILE");
        unsetenv("FAKE_LOCKER_READY_MARK");
        std::filesystem::remove_all(dir, ec);
    }
    {
        // A locker killed before it was ready may already hold the compositor
        // lock, so the daemon has to replace it.
        const auto dir = make_runtime_dir();
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "killed-first", 1);
        const auto count_file = dir / "spawns";
        setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
        const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(daemon > 0);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        std::string reply;
        CHECK(latch::ask_daemon("lock", reply));
        CHECK(reply == "OK\n");
        CHECK(read_count(count_file) == 2);
        CHECK(latch::ask_daemon("status", reply));
        CHECK(reply.rfind("OK locked", 0) == 0);
        stop_daemon(daemon);
        unsetenv("FAKE_LOCKER_COUNT");
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    {
        // A direct lock already covers the screen. The daemon watches it
        // instead of retrying, and an unlock there is an unlock here.
        const auto dir = make_runtime_dir();
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "refused", 1);
        const auto count_file = dir / "spawns";
        setenv("FAKE_LOCKER_COUNT", count_file.c_str(), 1);
        const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH));
        CHECK(daemon > 0);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        const pid_t direct = fork();
        if (direct == 0) {
            execlp("sleep", "sleep", "60", nullptr);
            _exit(127);
        }
        CHECK(direct > 0);
        CHECK(latch::write_locker_record(direct, latch::epoch_seconds() - 80));
        std::string reply;
        CHECK(latch::ask_daemon("lock", reply));
        CHECK(reply == "OK\n");
        CHECK(latch::ask_daemon("status", reply));
        CHECK(reply == "OK locked 80\n" || reply == "OK locked 81\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        CHECK(read_count(count_file) == 1);
        latch::clear_locker_record(direct);
        signal_child(direct, SIGKILL);
        reap_child(direct);
        bool unlocked = false;
        for (int i = 0; i < 40 && !unlocked; ++i) {
            unlocked = latch::ask_daemon("status", reply) && reply == "OK unlocked\n";
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        CHECK(unlocked);
        CHECK(read_count(count_file) == 1);
        stop_daemon(daemon);
        unsetenv("FAKE_LOCKER_COUNT");
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    {
        // A configuration too large for the locker must not stop locking.
        const auto dir = make_runtime_dir();
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "ready", 1);
        unsetenv("FAKE_LOCKER_COUNT");
        latch::Config huge;
        huge.auth.pam_service = "site";
        huge.ui.prompt.assign(140000, 'a');
        huge.ui.fail_text.assign(140000, 'b');
        const pid_t daemon = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH), {}, huge);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        std::string reply;
        CHECK(latch::ask_daemon("lock", reply));
        CHECK(reply == "OK\n");
        latch::LoadRequest request;
        request.only_file = dir / "latch" / "validated.yaml";
        const auto snapshot = latch::load_config(request);
        CHECK(snapshot.has_value() && snapshot->config.auth.pam_service == "site");
        stop_daemon(daemon);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    {
        // A second daemon exits without replacing the running one's snapshot.
        const auto dir = make_runtime_dir();
        CHECK(!dir.empty());
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("FAKE_LOCKER_MODE", "ready", 1);
        unsetenv("FAKE_LOCKER_COUNT");
        latch::Config running;
        running.ui.prompt = "Running daemon";
        const pid_t first = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH), {}, running);
        CHECK(first > 0);
        CHECK(wait_for_socket(dir / "latch" / "control.sock"));
        latch::Config other;
        other.ui.prompt = "Second daemon";
        const pid_t second = start_daemon(std::filesystem::path(FAKE_LOCKER_PATH), {}, other);
        CHECK(second > 0);
        int status = 0;
        CHECK(reap_child(second, &status));
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        std::ifstream in(dir / "latch" / "validated.yaml");
        const std::string text((std::istreambuf_iterator<char>(in)), {});
        CHECK(text.find("Running daemon") != std::string::npos);
        CHECK(text.find("Second daemon") == std::string::npos);
        stop_daemon(first);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
