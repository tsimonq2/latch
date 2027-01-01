// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "lock_view.hpp"

#include "contrast.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QEvent>
#include <QFontDatabase>
#include <QGraphicsOpacityEffect>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QResizeEvent>

#include <algorithm>
#include <cstring>
#include <ctime>
#include <limits>

namespace latch {
namespace {

QString strftime_now(const std::string& format, const QDateTime& now)
{
    std::tm broken{};
    const std::time_t seconds = static_cast<std::time_t>(now.toSecsSinceEpoch());
    localtime_r(&seconds, &broken);
    char buffer[160] = {};
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
    const std::size_t wrote = strftime(buffer, sizeof buffer, format.c_str(), &broken);
#pragma GCC diagnostic pop
    if (wrote == 0) {
        return {};
    }
    return QString::fromLocal8Bit(buffer);
}

QColor parse_or(const std::string& text, const char* fallback)
{
    const auto color = parse_color(text);
    if (!color) {
        return QColor(fallback);
    }
    return QColor(color->r, color->g, color->b);
}

} // namespace

LockView::LockView(QWidget* parent)
    : QWidget(parent)
{
    column_ = new QWidget(this);
    clock_ = new QLabel(column_);
    date_ = new QLabel(column_);
    other_ = new QLabel(column_);
    field_ = new QLineEdit(column_);
    fail_ = new QLabel(column_);
    caps_ = new QLabel(this);
    clock_->setAlignment(Qt::AlignHCenter | Qt::AlignVCenter);
    date_->setAlignment(Qt::AlignHCenter | Qt::AlignTop);
    other_->setAlignment(Qt::AlignHCenter | Qt::AlignTop);
    other_->setWordWrap(true);
    fail_->setAlignment(Qt::AlignHCenter | Qt::AlignTop);
    fail_->setWordWrap(true);
    field_->setEchoMode(QLineEdit::Password);
    field_->setAccessibleName(QStringLiteral("Password"));
    field_->setClearButtonEnabled(false);
    field_->setFrame(false);
    apply(Config{}, true);
}

void LockView::apply(const Config& config, bool show_field)
{
    config_ = config;
    show_field_ = show_field;
    const QDateTime now = QDateTime::currentDateTime();
    set_clock(strftime_now(config.ui.clock_format, now), strftime_now(config.ui.date_format, now));
    field_->setPlaceholderText(QString::fromStdString(config.ui.prompt));
    other_->setText(QString::fromStdString(config.ui.other_output_text));
    fail_->setText(failed_ ? QString::fromStdString(fail_detail_.empty() ? config.ui.fail_text : fail_detail_)
                           : QString());
    field_->setVisible(show_field_);
    other_->setVisible(!show_field_);
    restyle();
    relayout();
    update();
}

void LockView::set_clock(const QString& clock, const QString& date)
{
    clock_->setText(clock);
    clock_->setAccessibleName(clock);
    date_->setText(date);
}

void LockView::set_typed(int count)
{
    // The real keystrokes live in the Wayland client. The preview and the
    // painted frame only need the length, so the bullets match.
    QString bullets;
    bullets.resize(std::max(0, count), QChar(0x2022));
    if (field_->text() != bullets) {
        field_->setText(bullets);
    }
}

void LockView::set_failed(bool failed, std::string_view detail)
{
    failed_ = failed;
    fail_detail_ = std::string(detail);
    const std::string& text = fail_detail_.empty() ? config_.ui.fail_text : fail_detail_;
    fail_->setText(failed ? QString::fromStdString(text) : QString());
    restyle();
    relayout();
}

void LockView::set_checking(bool checking)
{
    checking_ = checking;
    field_->setPlaceholderText(
        checking ? QStringLiteral("Checking…") : QString::fromStdString(config_.ui.prompt));
    restyle();
}

void LockView::set_caps_lock(bool on)
{
    caps_->setText(on ? QStringLiteral("Caps Lock") : QString());
}

void LockView::set_focused(bool focused)
{
    focused_ = focused;
    restyle();
}

void LockView::set_column_opacity(qreal opacity)
{
    // A QGraphicsOpacityEffect at full opacity makes QWidget::render() paint
    // the column at twice its offset. Attach the effect only while fading.
    if (opacity >= 0.999) {
        if (column_->graphicsEffect() != nullptr) {
            column_->setGraphicsEffect(nullptr);
        }
        return;
    }
    auto* effect = qobject_cast<QGraphicsOpacityEffect*>(column_->graphicsEffect());
    if (effect == nullptr) {
        effect = new QGraphicsOpacityEffect(column_);
        column_->setGraphicsEffect(effect);
    }
    effect->setOpacity(std::clamp(opacity, 0.0, 1.0));
}

QLineEdit* LockView::password_field() const
{
    return field_;
}

QLabel* LockView::clock_label() const
{
    return clock_;
}

QLabel* LockView::fail_label() const
{
    return fail_;
}

void LockView::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    relayout();
}

