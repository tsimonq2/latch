// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "config.hpp"
#include "runtime.hpp"

#include <QCoreApplication>

#include <cstdlib>

// Runs the real daemon loop with a stand-in locker, for the shell tests.
int main(int argc, char** argv)
{
    if (argc < 2) {
        return 2;
    }
    QCoreApplication app(argc, argv);
    latch::Config config;
    config.logind.honor_unlock_signal = std::getenv("LATCH_HONOR_UNLOCK") != nullptr;
    return latch::run_daemon(config, {}, argv[1], {}, {});
}
