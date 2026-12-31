#include "check.hpp"
#include "logind.hpp"

#include <QCoreApplication>

#include <iostream>

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    latch::SystemLogin1 login;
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
