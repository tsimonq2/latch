// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#pragma once

#include "compiler.hpp"
#include "control.hpp"

#include <expected>
#include <filesystem>
#include <functional>
#include <string>

namespace latch {

struct Config;

int run_daemon(const Config& config,
               std::function<std::expected<Config, std::string>()> reload = {},
               std::filesystem::path lock_program = {},
               std::filesystem::path config_file = {},
               std::string pam_service = {});

} // namespace latch
