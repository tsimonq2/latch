#pragma once

#include "compiler.hpp"

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>

namespace latch {

// Names the process that covers the screen, or that is starting to, so a daemon
// that did not start it can still watch it. A real unlock removes it, and so
// does a start that failed without taking the lock.
struct LockerRecord {
    pid_t pid = -1;
    unsigned long long start = 0;
    long long locked_at = 0;
    bool covered = false;
    std::string display;
};

inline std::filesystem::path locker_record_path()
{
    const char* dir = std::getenv("XDG_RUNTIME_DIR");
    if (dir == nullptr || dir[0] != '/') {
        return {};
    }
    return std::filesystem::path(dir) / "latch" / "locker";
}

// The compositor this process talks to. Two compositors can share a runtime
// directory, and a lock on one says nothing about the other.
inline std::string locker_display()
{
    const char* name = std::getenv("WAYLAND_DISPLAY");
    const std::string display = name == nullptr || name[0] == '\0' ? "wayland-0" : name;
    const char* dir = std::getenv("XDG_RUNTIME_DIR");
    return display[0] == '/' || dir == nullptr ? display : std::string(dir) + "/" + display;
}

inline long long epoch_seconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// The start time in clock ticks, or empty when the process has exited. A pid
// alone can be reused.
inline std::optional<unsigned long long> process_start(pid_t pid)
{
    std::ifstream in(std::filesystem::path("/proc") / std::to_string(pid) / "stat");
    std::string line;
    if (!std::getline(in, line)) {
        return std::nullopt;
    }
    const auto close = line.rfind(')');
    if (close == std::string::npos || close + 2 > line.size()) {
        return std::nullopt;
    }
    std::istringstream rest(line.substr(close + 2));
    std::string state;
    // A pidfd becomes readable while the process is still a zombie.
    if (!(rest >> state) || state == "Z" || state == "X") {
        return std::nullopt;
    }
    std::string field;
    for (int i = 0; i < 18; ++i) {
        if (!(rest >> field)) {
            return std::nullopt;
        }
    }
    unsigned long long start = 0;
    if (!(rest >> start)) {
        return std::nullopt;
    }
    return start;
}

inline bool same_process(pid_t pid, unsigned long long start)
{
    const auto now = process_start(pid);
    return now && *now == start;
}

inline std::optional<LockerRecord> read_locker_record()
{
    std::ifstream in(locker_record_path());
    LockerRecord record;
    std::string state;
    if (!(in >> record.pid >> record.start >> record.locked_at >> state) || record.pid <= 0) {
        return std::nullopt;
    }
    record.covered = state == "covered";
    std::getline(in >> std::ws, record.display);
    return record;
}

inline bool record_is_live(const LockerRecord& record)
{
    return same_process(record.pid, record.start);
}

// Fails when the record names another live locker that covers a screen. Losing
// that record would end its crash recovery.
inline bool write_locker_record(pid_t pid, long long locked_at, bool covered = true)
{
    const auto path = locker_record_path();
    const auto start = process_start(pid);
    if (path.empty() || !start) {
        return false;
    }
    if (const auto held = read_locker_record(); held && held->pid != pid && held->covered && record_is_live(*held)) {
        return false;
    }
    (void)mkdir(path.parent_path().c_str(), 0700);
    std::string tmp = path.string() + ".XXXXXX";
    // mkstemp creates the file with mode 0600.
    const int fd = mkstemp(tmp.data());
    if (fd < 0) {
        return false;
    }
    const std::string body = std::to_string(pid) + " " + std::to_string(*start) + " " + std::to_string(locked_at) +
                             (covered ? " covered " : " starting ") + locker_display() + "\n";
    const bool wrote = write(fd, body.data(), body.size()) == static_cast<ssize_t>(body.size());
    const bool closed = close(fd) == 0;
    std::error_code ec;
    if (wrote && closed) {
        std::filesystem::rename(tmp, path, ec);
    }
    if (!wrote || !closed || ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

// True only when the file is known to be gone, not when it cannot be read.
inline bool locker_record_absent()
{
    std::error_code ec;
    return !std::filesystem::exists(locker_record_path(), ec) && !ec;
}

// Removes the record only when it names this process. Another locker under the
// same runtime directory must not erase a record it does not own.
inline void clear_locker_record(pid_t owner = getpid())
{
    const auto record = read_locker_record();
    if (!record || record->pid != owner) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(locker_record_path(), ec);
}

} // namespace latch
