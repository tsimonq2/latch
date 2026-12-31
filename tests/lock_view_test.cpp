#include "check.hpp"
#include "lock_view.hpp"

#include <QApplication>
#include <QLabel>
#include <QLineEdit>

#include <cstdlib>
#include <iostream>

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    latch::LockView view;
    view.resize(800, 600);
    latch::Config config;
    config.ui.prompt = "Phrase";
    config.ui.fail_text = "Nope";
    view.apply(config, true);
    view.set_clock(QStringLiteral("13:45"), QStringLiteral("Tuesday"));
    CHECK(view.clock_label()->text() == QStringLiteral("13:45"));
    CHECK(view.password_field()->placeholderText() == QStringLiteral("Phrase"));
    CHECK(view.password_field()->accessibleName() == QStringLiteral("Password"));
    const int field_y = view.password_field()->y();
    view.set_failed(true);
    CHECK(view.fail_label()->text() == QStringLiteral("Nope"));
    CHECK(view.password_field()->y() == field_y);
    view.set_failed(true, "Account locked");
    CHECK(view.fail_label()->text() == QStringLiteral("Account locked"));
    view.set_failed(true,
                    "This account is locked. Contact the administrator and wait fifteen minutes "
                    "before trying the password again.");
    CHECK(view.fail_label()->wordWrap());
    CHECK(view.fail_label()->height() > 20);
    CHECK(view.password_field()->y() == field_y);
    view.set_failed(false);
    CHECK(view.fail_label()->text().isEmpty());
    CHECK(view.password_field()->y() == field_y);

    latch::PaintRequest request;
    request.width = 200;
    request.height = 120;
    request.show_field = true;
    request.typed = 3;
    QImage image(request.width, request.height, QImage::Format_RGB32);
    latch::render_lock_frame(config, request, image.bits(), image.bytesPerLine());
    const QColor background(0x1a, 0x1c, 0x1e);
    const QColor corner = image.pixelColor(1, 1);
    CHECK(std::abs(corner.red() - background.red()) <= 2);
    CHECK(std::abs(corner.blue() - background.blue()) <= 2);

    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