void LockView::paintEvent(QPaintEvent*)
{
    QPainter painter(this);
    painter.fillRect(rect(), parse_or(config_.ui.background, "#1a1c1e"));
    if (config_.ui.image.empty()) {
        return;
    }
    QImage picture(QString::fromStdString(config_.ui.image));
    if (picture.isNull()) {
        return;
    }
    painter.drawImage(rect(), picture);
}

void LockView::apply_fonts()
{
    const int clock_px = std::clamp(static_cast<int>(height() * 0.08), 56, 88);
    constexpr int date_px = 16;
    QFont clock_font = clock_->font();
    clock_font.setPixelSize(clock_px);
    clock_font.setWeight(QFont::Light);
    clock_font.setFeature(QFont::Tag("tnum"), 1);
    clock_->setFont(clock_font);
    QFont small = date_->font();
    small.setPixelSize(date_px);
    date_->setFont(small);
    other_->setFont(small);
    QFont fail_font = fail_->font();
    fail_font.setPixelSize(13);
    fail_->setFont(fail_font);
    caps_->setFont(fail_font);
}

void LockView::relayout()
{
    const int width = std::max(1, this->width());
    const int height = std::max(1, this->height());
    int column_width = width;
    if (width > 48) {
        column_width = std::min(420, width - 48);
    }
    column_width = std::clamp(column_width, 1, width);

    int clock_px = std::clamp(static_cast<int>(height * 0.08), 56, 88);
    constexpr int date_px = 16;
    int field_h = 44;
    constexpr int caps_h = 18;
    constexpr int caps_gap = 24;
    const int caps_top = std::max(0, height - caps_gap - caps_h);
    if (field_h > height) {
        field_h = height;
    }

    const int full_above = clock_px + 8 + date_px + 36;
    const bool show_clock = height >= full_above + field_h + caps_gap + caps_h;
    clock_->setVisible(show_clock);
    date_->setVisible(show_clock);
    if (!show_clock) {
        clock_px = 0;
    }
    const int field_y = show_clock ? full_above : 0;

    int fail_h = 0;
    if (!fail_->text().isEmpty()) {
        fail_->setGeometry(0, 0, column_width, 20);
        fail_h = std::max(20, fail_->heightForWidth(column_width));
    }

    // Center without the message, so that the field stays where it is when one
    // appears. Move up only when the message does not fit below the field.
    const int block_h = field_y + field_h;
    int y = std::max(0, (std::min(height, caps_top) - block_h) / 2);
    if (y + field_y + field_h > height) {
        y = std::max(0, height - field_y - field_h);
    }
    if (fail_h > 0) {
        const int missing = 8 + fail_h - (caps_top - (y + block_h));
        y = std::max(0, y - std::max(0, missing));
    }
    const int fail_top = y + field_y + field_h + 8;
    if (fail_h > 0) {
        fail_h = std::max(0, std::min(fail_h, caps_top - fail_top));
    }
    const int column_height = field_y + field_h + (fail_h > 0 ? 8 + fail_h : 0);
    const int x = std::max(0, (width - column_width) / 2);
    column_->setGeometry(x, y, column_width, std::max(field_h, column_height));
    clock_->setGeometry(0, 0, column_width, clock_px);
    date_->setGeometry(0, show_clock ? clock_px + 8 : 0, column_width, show_clock ? date_px : 0);
    field_->setGeometry(0, field_y, column_width, field_h);
    other_->setGeometry(0, field_y, column_width, field_h);
    fail_->setGeometry(0, field_y + field_h + 8, column_width, fail_h);
    caps_->setGeometry(x, caps_top, column_width, caps_h);
    apply_fonts();
}

