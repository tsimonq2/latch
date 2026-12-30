#pragma once

#include "compiler.hpp"

#include <unistd.h>

#include <string>
#include <string_view>

namespace latch {

// Resolve the locker binary. After an upgrade, /proc/self/exe ends in
// " (deleted)"; the replacement at the original path is used when it is
// still executable.
inline std::string usable_exe_path(std::string path)
{
    constexpr std::string_view kDeleted = " (deleted)";
    if (path.ends_with(kDeleted)) {
        path.resize(path.size() - kDeleted.size());
    }
    if (path.empty() || access(path.c_str(), X_OK) != 0) {
        return {};
    }
    return path;
}

} // namespace latch
