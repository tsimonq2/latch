#pragma once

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
