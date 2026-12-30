#include "settings.hpp"

#include "contrast.hpp"
#include "control.hpp"
#include "lock_view.hpp"

#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDate>
#include <QDateTime>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTabWidget>
#include <QTime>
#include <QVBoxLayout>

#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>

namespace latch {
namespace {

std::string* string_field(Config& config, std::string_view key)
{
    if (key == "ui.prompt") {
        return &config.ui.prompt;
    }
    if (key == "ui.fail_text") {
        return &config.ui.fail_text;
    }
    if (key == "ui.other_output_text") {
        return &config.ui.other_output_text;
    }
    if (key == "ui.background") {
        return &config.ui.background;
    }
    if (key == "ui.foreground") {
        return &config.ui.foreground;
    }
    if (key == "ui.accent") {
        return &config.ui.accent;
    }
    if (key == "ui.error") {
        return &config.ui.error;
    }
    if (key == "ui.clock_format") {
        return &config.ui.clock_format;
    }
    if (key == "ui.date_format") {
        return &config.ui.date_format;
    }
    if (key == "ui.image") {
        return &config.ui.image;
    }
    if (key == "ui.font") {
        return &config.ui.font;
    }
    if (key == "auth.pam_service") {
        return &config.auth.pam_service;
    }
    return nullptr;
}

const std::string* string_field(const Config& config, std::string_view key)
{
    if (key == "ui.prompt") {
        return &config.ui.prompt;
    }
    if (key == "ui.fail_text") {
        return &config.ui.fail_text;
    }
    if (key == "ui.other_output_text") {
        return &config.ui.other_output_text;
    }
    if (key == "ui.background") {
        return &config.ui.background;
    }
    if (key == "ui.foreground") {
        return &config.ui.foreground;
    }
    if (key == "ui.accent") {
        return &config.ui.accent;
    }
    if (key == "ui.error") {
        return &config.ui.error;
    }
    if (key == "ui.clock_format") {
        return &config.ui.clock_format;
    }
    if (key == "ui.date_format") {
        return &config.ui.date_format;
    }
    if (key == "ui.image") {
        return &config.ui.image;
    }
    if (key == "ui.font") {
        return &config.ui.font;
    }
    if (key == "auth.pam_service") {
        return &config.auth.pam_service;
    }
    return nullptr;
}

bool* bool_field(Config& config, std::string_view key)
{
    if (key == "ui.reveal") {
        return &config.ui.reveal;
    }
    if (key == "ui.intro") {
        return &config.ui.intro;
    }
    if (key == "auth.reject_empty") {
        return &config.auth.reject_empty;
    }
    if (key == "logind.inhibit_sleep") {
        return &config.logind.inhibit_sleep;
    }
    if (key == "logind.inhibit_shutdown") {
        return &config.logind.inhibit_shutdown;
    }
    if (key == "logind.relock_on_resume") {
        return &config.logind.relock_on_resume;
    }
    if (key == "logind.honor_unlock_signal") {
        return &config.logind.honor_unlock_signal;
    }
    if (key == "logind.emit_unlock_signal") {
        return &config.logind.emit_unlock_signal;
    }
    if (key == "dbus.claim_screensaver") {
        return &config.dbus.claim_screensaver;
    }
    return nullptr;
}

const bool* bool_field(const Config& config, std::string_view key)
{
    if (key == "ui.reveal") {
        return &config.ui.reveal;
    }
    if (key == "ui.intro") {
        return &config.ui.intro;
    }
    if (key == "auth.reject_empty") {
        return &config.auth.reject_empty;
    }
    if (key == "logind.inhibit_sleep") {
        return &config.logind.inhibit_sleep;
    }
    if (key == "logind.inhibit_shutdown") {
        return &config.logind.inhibit_shutdown;
    }
    if (key == "logind.relock_on_resume") {
        return &config.logind.relock_on_resume;
    }
    if (key == "logind.honor_unlock_signal") {
        return &config.logind.honor_unlock_signal;
    }
    if (key == "logind.emit_unlock_signal") {
        return &config.logind.emit_unlock_signal;
    }
    if (key == "dbus.claim_screensaver") {
        return &config.dbus.claim_screensaver;
    }
    return nullptr;
}

int* int_field(Config& config, std::string_view key)
{
    if (key == "auth.fail_delay_ms") {
        return &config.auth.fail_delay_ms;
    }
    if (key == "idle.timeout_sec") {
        return &config.idle.timeout_sec;
    }
    if (key == "ui.cursor_hide_ms") {
        return &config.ui.cursor_hide_ms;
    }
    return nullptr;
}

const int* int_field(const Config& config, std::string_view key)
{
    if (key == "auth.fail_delay_ms") {
        return &config.auth.fail_delay_ms;
    }
    if (key == "idle.timeout_sec") {
        return &config.idle.timeout_sec;
    }
    if (key == "ui.cursor_hide_ms") {
        return &config.ui.cursor_hide_ms;
    }
    return nullptr;
}

void style_color_button(QPushButton* button, const std::string& hex)
{
    button->setText(QString::fromStdString(hex));
    const auto parsed = parse_color(hex);
    if (parsed) {
        button->setStyleSheet(QStringLiteral("background:%1; color:%2;")
                                  .arg(QString::fromStdString(hex))
                                  .arg(parsed->r + parsed->g + parsed->b > 380 ? "#111" : "#fff"));
    }
}

bool write_all(int fd, const char* data, std::size_t size)
{
    std::size_t written = 0;
    while (written < size) {
        const ssize_t n = write(fd, data + written, size - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        written += static_cast<std::size_t>(n);
    }
    return true;
}

std::expected<void, std::string> write_atomic_yaml(const std::filesystem::path& path, const std::string& yaml,
                                                   bool remove_when_empty, bool restrict_dir)
{
    const auto dir = path.parent_path();
    std::error_code ec;
    if (!dir.empty()) {
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            return std::unexpected(ec.message());
        }
        if (restrict_dir) {
            std::filesystem::permissions(dir, std::filesystem::perms::owner_all, ec);
        }
    }
    if (yaml.empty() && remove_when_empty) {
        std::filesystem::remove(path, ec);
        return {};
    }
    const std::string content = yaml.empty() ? std::string("version: 1\n") : yaml;
    const auto pattern = (dir.empty() ? std::filesystem::path(".") : dir) / (path.filename().string() + ".XXXXXX");
    std::string temporary = pattern.string();
    const int fd = mkstemp(temporary.data());
    if (fd < 0) {
        return std::unexpected("cannot write " + path.string());
    }
    if (fchmod(fd, 0600) != 0) {
        close(fd);
        std::filesystem::remove(temporary, ec);
        return std::unexpected("cannot write " + path.string());
    }
    const bool synced = write_all(fd, content.data(), content.size()) && fsync(fd) == 0;
    if (close(fd) != 0 || !synced) {
        std::filesystem::remove(temporary, ec);
        return std::unexpected("cannot write " + path.string());
    }
    std::filesystem::rename(temporary, path, ec);
    if (ec) {
        std::filesystem::remove(temporary, ec);
        return std::unexpected("cannot write " + path.string());
    }
    return {};
}

} // namespace

SettingsModel::SettingsModel(Config desired, Config baseline, std::optional<std::filesystem::path> only_file)
    : desired_(std::move(desired))
    , baseline_(std::move(baseline))
    , only_file_(std::move(only_file))
{
}

std::expected<SettingsModel, std::string> SettingsModel::open(LoadRequest request)
{
    auto effective = load_config(request);
    if (!effective) {
        return std::unexpected(effective.error());
    }
    if (request.only_file) {
        // Explicit --config sits directly on top of compiled defaults, not on
        // top of itself.
        return SettingsModel(effective->config, Config{}, request.only_file);
    }
    request.config_home.reset();
    auto base = load_config(request);
    if (!base) {
        return std::unexpected(base.error());
    }
    return SettingsModel(effective->config, base->config, std::nullopt);
}

Config& SettingsModel::desired()
{
    return desired_;
}

const Config& SettingsModel::desired() const
{
    return desired_;
}

const Config& SettingsModel::baseline() const
{
    return baseline_;
}

const std::optional<std::filesystem::path>& SettingsModel::only_file() const
{
    return only_file_;
}

bool SettingsModel::differs(std::string_view key) const
{
    if (const auto* left = string_field(desired_, key)) {
        return *left != *string_field(baseline_, key);
    }
    if (const auto* flag = bool_field(desired_, key)) {
        return *flag != *bool_field(baseline_, key);
    }
    if (const auto* num = int_field(desired_, key)) {
        return *num != *int_field(baseline_, key);
    }
    if (key == "ui.form") {
        return desired_.ui.form != baseline_.ui.form;
    }
    return false;
}

void SettingsModel::use_system(std::string_view key)
{
    if (auto* left = string_field(desired_, key)) {
        *left = *string_field(baseline_, key);
    } else if (auto* flag = bool_field(desired_, key)) {
        *flag = *bool_field(baseline_, key);
    } else if (auto* num = int_field(desired_, key)) {
        *num = *int_field(baseline_, key);
    } else if (key == "ui.form") {
        desired_.ui.form = baseline_.ui.form;
    }
}

void SettingsModel::restore_system()
{
    desired_ = baseline_;
}

std::expected<void, std::string> SettingsModel::save(const std::filesystem::path& config_home) const
{
    const auto yaml = sparse_overrides(desired_, baseline_);
    if (!yaml) {
        return std::unexpected(yaml.error());
    }
    if (only_file_) {
        return write_atomic_yaml(*only_file_, *yaml, false, false);
    }
    if (!config_home.is_absolute()) {
        return std::unexpected("config home must be absolute");
    }
    return write_atomic_yaml(config_home / "latch" / "config.yaml", *yaml, true, true);
}

SettingsWindow::SettingsWindow(SettingsModel model, std::filesystem::path config_home, QWidget* parent)
    : QWidget(parent)
    , model_(std::move(model))
    , home_(std::move(config_home))
{
    setWindowTitle(QStringLiteral("Latch Settings"));
    build();
}

SettingsModel& SettingsWindow::model()
{
    return model_;
}

LockView* SettingsWindow::preview() const
{
    return preview_;
}

void SettingsWindow::refresh()
{
    const QDateTime sample(QDate(2026, 11, 3), QTime(13, 45, 0));
    const QString clock_text = format_time_pattern(model_.desired().ui.clock_format, sample);
    const QString date_text = format_time_pattern(model_.desired().ui.date_format, sample);
    if (preview_) {
        preview_->apply(model_.desired(), true);
        preview_->set_clock(clock_text, date_text);
    }
    if (other_) {
        const bool other_field = model_.desired().ui.form == Form::All;
        other_->apply(model_.desired(), other_field);
        other_->set_clock(clock_text, date_text);
    }
}

void SettingsWindow::sync_widgets()
{
    for (const auto& control : colors_) {
        style_color_button(control.button, *control.field);
        control.reset->setEnabled(model_.differs(control.key));
    }
    if (clock_) {
        const QSignalBlocker block(clock_);
        const QString current_clock = QString::fromStdString(model_.desired().ui.clock_format);
        int idx = clock_->findData(current_clock);
        if (idx < 0) {
            clock_->addItem(current_clock, current_clock);
            idx = clock_->count() - 1;
        }
        clock_->setCurrentIndex(idx);
    }
    if (where_) {
        const QSignalBlocker block(where_);
        where_->setCurrentIndex(model_.desired().ui.form == Form::All ? 1 : 0);
    }
    if (prompt_) {
        const QSignalBlocker block(prompt_);
        prompt_->setText(QString::fromStdString(model_.desired().ui.prompt));
    }
    if (fail_) {
        const QSignalBlocker block(fail_);
        fail_->setText(QString::fromStdString(model_.desired().ui.fail_text));
    }
    if (empty_) {
        const QSignalBlocker block(empty_);
        empty_->setChecked(model_.desired().auth.reject_empty);
    }
    if (sleep_) {
        const QSignalBlocker block(sleep_);
        sleep_->setChecked(model_.desired().logind.inhibit_sleep);
    }
    if (shutdown_) {
        const QSignalBlocker block(shutdown_);
        shutdown_->setChecked(model_.desired().logind.inhibit_shutdown);
    }
    if (resume_) {
        const QSignalBlocker block(resume_);
        resume_->setChecked(model_.desired().logind.relock_on_resume);
    }
    if (honor_) {
        const QSignalBlocker block(honor_);
        honor_->setChecked(model_.desired().logind.honor_unlock_signal);
    }
}

void SettingsWindow::save()
{
    if (auto wrote = model_.save(home_); !wrote) {
        QMessageBox::warning(this, QStringLiteral("Latch Settings"), QString::fromStdString(wrote.error()));
        return;
    }
    std::string reply;
    if (ask_daemon("reload", reply, 2000) && reply.rfind("ERR", 0) == 0) {
        QMessageBox::warning(this, QStringLiteral("Latch Settings"),
                             QStringLiteral("Saved settings, but daemon reload failed: %1")
                                 .arg(QString::fromStdString(reply).trimmed()));
        return;
    }
    if (status_) {
        status_->setText(QStringLiteral("Saved"));
    }
}

void SettingsWindow::build()
{
    auto* root = new QVBoxLayout(this);
    auto* previews = new QHBoxLayout;
    preview_ = new LockView;
    other_ = new LockView;
    preview_->setFixedSize(360, 240);
    other_->setFixedSize(360, 240);
    previews->addWidget(preview_);
    previews->addWidget(other_);
    root->addLayout(previews);

    tabs_ = new QTabWidget;
    root->addWidget(tabs_);

    auto add_color = [&](QFormLayout* form, const char* label, std::string* field, const char* key) {
        auto* row = new QWidget;
        auto* box = new QHBoxLayout(row);
        box->setContentsMargins(0, 0, 0, 0);
        auto* button = new QPushButton(row);
        style_color_button(button, *field);
        auto* system = new QPushButton(QStringLiteral("Use system setting"), row);
        system->setEnabled(model_.differs(key));
        box->addWidget(button);
        box->addWidget(system);
        form->addRow(label, row);
        colors_.push_back(ColorControl{key, field, button, system});
        connect(button, &QPushButton::clicked, this, [this, field, key] {
            const QColor picked = QColorDialog::getColor(QColor(QString::fromStdString(*field)), this);
            if (!picked.isValid()) {
                return;
            }
            *field = picked.name().toStdString();
            sync_widgets();
            refresh();
            if (status_) {
                status_->clear();
            }
        });
        connect(system, &QPushButton::clicked, this, [this, key] {
            model_.use_system(key);
            sync_widgets();
            refresh();
            if (status_) {
                status_->clear();
            }
        });
    };

    auto* look = new QWidget;
    auto* look_form = new QFormLayout(look);
    add_color(look_form, "Background", &model_.desired().ui.background, "ui.background");
    add_color(look_form, "Text", &model_.desired().ui.foreground, "ui.foreground");
    add_color(look_form, "Accent", &model_.desired().ui.accent, "ui.accent");
    add_color(look_form, "Error", &model_.desired().ui.error, "ui.error");

    clock_ = new QComboBox;
    clock_->addItem(QStringLiteral("13:45"), QStringLiteral("%H:%M"));
    clock_->addItem(QStringLiteral("1:45 PM"), QStringLiteral("%I:%M %p"));
    clock_->addItem(QStringLiteral("13:45:00"), QStringLiteral("%H:%M:%S"));
    look_form->addRow("Clock", clock_);
    connect(clock_, &QComboBox::currentIndexChanged, this, [this] {
        model_.desired().ui.clock_format = clock_->currentData().toString().toStdString();
        refresh();
        if (status_) {
            status_->clear();
        }
    });

    where_ = new QComboBox;
    where_->addItem(QStringLiteral("The screen with the keyboard"));
    where_->addItem(QStringLiteral("Every screen"));
    look_form->addRow("Password appears on", where_);
    connect(where_, &QComboBox::currentIndexChanged, this, [this](int index) {
        model_.desired().ui.form = index == 1 ? Form::All : Form::Focused;
        refresh();
        if (status_) {
            status_->clear();
        }
    });

    tabs_->addTab(look, QStringLiteral("Look"));

    auto* unlock = new QWidget;
    auto* unlock_form = new QFormLayout(unlock);
    prompt_ = new QLineEdit;
    unlock_form->addRow("Prompt", prompt_);
    connect(prompt_, &QLineEdit::textChanged, this, [this](const QString& text) {
        model_.desired().ui.prompt = text.toStdString();
        refresh();
        if (status_) {
            status_->clear();
        }
    });
    fail_ = new QLineEdit;
    unlock_form->addRow("If the password is wrong", fail_);
    connect(fail_, &QLineEdit::textChanged, this, [this](const QString& text) {
        model_.desired().ui.fail_text = text.toStdString();
        refresh();
        if (status_) {
            status_->clear();
        }
    });
    empty_ = new QCheckBox(QStringLiteral("Reject an empty password"));
    unlock_form->addRow(empty_);
    connect(empty_, &QCheckBox::toggled, this, [this](bool on) {
        model_.desired().auth.reject_empty = on;
        if (status_) {
            status_->clear();
        }
    });
    tabs_->addTab(unlock, QStringLiteral("Unlock"));

    auto* when = new QWidget;
    auto* when_form = new QFormLayout(when);
    sleep_ = new QCheckBox(QStringLiteral("Lock before sleep"));
    when_form->addRow(sleep_);
    connect(sleep_, &QCheckBox::toggled, this, [this](bool on) {
        model_.desired().logind.inhibit_sleep = on;
        if (status_) {
            status_->clear();
        }
    });
    shutdown_ = new QCheckBox(QStringLiteral("Lock before shutdown"));
    when_form->addRow(shutdown_);
    connect(shutdown_, &QCheckBox::toggled, this, [this](bool on) {
        model_.desired().logind.inhibit_shutdown = on;
        if (status_) {
            status_->clear();
        }
    });
    resume_ = new QCheckBox(QStringLiteral("Ask again after resume"));
    when_form->addRow(resume_);
    connect(resume_, &QCheckBox::toggled, this, [this](bool on) {
        model_.desired().logind.relock_on_resume = on;
        if (status_) {
            status_->clear();
        }
    });
    honor_ = new QCheckBox(QStringLiteral("Allow unlock without a password when logind asks"));
    when_form->addRow(honor_);
    connect(honor_, &QCheckBox::toggled, this, [this](bool on) {
        model_.desired().logind.honor_unlock_signal = on;
        if (status_) {
            status_->clear();
        }
    });
    tabs_->addTab(when, QStringLiteral("When to lock"));

    auto* buttons = new QHBoxLayout;
    auto* restore = new QPushButton(QStringLiteral("Restore all system settings"));
    status_ = new QLabel;
    auto* save = new QPushButton(QStringLiteral("Save"));
    buttons->addWidget(restore);
    buttons->addStretch();
    buttons->addWidget(status_);
    buttons->addWidget(save);
    root->addLayout(buttons);
    connect(restore, &QPushButton::clicked, this, [this] {
        model_.restore_system();
        sync_widgets();
        refresh();
        if (status_) {
            status_->clear();
        }
    });
    connect(save, &QPushButton::clicked, this, [this] { this->save(); });

    sync_widgets();
    refresh();
}

} // namespace latch
