#pragma once

#include "compiler.hpp"
#include "config.hpp"

#include <string>

namespace latch {

int run_daemon(const Config& config);
bool ask_daemon(const std::string& command, std::string& reply);

} // namespace latch
