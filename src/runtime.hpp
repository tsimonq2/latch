#pragma once

#include "compiler.hpp"
#include "control.hpp"

#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace latch {

struct Config;

struct DaemonOptions {
    std::optional<std::filesystem::path> config_path;
    std::string pam_service;
    std::filesystem::path lock_program;
};

int run_daemon(const Config& config,
               std::function<std::expected<Config, std::string>()> reload = {},
               DaemonOptions options = {});

} // namespace latch
