// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "check.hpp"
#include "lock_view.hpp"

#include <QApplication>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QRect>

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
    // Measured in the whole view: the column itself could move.
    const auto field_top = [&view] { return view.password_field()->mapTo(&view, QPoint(0, 0)).y(); };
    const int field_y = field_top();
    view.set_failed(true);
    CHECK(view.fail_label()->text() == QStringLiteral("Nope"));
    CHECK(field_top() == field_y);
    view.set_failed(true, "Account locked");
    CHECK(view.fail_label()->text() == QStringLiteral("Account locked"));
    view.set_failed(true,
                    "This account is locked. Contact the administrator and wait fifteen minutes "
                    "before trying the password again.");
    CHECK(view.fail_label()->wordWrap());
    CHECK(view.fail_label()->height() > 20);
    CHECK(field_top() == field_y);
    view.set_failed(false);
    CHECK(view.fail_label()->text().isEmpty());
    CHECK(field_top() == field_y);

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

    auto field_span = [&](int width, int height) {
        latch::PaintRequest paint;
        paint.width = width;
        paint.height = height;
        paint.logical_width = width;
        paint.logical_height = height;
        paint.show_field = true;
        paint.focused = true;
        paint.typed = 4;
        QImage image(width, height, QImage::Format_RGB32);
        image.fill(QColor(0x1a, 0x1c, 0x1e));
        latch::render_lock_frame(config, paint, image.bits(), image.bytesPerLine());
        const QColor accent(0x4c, 0x8d, 0xff);
        int min_x = width;
        int max_x = -1;
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                const QColor pixel = image.pixelColor(x, y);
                if (std::abs(pixel.red() - accent.red()) <= 24 &&
                    std::abs(pixel.green() - accent.green()) <= 24 &&
                    std::abs(pixel.blue() - accent.blue()) <= 24) {
                    min_x = std::min(min_x, x);
                    max_x = std::max(max_x, x);
                }
            }
        }
        return std::pair<int, int>{min_x, max_x};
    };
    const auto span_720 = field_span(1280, 720);
    CHECK(span_720.first >= 420);
    CHECK(span_720.second <= 860);
    CHECK(span_720.first < span_720.second);
    const int center_720 = (span_720.first + span_720.second) / 2;
    CHECK(std::abs(center_720 - 640) <= 8);
    const auto span_1080 = field_span(1920, 1080);
    CHECK(span_1080.first < span_1080.second);
    CHECK(span_1080.first >= 740);
    CHECK(span_1080.second <= 1180);
    const int center_1080 = (span_1080.first + span_1080.second) / 2;
    CHECK(std::abs(center_1080 - 960) <= 8);

    auto mapped = [](QWidget* child, QWidget* root) {
        const QPoint top = child->mapTo(root, QPoint(0, 0));
        return QRect(top, child->size());
    };
    auto check_fit = [&](int width, int height, bool failed) {
        latch::LockView small;
        small.resize(width, height);
        small.apply(config, true);
        if (failed) {
            small.set_failed(true,
                             "This account is locked. Contact the administrator and wait fifteen "
                             "minutes before trying the password again.");
        }
        small.set_caps_lock(true);
        const QRect bounds(0, 0, width, height);
        const QRect field = mapped(small.password_field(), &small);
        CHECK(bounds.contains(field));
        CHECK(field.width() > 0);
        CHECK(field.height() > 0);
        const QRect fail = mapped(small.fail_label(), &small);
        if (failed && fail.height() > 0) {
            CHECK(!field.intersects(fail));
            CHECK(bounds.contains(fail));
        }
        // The view is never shown, so ask only whether the layout hid the clock.
        CHECK(!field.intersects(mapped(small.clock_label(), &small)) ||
              !small.clock_label()->isVisibleTo(&small));
    };
    check_fit(200, 120, false);
    check_fit(360, 240, true);
    check_fit(800, 600, true);

    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
