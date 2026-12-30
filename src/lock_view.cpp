#include "lock_view.hpp"

#include "contrast.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QEvent>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QGraphicsOpacityEffect>
#include <QImageReader>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QResizeEvent>

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <limits>
#include <memory>

namespace latch {
namespace {

constexpr int kMaxImageDim = 16384;
constexpr std::int64_t kMaxImagePixels = 64LL * 1024 * 1024;
constexpr int kMaxImageAllocMb = 128;

QColor parse_or(const std::string& text, const char* fallback)
{
    const auto color = parse_color(text);
    if (!color) {
        return QColor(fallback);
    }
    return QColor(color->r, color->g, color->b);
}

QImage load_cover_image(const std::string& path, const QSize& target_pixels)
{
    if (path.empty() || !target_pixels.isValid() || target_pixels.isEmpty()) {
        return {};
    }
    QImageReader::setAllocationLimit(kMaxImageAllocMb);
    QImageReader reader(QString::fromStdString(path));
    reader.setAutoTransform(true);
    const QSize source = reader.size();
    if (source.isValid()) {
        if (source.width() <= 0 || source.height() <= 0 || source.width() > kMaxImageDim ||
            source.height() > kMaxImageDim ||
            static_cast<std::int64_t>(source.width()) * static_cast<std::int64_t>(source.height()) > kMaxImagePixels) {
            return {};
        }
        const QSize scaled = source.scaled(target_pixels, Qt::KeepAspectRatioByExpanding);
        if (scaled.width() < source.width() && scaled.height() < source.height()) {
            reader.setScaledSize(scaled);
        }
    }
    QImage picture = reader.read();
    if (picture.isNull()) {
        return {};
    }
    QImage covered = picture.scaled(target_pixels, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
    const int x = std::max(0, (covered.width() - target_pixels.width()) / 2);
    const int y = std::max(0, (covered.height() - target_pixels.height()) / 2);
    return covered.copy(x, y, std::min(target_pixels.width(), covered.width()),
                        std::min(target_pixels.height(), covered.height()));
}

class FrameCache : public QObject {
public:
    explicit FrameCache(QObject* parent)
        : QObject(parent)
        , view(std::make_unique<LockView>())
    {
        view->setAttribute(Qt::WA_DontShowOnScreen);
    }

    std::unique_ptr<LockView> view;
};

LockView& cached_lock_view()
{
    auto* app = QCoreApplication::instance();
    constexpr char kProp[] = "_latch_frame_cache";
    if (auto* existing = app->findChild<QObject*>(QString::fromLatin1(kProp), Qt::FindDirectChildrenOnly)) {
        return *static_cast<FrameCache*>(existing)->view;
    }
    auto* cache = new FrameCache(app);
    cache->setObjectName(QString::fromLatin1(kProp));
    return *cache->view;
}

} // namespace

QString format_time_pattern(const std::string& format, const QDateTime& when)
{
    std::tm broken{};
    const std::time_t seconds = static_cast<std::time_t>(when.toSecsSinceEpoch());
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
    date_->setAlignment(Qt::AlignHCenter | Qt::AlignVCenter);
    other_->setAlignment(Qt::AlignHCenter | Qt::AlignTop);
    other_->setWordWrap(true);
    fail_->setAlignment(Qt::AlignHCenter | Qt::AlignVCenter);
    fail_->setWordWrap(true);
    caps_->setAlignment(Qt::AlignHCenter | Qt::AlignVCenter);
    field_->setEchoMode(QLineEdit::Password);
    field_->setAccessibleName(QStringLiteral("Password"));
    field_->setClearButtonEnabled(false);
    field_->setFrame(false);
    apply(Config{}, true);
}

void LockView::apply(const Config& config, bool show_field)
{
    if (config.ui.image != config_.ui.image) {
        cached_image_valid_ = false;
    }
    config_ = config;
    show_field_ = show_field;
    const QDateTime now = QDateTime::currentDateTime();
    set_clock(format_time_pattern(config.ui.clock_format, now), format_time_pattern(config.ui.date_format, now));
    field_->setPlaceholderText(checking_ ? QStringLiteral("Checking…") : QString::fromStdString(config.ui.prompt));
    other_->setText(QString::fromStdString(config.ui.other_output_text));
    update_fail_label();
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

void LockView::update_fail_label()
{
    if (!failed_) {
        fail_->setText(QString());
        return;
    }
    if (!fail_message_.isEmpty()) {
        fail_->setText(fail_message_);
    } else {
        fail_->setText(QString::fromStdString(config_.ui.fail_text));
    }
}

void LockView::set_failed(bool failed)
{
    failed_ = failed;
    if (!failed_) {
        fail_message_.clear();
    }
    update_fail_label();
    restyle();
}

void LockView::set_fail_message(const QString& message)
{
    fail_message_ = message;
    update_fail_label();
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
    // Avoid attaching QGraphicsOpacityEffect at full opacity: QWidget::render()
    // into an offscreen QImage double-applies the child offset with an effect.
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

const QImage& LockView::background_image(const QSize& target_pixels)
{
    if (!cached_image_valid_ || cached_image_path_ != config_.ui.image || cached_image_size_ != target_pixels) {
        cached_image_path_ = config_.ui.image;
        cached_image_size_ = target_pixels;
        cached_image_ = load_cover_image(config_.ui.image, target_pixels);
        cached_image_valid_ = true;
    }
    return cached_image_;
}

void LockView::paintEvent(QPaintEvent*)
{
    QPainter painter(this);
    painter.fillRect(rect(), parse_or(config_.ui.background, "#1a1c1e"));
    if (config_.ui.image.empty()) {
        return;
    }
    const qreal dpr = painter.device() != nullptr ? painter.device()->devicePixelRatioF() : devicePixelRatioF();
    const QSize target_pixels(std::max(1, static_cast<int>(width() * dpr + 0.5)),
                              std::max(1, static_cast<int>(height() * dpr + 0.5)));
    const QImage& picture = background_image(target_pixels);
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
    apply_fonts();
    const int width = this->width();
    const int height = this->height();
    const int column_width = std::min(420, std::max(120, width - 48));
    const int clock_px = std::clamp(static_cast<int>(height * 0.08), 56, 88);
    const int clock_h = std::max(clock_px, clock_->fontMetrics().height() + 4);
    const int date_h = std::max(24, date_->fontMetrics().height() + 4);
    constexpr int field_h = 44;
    const int fail_h = std::max(24, fail_->fontMetrics().height() * 2 + 4);
    const int caps_h = std::max(20, caps_->fontMetrics().height() + 4);
    const int column_height = clock_h + 6 + date_h + 32 + field_h + 8 + fail_h;
    const int x = std::max(0, (width - column_width) / 2);
    int y = static_cast<int>(height * 0.46) - column_height / 2;
    y = std::max(24, y);
    column_->setGeometry(x, y, column_width, column_height);
    clock_->setGeometry(0, 0, column_width, clock_h);
    date_->setGeometry(0, clock_h + 6, column_width, date_h);
    const int field_y = clock_h + 6 + date_h + 32;
    field_->setGeometry(0, field_y, column_width, field_h);
    other_->setGeometry(0, field_y, column_width, std::max(field_h, date_h * 2));
    fail_->setGeometry(0, field_y + field_h + 8, column_width, fail_h);
    caps_->setGeometry(x, std::max(0, height - 24 - caps_h), column_width, caps_h);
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
    LockView& view = cached_lock_view();
    if (view.width() != logical_width || view.height() != logical_height) {
        view.resize(logical_width, logical_height);
    }
    view.set_checking(request.checking);
    view.set_failed(request.failed);
    view.set_fail_message(QString::fromStdString(request.fail_message));
    view.set_focused(request.focused);
    view.apply(config, request.show_field);
    view.set_typed(request.typed);
    view.set_caps_lock(request.caps_lock);
    view.set_column_opacity(1);
    QImage image(pixels, width, height, stride, QImage::Format_RGB32);
    image.setDevicePixelRatio(static_cast<qreal>(width) / static_cast<qreal>(logical_width));
    view.render(&image);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

} // namespace latch
