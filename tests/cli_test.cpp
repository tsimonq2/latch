// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "check.hpp"
#include "cli.hpp"

#include <cstdlib>
#include <iostream>

int main()
{
    char program[] = "latch";
    char config[] = "--config";
    char file[] = "/tmp/latch.yaml";
    char settings[] = "settings";
    char* with_config[] = {program, config, file, settings};
    const auto parsed = latch::parse_invocation(4, with_config);
    CHECK(parsed.error.empty());
    CHECK(parsed.command == latch::Invocation::Command::Settings);
    CHECK(parsed.config.has_value());

    char ready[] = "--ready-fd";
    char bad[] = "nope";
    char* bad_fd[] = {program, ready, bad};
    const auto refused = latch::parse_invocation(3, bad_fd);
    CHECK(refused.error.find("ready fd") != std::string::npos);

    char missing[] = "--config";
    char* no_value[] = {program, missing};
    const auto bare = latch::parse_invocation(2, no_value);
    CHECK(bare.error.find("missing value") != std::string::npos);

    char pam[] = "--pam-service";
    char bad_pam[] = "../nope";
    char* bad_service[] = {program, pam, bad_pam};
    const auto refused_service = latch::parse_invocation(3, bad_service);
    CHECK(refused_service.error.find("pam service") != std::string::npos);

    char empty_pam[] = "";
    char* empty_service[] = {program, pam, empty_pam};
    const auto refused_empty = latch::parse_invocation(3, empty_service);
    CHECK(!refused_empty.error.empty());

    char extra[] = "lock";
    char again[] = "daemon";
    char* two[] = {program, extra, again};
    const auto doubled = latch::parse_invocation(3, two);
    CHECK(!doubled.error.empty());

    setenv("XDG_CONFIG_HOME", "", 1);
    setenv("HOME", "/home/ada", 1);
    unsetenv("XDG_CONFIG_DIRS");
    const auto home = latch::request_from_environment(std::nullopt);
    CHECK(home.config_home.has_value());
    CHECK(*home.config_home == "/home/ada/.config");
    CHECK(home.config_dirs.size() == 1);

    setenv("HOME", "relative", 1);
    const auto relative = latch::request_from_environment(std::nullopt);
    CHECK(!relative.config_home.has_value());

    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
