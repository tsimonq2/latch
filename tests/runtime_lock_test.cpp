#include "check.hpp"
#include "config.hpp"
#include "control.hpp"
#include "runtime.hpp"

#include <QCoreApplication>

#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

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

pid_t start_daemon(const std::filesystem::path& locker)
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
    if (freopen("/dev/null", "w", stdout) == nullptr || freopen("/dev/null", "w", stderr) == nullptr) {
        _exit(127);
    }
    int argc = 1;
    char arg0[] = "runtime_lock_test";
    char* argv[] = {arg0, nullptr};
    QCoreApplication app(argc, argv);
    latch::Config config;
    const int rc = latch::run_daemon(config, {}, locker);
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
    std::string status;
    CHECK(latch::ask_daemon("status", status));
    CHECK(status.rfind("OK locked", 0) == 0);
    stop_daemon(daemon);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

} // namespace

int main(int, char**)
{
    run_case("ready", "OK\n", true);
    run_case("exit", "ERR lock failed\n", false);
    run_case("hang", "ERR lock timed out\n", false);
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
    run_recovery_case("crash", 2, std::chrono::milliseconds(1500));
    run_recovery_case("crash-fail", 3, std::chrono::milliseconds(1500));
    run_recovery_case("crash-exit0", 3, std::chrono::milliseconds(1500));
    run_recovery_case("hang-replace", 3, std::chrono::milliseconds(8000));
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
