// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "auth.hpp"
#include "check.hpp"

#include <pwd.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

namespace {

std::string current_user()
{
    const passwd* entry = getpwuid(geteuid());
    return entry && entry->pw_name ? entry->pw_name : "root";
}

fs::path make_unique_root()
{
    std::string pattern = (fs::temp_directory_path() / "latch-auth-test-XXXXXX").string();
    char* created = mkdtemp(pattern.data());
    if (created == nullptr) {
        return {};
    }
    return fs::path(created);
}

std::string preload_list()
{
    std::string preload;
#ifdef LATCH_ASAN_PRELOAD
    preload = LATCH_ASAN_PRELOAD;
    preload += ":";
#endif
    preload += LATCH_PAM_WRAPPER_PATH;
    if (const char* existing = std::getenv("LD_PRELOAD"); existing != nullptr && existing[0] != '\0') {
        preload += ":";
        preload += existing;
    }
    return preload;
}

} // namespace

int main(int argc, char** argv)
{
    (void)argc;
    if (!getenv("LATCH_PAM_REEXEC")) {
        const fs::path root = make_unique_root();
        if (root.empty()) {
            std::cerr << "could not create temporary directory\n";
            return 1;
        }
        const auto passdb = root / "passdb";
        const auto services = root / "services";
        fs::create_directories(services);
        {
            std::ofstream out(passdb);
            out << current_user() << ":secret:latch\n";
        }
        {
            std::ofstream out(services / "latch");
            out << "auth required " << LATCH_PAM_MATRIX_PATH << "\n";
            out << "account required " << LATCH_PAM_MATRIX_PATH << "\n";
        }
        setenv("LATCH_PAM_REEXEC", "1", 1);
        setenv("LATCH_PAM_TEST_ROOT", root.c_str(), 1);
        setenv("PAM_WRAPPER", "1", 1);
        setenv("PAM_WRAPPER_SERVICE_DIR", services.c_str(), 1);
        setenv("PAM_MATRIX_PASSWD", passdb.c_str(), 1);
        const std::string preload = preload_list();
        setenv("LD_PRELOAD", preload.c_str(), 1);
        execv("/proc/self/exe", argv);
        std::cerr << "could not re-exec under pam_wrapper\n";
        fs::remove_all(root);
        return 1;
    }

    const char* root_env = getenv("LATCH_PAM_TEST_ROOT");
    const fs::path root = root_env ? fs::path(root_env) : fs::path{};

    const auto empty = latch::authenticate_user("latch", "", true);
    CHECK(!empty.ok);
    CHECK(empty.message == "empty password");
    const auto wrong = latch::authenticate_user("latch", "nope", true);
    CHECK(!wrong.ok);
    const auto right = latch::authenticate_user("latch", "secret", true);
    if (!right.ok) {
        std::cerr << "user: " << current_user() << "\n";
        std::cerr << "auth message: " << right.message << "\n";
        std::cerr << "service dir: " << getenv("PAM_WRAPPER_SERVICE_DIR") << "\n";
    }
    CHECK(right.ok);
    if (!root.empty()) {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
