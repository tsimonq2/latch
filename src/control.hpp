// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#pragma once

#include "compiler.hpp"

#include <string>

namespace latch {

// Talks to the per-user daemon socket. False when it is not running,
// or when the peer is not this user.
bool ask_daemon(const std::string& command, std::string& reply);
bool control_socket_present();

} // namespace latch
