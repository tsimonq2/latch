#pragma once

#include "compiler.hpp"

#include <filesystem>
#include <string>

namespace latch {

std::filesystem::path runtime_dir();
std::filesystem::path control_socket_path();
bool peer_is_us(int fd);

// Talks to the per-user daemon socket. False when it is not running,
// when the peer is not this user, or on I/O timeout.
bool ask_daemon(const std::string& command, std::string& reply, int timeout_ms = 8000);

} // namespace latch