void LockView::restyle()
{
    const QColor foreground = parse_or(config_.ui.foreground, "#f2f4f5");
    const QColor accent = parse_or(config_.ui.accent, "#4c8dff");
    const QColor error = parse_or(config_.ui.error, "#ffb4ab");
    QFont base = config_.ui.font.empty() ? QFontDatabase::systemFont(QFontDatabase::GeneralFont)
                                         : QFont(QString::fromStdString(config_.ui.font));
    base.setWeight(QFont::Normal);
    clock_->setFont(base);
    date_->setFont(base);
    other_->setFont(base);
    field_->setFont(base);
    fail_->setFont(base);
    caps_->setFont(base);
    apply_fonts();
    const QString fg = foreground.name();
    const QString dim = QStringLiteral("rgba(%1,%2,%3,0.70)")
                            .arg(foreground.red())
                            .arg(foreground.green())
                            .arg(foreground.blue());
    clock_->setStyleSheet(QStringLiteral("color:%1; background:transparent;").arg(fg));
    date_->setStyleSheet(QStringLiteral("color:%1; background:transparent;").arg(dim));
    other_->setStyleSheet(date_->styleSheet());
    caps_->setStyleSheet(date_->styleSheet());
    fail_->setStyleSheet(QStringLiteral("color:%1; background:transparent;").arg(error.name()));
    const bool emphasized = failed_ || field_->hasFocus() || focused_ || checking_;
    const QColor border = failed_ ? error : (emphasized ? accent : foreground);
    const int border_px = emphasized ? 2 : 1;
    const qreal border_alpha = emphasized ? 1.0 : 0.22;
    field_->setStyleSheet(QStringLiteral(
                              "QLineEdit {"
                              " color:%1;"
                              " background: rgba(%2,%3,%4,0.08);"
                              " border: %5px solid rgba(%6,%7,%8,%9);"
                              " border-radius: 12px;"
                              " padding: 0 16px;"
                              " selection-background-color: rgba(%10,%11,%12,0.35);"
                              "}")
                              .arg(fg)
                              .arg(foreground.red())
                              .arg(foreground.green())
                              .arg(foreground.blue())
                              .arg(border_px)
                              .arg(border.red())
                              .arg(border.green())
                              .arg(border.blue())
                              .arg(border_alpha)
                              .arg(accent.red())
                              .arg(accent.green())
                              .arg(accent.blue()));
    column_->setStyleSheet(QStringLiteral("background:transparent;"));
}

void render_lock_frame(const Config& config, const PaintRequest& request, uint8_t* pixels, int stride)
{
    const int width = request.width;
    const int height = request.height;
    if (width <= 0 || height <= 0 || pixels == nullptr || width > std::numeric_limits<int>::max() / 4 ||
        stride < width * 4) {
        return;
    }
    const int logical_width = request.logical_width > 0 ? request.logical_width : width;
    const int logical_height = request.logical_height > 0 ? request.logical_height : height;
    LockView view;
    view.setAttribute(Qt::WA_DontShowOnScreen);
    view.resize(logical_width, logical_height);
    view.apply(config, request.show_field);
    view.set_typed(request.typed);
    view.set_focused(request.focused);
    view.set_failed(request.failed, request.fail_message);
    view.set_checking(request.checking);
    view.set_caps_lock(request.caps_lock);
    view.set_column_opacity(1);
    QImage image(pixels, width, height, stride, QImage::Format_RGB32);
    image.setDevicePixelRatio(static_cast<qreal>(width) / static_cast<qreal>(logical_width));
    view.render(&image);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

} // namespace latch
