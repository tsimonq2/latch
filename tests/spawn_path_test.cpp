#include "check.hpp"
#include "spawn_path.hpp"

#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

int main()
{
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

    const auto upgraded = latch::usable_exe_path(exe.string() + " (deleted)");
    CHECK(upgraded == exe.string());

    const auto missing = latch::usable_exe_path((std::filesystem::path(dir) / "gone").string() + " (deleted)");
    CHECK(missing.empty());

    const auto not_exe = std::filesystem::path(dir) / "plain";
    {
        std::ofstream out(not_exe);
        out << "no\n";
    }
    CHECK(chmod(not_exe.c_str(), 0644) == 0);
    CHECK(latch::usable_exe_path(not_exe.string() + " (deleted)").empty());

    // A real file with that suffix, with and without a neighbour.
    const auto odd = std::filesystem::path(dir) / "locker (deleted)";
    std::filesystem::copy_file(exe, odd);
    CHECK(latch::usable_exe_path(odd.string()) == odd.string());
    CHECK(latch::executable_file(odd.string()) == odd.string());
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
