// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#pragma once

#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

inline int latch_failures = 0;

#define CHECK(cond)                                                                                        \
    do {                                                                                                   \
        if (!(cond)) {                                                                                     \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);                                \
            ++latch_failures;                                                                              \
        }                                                                                                  \
    } while (0)

// Signals one known child. After a failed fork or a missing pid file the pid
// is not positive, and kill(-1) would signal every process of this user.
inline bool signal_child(pid_t pid, int signal)
{
    CHECK(pid > 0);
    return pid > 0 && kill(pid, signal) == 0;
}

// Reaps one known child, and never waits for whichever child exits first.
inline bool reap_child(pid_t pid, int* status = nullptr)
{
    CHECK(pid > 0);
    return pid > 0 && waitpid(pid, status, 0) == pid;
}

// A private directory for one test, so parallel runs cannot collide.
inline std::filesystem::path make_temp_dir(const char* name)
{
    std::string pattern = (std::filesystem::temp_directory_path() / (std::string(name) + "-XXXXXX")).string();
    if (mkdtemp(pattern.data()) == nullptr) {
        std::perror("mkdtemp");
        std::exit(1);
    }
    return pattern;
}
