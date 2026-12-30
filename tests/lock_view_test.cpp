#include "check.hpp"
#include "lock_view.hpp"

#include <QApplication>
#include <QImage>
#include <QLabel>
#include <QLineEdit>

#include <algorithm>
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
    view.set_fail_message(QStringLiteral("Account locked"));
    CHECK(view.fail_label()->text() == QStringLiteral("Account locked"));
    view.set_failed(false);
    CHECK(view.fail_label()->text().isEmpty());
    CHECK(view.password_field()->y() == field_y);

    // Regression test for H2: rendered column must be horizontally centered at
    // both 1x and 2x scale (not double-offset into the bottom-right corner).
    for (int scale : {1, 2}) {
        latch::PaintRequest request;
        request.logical_width = 1280;
        request.logical_height = 720;
        request.width = 1280 * scale;
        request.height = 720 * scale;
        request.show_field = true;
        request.focused = true;
        request.typed = 3;
        request.failed = true;
        QImage image(request.width, request.height, QImage::Format_RGB32);
        latch::render_lock_frame(config, request, image.bits(), static_cast<int>(image.bytesPerLine()));
        const QColor background(0x1a, 0x1c, 0x1e);
        const QColor corner = image.pixelColor(1, 1);
        CHECK(std::abs(corner.red() - background.red()) <= 2);
        CHECK(std::abs(corner.blue() - background.blue()) <= 2);

        const QRgb bg = image.pixel(0, 0);
        int minx = image.width();
        int maxx = -1;
        for (int y = 0; y < image.height(); ++y) {
            for (int x = 0; x < image.width(); ++x) {
                if (image.pixel(x, y) != bg) {
                    minx = std::min(minx, x);
                    maxx = std::max(maxx, x);
                }
            }
        }
        CHECK(minx < maxx);
        const int expected_left = ((1280 - 420) / 2) * scale;
        const int expected_right = ((1280 + 420) / 2) * scale;
        CHECK(std::abs(minx - expected_left) <= 8 * scale);
        CHECK(std::abs(maxx - expected_right) <= 8 * scale);
    }

    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
