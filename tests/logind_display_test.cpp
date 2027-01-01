// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "check.hpp"
#include "logind.hpp"

#include <QCoreApplication>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    latch::SystemLogin1 login;
    if (std::getenv("LATCH_CHECK_HINT") != nullptr) {
        const char* hints = std::getenv("LATCH_HINT_FILE");
        CHECK(hints != nullptr);
        const auto started = std::chrono::steady_clock::now();
        login.set_locked(true);
        const auto elapsed = std::chrono::steady_clock::now() - started;
        CHECK(elapsed < std::chrono::seconds(1));
        std::string seen;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (hints != nullptr && std::chrono::steady_clock::now() < deadline) {
            std::ifstream in(hints);
            seen.assign((std::istreambuf_iterator<char>(in)), {});
            if (seen.find('1') != std::string::npos) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(seen.find('1') != std::string::npos);
        if (latch_failures != 0) {
            std::cerr << latch_failures << " checks failed\n";
            return 1;
        }
        return 0;
    }
    const QString path = login.session_path();
    const char* expect = std::getenv("LATCH_EXPECT_SESSION");
    if (expect == nullptr) {
        CHECK(path.isEmpty());
    } else {
        CHECK(path == QString::fromUtf8(expect));
    }
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
