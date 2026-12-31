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

// Resolve what /proc/self/exe names. After an upgrade it ends in " (deleted)";
// the replacement at the original path is used when it is still executable. A
// file that really has such a name is used as it is.
inline std::string usable_exe_path(std::string path)
{
    constexpr std::string_view kDeleted = " (deleted)";
    if (path.ends_with(kDeleted) && executable_file(path).empty()) {
        path.resize(path.size() - kDeleted.size());
    }
    return executable_file(std::move(path));
}

} // namespace latch
