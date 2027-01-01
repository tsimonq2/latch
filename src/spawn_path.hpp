// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#pragma once

#include "compiler.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <string>
#include <string_view>
#include <utility>

namespace latch {

// The path itself when it names an executable regular file, otherwise empty.
inline std::string executable_file(std::string path)
{
    struct stat info {};
    if (path.empty() || stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) ||
        access(path.c_str(), X_OK) != 0) {
        return {};
    }
    return path;
}

// True when path names the file that this process is running.
inline bool is_running_executable(const std::string& path)
{
    struct stat named {};
    struct stat running {};
    return stat(path.c_str(), &named) == 0 && stat("/proc/self/exe", &running) == 0 &&
           named.st_dev == running.st_dev && named.st_ino == running.st_ino;
}

// Resolve what /proc/self/exe names. After an upgrade it ends in " (deleted)";
// the replacement at the original path is used when it is still executable. A
// file that really has such a name is used as it is, even when a neighbour
// has the name without the suffix.
inline std::string usable_exe_path(std::string path)
{
    constexpr std::string_view kDeleted = " (deleted)";
    if (path.ends_with(kDeleted) && !is_running_executable(path)) {
        path.resize(path.size() - kDeleted.size());
    }
    return executable_file(std::move(path));
}

} // namespace latch
