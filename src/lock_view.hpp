#pragma once

#include "compiler.hpp"
#include "config.hpp"
#include "session.hpp"

#include <QImage>
#include <QSize>
#include <QString>
#include <QWidget>

#include <string>

class QDateTime;
class QLabel;
class QLineEdit;

namespace latch {

QString format_time_pattern(const std::string& format, const QDateTime& when);

// The lock glass. The same widget is what the locker paints into a
// lock-role surface and what Settings shows in its preview.
class LockView : public QWidget {
public:
    explicit LockView(QWidget* parent = nullptr);

    void apply(const Config& config, bool show_field);
    void set_clock(const QString& clock, const QString& date);
    void set_typed(int count);
    void set_failed(bool failed);
    void set_fail_message(const QString& message);
    void set_checking(bool checking);
    void set_caps_lock(bool on);
    void set_focused(bool focused);
    void set_column_opacity(qreal opacity);

    QLineEdit* password_field() const;
    QLabel* clock_label() const;
    QLabel* fail_label() const;

protected:
    void resizeEvent(QResizeEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    void relayout();
    void restyle();
    void apply_fonts();
    void update_fail_label();
    const QImage& background_image(const QSize& target_pixels);

    Config config_{};
    bool show_field_ = true;
    bool failed_ = false;
    QString fail_message_;
    bool checking_ = false;
    bool focused_ = false;
    QLabel* clock_ = nullptr;
    QLabel* date_ = nullptr;
    QLabel* other_ = nullptr;
    QLineEdit* field_ = nullptr;
    QLabel* fail_ = nullptr;
    QLabel* caps_ = nullptr;
    QWidget* column_ = nullptr;
    std::string cached_image_path_;
    QSize cached_image_size_;
    QImage cached_image_;
    bool cached_image_valid_ = false;
};

// Render one lock frame into an XRGB8888 buffer. A QApplication must exist.
void render_lock_frame(const Config& config, const PaintRequest& request, uint8_t* pixels, int stride);

} // namespace latch
