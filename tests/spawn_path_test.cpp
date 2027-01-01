// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "check.hpp"
#include "spawn_path.hpp"

#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

// Run again as the file that an upgrade replaces. The neighbour with the
// reported name must not be chosen, and the real name must still be kept.
int upgraded(const std::filesystem::path& dir)
{
    const auto self = dir / "self";
    const auto neighbour = dir / "self (deleted)";
    const auto replacement = dir / "replacement";
    std::filesystem::copy_file(self, neighbour);
    CHECK(chmod(neighbour.c_str(), 0755) == 0);
    CHECK(unlink(self.c_str()) == 0);
    char reported[4096] = {};
    const ssize_t length = readlink("/proc/self/exe", reported, sizeof reported - 1);
    CHECK(length > 0);
    const std::string path(reported, static_cast<size_t>(length > 0 ? length : 0));
    CHECK(path == neighbour.string());
    CHECK(latch::usable_exe_path(path).empty());
    std::filesystem::copy_file(neighbour, replacement);
    CHECK(rename(replacement.c_str(), self.c_str()) == 0);
    CHECK(latch::usable_exe_path(path) == self.string());
    // Started under its real name, the suffix belongs to the name.
    const pid_t child = fork();
    if (child == 0) {
        execl(neighbour.c_str(), neighbour.c_str(), "literal", dir.c_str(), nullptr);
        _exit(127);
    }
    int status = 0;
    CHECK(reap_child(child, &status) && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    return latch_failures == 0 ? 0 : 1;
}

int literal(const std::filesystem::path& dir)
{
    char reported[4096] = {};
    const ssize_t length = readlink("/proc/self/exe", reported, sizeof reported - 1);
    CHECK(length > 0);
    const std::string path(reported, static_cast<size_t>(length > 0 ? length : 0));
    CHECK(path == (dir / "self (deleted)").string());
    CHECK(latch::usable_exe_path(path) == path);
    return latch_failures == 0 ? 0 : 1;
}

int main(int argc, char** argv)
{
    if (argc == 3 && std::string(argv[1]) == "upgraded") {
        return upgraded(argv[2]);
    }
    if (argc == 3 && std::string(argv[1]) == "literal") {
        return literal(argv[2]);
    }
    char tmpl[] = "/tmp/latch-spawn-path-XXXXXX";
    char* dir = mkdtemp(tmpl);
    CHECK(dir != nullptr);
    const auto exe = std::filesystem::path(dir) / "latch";
    {
        std::ofstream out(exe);
        out << "#!/bin/sh\n";
    }
    CHECK(chmod(exe.c_str(), 0755) == 0);

    const auto live = latch::usable_exe_path(exe.string());
    CHECK(live == exe.string());

    const auto replaced = latch::usable_exe_path(exe.string() + " (deleted)");
    CHECK(replaced == exe.string());

    const auto missing = latch::usable_exe_path((std::filesystem::path(dir) / "gone").string() + " (deleted)");
    CHECK(missing.empty());

    const auto not_exe = std::filesystem::path(dir) / "plain";
    {
        std::ofstream out(not_exe);
        out << "no\n";
    }
    CHECK(chmod(not_exe.c_str(), 0644) == 0);
    CHECK(latch::usable_exe_path(not_exe.string() + " (deleted)").empty());

    // After an upgrade the running file is gone, and a neighbour may carry the
    // name that the kernel reports. The replacement is still the one to start.
    const auto upgraded_dir = std::filesystem::path(dir) / "upgrade";
    std::filesystem::create_directory(upgraded_dir);
    const auto self = upgraded_dir / "self";
    std::filesystem::copy_file("/proc/self/exe", self);
    CHECK(chmod(self.c_str(), 0755) == 0);
    const pid_t child = fork();
    if (child == 0) {
        execl(self.c_str(), self.c_str(), "upgraded", upgraded_dir.c_str(), nullptr);
        _exit(127);
    }
    int status = 0;
    CHECK(reap_child(child, &status) && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // A name that ends in the suffix, but is not the running executable, is
    // the kernel's report of a deleted file. The process started under that
    // real name is checked above.
    const auto odd = std::filesystem::path(dir) / "locker (deleted)";
    std::filesystem::copy_file(exe, odd);
    CHECK(latch::executable_file(odd.string()) == odd.string());
    CHECK(latch::usable_exe_path(odd.string()).empty());
    CHECK(latch::executable_file(exe.string() + " (deleted)").empty());
    CHECK(latch::usable_exe_path(dir).empty());
    CHECK(latch::executable_file(dir).empty());

    std::filesystem::remove_all(dir);
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
