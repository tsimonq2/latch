// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#pragma once

#include "compiler.hpp"
#include "config.hpp"

#include <optional>
#include <string>

namespace latch {

struct Invocation {
    enum class Command { Lock, Daemon, Settings, Status, Reload };

    Command command = Command::Lock;
    bool help = false;
    bool version = false;
    bool print_config = false;
    bool show_origin = false;
    bool require_lock = false;
    std::optional<std::filesystem::path> config;
    int ready_fd = -1;
    int unlock_fd = -1;
    std::string pam_service;
    std::string error;
};

Invocation parse_invocation(int argc, char** argv);
LoadRequest request_from_environment(const std::optional<std::filesystem::path>& only);

} // namespace latch
