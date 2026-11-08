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

std::string current_user()
{
    const passwd* entry = getpwuid(geteuid());
    return entry && entry->pw_name ? entry->pw_name : "root";
}

int main(int argc, char** argv)
{
    (void)argc;
    const auto root = fs::temp_directory_path() / "latch-auth-test";
    fs::remove_all(root);
    fs::create_directories(root);
    const auto passdb = root / "passdb";
    const auto services = root / "services";
    fs::create_directories(services);
    {
        std::ofstream out(passdb);
        out << current_user() << ":secret:latch\n";
    }
    {
        std::ofstream out(services / "latch");
        out << "auth required /usr/lib/x86_64-linux-gnu/pam_wrapper/pam_matrix.so\n";
        out << "account required /usr/lib/x86_64-linux-gnu/pam_wrapper/pam_matrix.so\n";
    }
    if (!getenv("LATCH_PAM_REEXEC")) {
        setenv("LATCH_PAM_REEXEC", "1", 1);
        setenv("PAM_WRAPPER", "1", 1);
        setenv("PAM_WRAPPER_SERVICE_DIR", services.c_str(), 1);
        setenv("PAM_MATRIX_PASSWD", passdb.c_str(), 1);
        setenv("LD_PRELOAD", "/usr/lib/x86_64-linux-gnu/libpam_wrapper.so", 1);
        execv("/proc/self/exe", argv);
        std::cerr << "could not re-exec under pam_wrapper\n";
        return 1;
    }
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
    fs::remove_all(root);
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
