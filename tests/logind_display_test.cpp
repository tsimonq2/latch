#include "check.hpp"
#include "logind.hpp"

#include <QCoreApplication>

#include <chrono>
#include <cstdlib>
#include <iostream>

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    latch::SystemLogin1 login;
    if (std::getenv("LATCH_HINT_DELAY") != nullptr) {
        const auto started = std::chrono::steady_clock::now();
        login.set_locked(true);
        const auto elapsed = std::chrono::steady_clock::now() - started;
        CHECK(elapsed < std::chrono::seconds(1));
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
