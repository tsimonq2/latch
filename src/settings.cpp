// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "settings.hpp"

#include "auth.hpp"
#include "contrast.hpp"
#include "control.hpp"
#include "lock_view.hpp"

#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSlider>
#include <QTabWidget>
#include <QVBoxLayout>

#include <fstream>
#include <filesystem>
#include <system_error>

#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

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
    return string_field(const_cast<Config&>(config), key);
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
    if (key == "dbus.claim_screensaver") {
        return &config.dbus.claim_screensaver;
    }
    return nullptr;
}

// The file that a save must replace, so that a symlink keeps pointing at it.
std::filesystem::path save_target(std::filesystem::path path)
{
    std::error_code existing;
    if (auto target = std::filesystem::canonical(path, existing); !existing) {
        return target;
    }
    // The target does not exist yet. Follow the links by hand. A ".." must
    // stay in the path, because it follows the directory a link points to.
    for (int hop = 0; hop < 40; ++hop) {
        std::error_code ec;
        if (!std::filesystem::is_symlink(path, ec) || ec) {
            return path;
        }
        auto next = std::filesystem::read_symlink(path, ec);
        if (ec) {
            return path;
        }
        if (next.is_relative()) {
            next = path.parent_path() / next;
        }
        path = std::move(next);
    }
    return path;
}

// A saved file that the loader refuses would stop the next lock. Find out
// before the file that works is replaced.
std::expected<void, std::string> replace_with_loadable(const std::string& temporary, const std::filesystem::path& path)
{
    std::error_code ec;
    LoadRequest check;
    check.only_file = temporary;
    if (auto readable = load_config(check); !readable) {
        std::filesystem::remove(temporary, ec);
        return std::unexpected("the saved configuration cannot be used: " + readable.error());
    }
    std::filesystem::rename(temporary, path, ec);
    if (ec) {
        std::filesystem::remove(temporary, ec);
        return std::unexpected("cannot write " + path.string());
    }
    return {};
}

QPushButton* color_button(const std::string& hex, QWidget* parent)
{
    auto* button = new QPushButton(QString::fromStdString(hex), parent);
    const auto parsed = parse_color(hex);
    if (parsed) {
        button->setStyleSheet(QStringLiteral("background:%1; color:%2;")
                                  .arg(QString::fromStdString(hex))
                                  .arg(parsed->r + parsed->g + parsed->b > 380 ? "#111" : "#fff"));
    }
    return button;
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

bool SettingsModel::differs(std::string_view key) const
{
    if (const auto* left = string_field(desired_, key)) {
        return *left != *string_field(baseline_, key);
    }
    if (const auto* flag = bool_field(const_cast<Config&>(desired_), key)) {
        return *flag != *bool_field(const_cast<Config&>(baseline_), key);
    }
    if (key == "idle.timeout_sec") {
        return desired_.idle.timeout_sec != baseline_.idle.timeout_sec;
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
    } else if (key == "idle.timeout_sec") {
        desired_.idle.timeout_sec = baseline_.idle.timeout_sec;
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
    if (!valid_pam_service_name(desired_.auth.pam_service)) {
        return std::unexpected("auth.pam_service is not a valid PAM service name");
    }
    if (desired_.auth.fail_delay_ms < 0 || desired_.auth.fail_delay_ms > 10000) {
        return std::unexpected("auth.fail_delay_ms must be between 0 and 10000");
    }
    const auto yaml = sparse_overrides(desired_, baseline_);
    if (!yaml) {
        return std::unexpected(yaml.error());
    }
    if (only_file_) {
        const auto path = save_target(*only_file_);
        const auto dir = path.parent_path();
        std::error_code ec;
        if (!dir.empty()) {
            std::filesystem::create_directories(dir, ec);
            if (ec) {
                return std::unexpected(ec.message());
            }
        }
        const std::string body = yaml->empty() ? "version: 1\n" : *yaml;
        const auto pattern = (dir / (path.filename().string() + ".XXXXXX")).string();
        std::string temporary = pattern;
        const int fd = mkstemp(temporary.data());
        if (fd < 0) {
            return std::unexpected("cannot write " + path.string());
        }
        if (fchmod(fd, 0600) != 0) {
            close(fd);
            std::filesystem::remove(temporary, ec);
            return std::unexpected("cannot write " + path.string());
        }
        const auto written = write(fd, body.data(), body.size());
        const bool synced = written == static_cast<ssize_t>(body.size()) && fsync(fd) == 0;
        if (close(fd) != 0 || !synced) {
            std::filesystem::remove(temporary, ec);
            return std::unexpected("cannot write " + path.string());
        }
        return replace_with_loadable(temporary, path);
    }
    if (!config_home.is_absolute()) {
        return std::unexpected("config home must be absolute");
    }
    const auto dir = config_home / "latch";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return std::unexpected(ec.message());
    }
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all, ec);
    const auto path = save_target(dir / "config.yaml");
    if (yaml->empty()) {
        std::filesystem::remove(path, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            return std::unexpected(ec.message());
        }
        return {};
    }
    const auto pattern = (dir / "config.yaml.XXXXXX").string();
    std::string temporary = pattern;
    const int fd = mkstemp(temporary.data());
    if (fd < 0) {
        return std::unexpected("cannot write " + path.string());
    }
    if (fchmod(fd, 0600) != 0) {
        close(fd);
        std::filesystem::remove(temporary, ec);
        return std::unexpected("cannot write " + path.string());
    }
    const auto written = write(fd, yaml->data(), yaml->size());
    const bool synced = written == static_cast<ssize_t>(yaml->size()) && fsync(fd) == 0;
    if (close(fd) != 0 || !synced) {
        std::filesystem::remove(temporary, ec);
        return std::unexpected("cannot write " + path.string());
    }
    return replace_with_loadable(temporary, path);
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
    if (preview_) {
        preview_->apply(model_.desired(), model_.desired().ui.form == Form::All || true);
        preview_->set_clock(QStringLiteral("13:45"), QStringLiteral("Tuesday, November 3"));
    }
    if (other_) {
        const bool other_field = model_.desired().ui.form == Form::All;
        other_->apply(model_.desired(), other_field);
    }
}

std::string settings_reload_message()
{
    std::string reply;
    if (!ask_daemon("reload", reply)) {
        return {};
    }
    while (!reply.empty() && (reply.back() == '\n' || reply.back() == '\r')) {
        reply.pop_back();
    }
    if (reply.rfind("ERR", 0) == 0) {
        return "Saved, but the running daemon did not apply the new settings.";
    }
    return {};
}

void SettingsWindow::save()
{
    if (auto wrote = model_.save(home_); !wrote) {
        QMessageBox::warning(this, QStringLiteral("Latch Settings"), QString::fromStdString(wrote.error()));
        return;
    }
    const auto reload = settings_reload_message();
    if (!reload.empty()) {
        QMessageBox::warning(this, QStringLiteral("Latch Settings"), QString::fromStdString(reload));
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
    refresh();

    tabs_ = new QTabWidget;
    root->addWidget(tabs_);

    auto add_color = [&](QFormLayout* form, const char* label, std::string* field, const char* key) {
        auto* row = new QWidget;
        auto* box = new QHBoxLayout(row);
        box->setContentsMargins(0, 0, 0, 0);
        auto* button = color_button(*field, row);
        auto* system = new QPushButton(QStringLiteral("Use system setting"), row);
        box->addWidget(button);
        box->addWidget(system);
        form->addRow(label, row);
        connect(button, &QPushButton::clicked, this, [=, this] {
            const QColor picked = QColorDialog::getColor(QColor(QString::fromStdString(*field)), this);
            if (!picked.isValid()) {
                return;
            }
            *field = picked.name().toStdString();
            button->setText(picked.name());
            refresh();
        });
        connect(system, &QPushButton::clicked, this, [=, this] {
            model_.use_system(key);
            button->setText(QString::fromStdString(*field));
            refresh();
        });
    };

    auto* look = new QWidget;
    auto* look_form = new QFormLayout(look);
    add_color(look_form, "Background", &model_.desired().ui.background, "ui.background");
    add_color(look_form, "Text", &model_.desired().ui.foreground, "ui.foreground");
    add_color(look_form, "Accent", &model_.desired().ui.accent, "ui.accent");
    add_color(look_form, "Error", &model_.desired().ui.error, "ui.error");

    auto* clock = new QComboBox;
    clock->addItem(QStringLiteral("13:45"), QStringLiteral("%H:%M"));
    clock->addItem(QStringLiteral("1:45 PM"), QStringLiteral("%I:%M %p"));
    clock->addItem(QStringLiteral("13:45:00"), QStringLiteral("%H:%M:%S"));
    const QString current_clock = QString::fromStdString(model_.desired().ui.clock_format);
    const int clock_index = clock->findData(current_clock);
    if (clock_index >= 0) {
        clock->setCurrentIndex(clock_index);
    }
    look_form->addRow("Clock", clock);
    connect(clock, &QComboBox::currentIndexChanged, this, [this, clock] {
        model_.desired().ui.clock_format = clock->currentData().toString().toStdString();
        refresh();
    });

    auto* where = new QComboBox;
    where->addItem(QStringLiteral("The screen with the keyboard"));
    where->addItem(QStringLiteral("Every screen"));
    where->setCurrentIndex(model_.desired().ui.form == Form::All ? 1 : 0);
    look_form->addRow("Password appears on", where);
    connect(where, &QComboBox::currentIndexChanged, this, [this](int index) {
        model_.desired().ui.form = index == 1 ? Form::All : Form::Focused;
        refresh();
    });

    tabs_->addTab(look, QStringLiteral("Look"));

    auto* unlock = new QWidget;
    auto* unlock_form = new QFormLayout(unlock);
    auto* prompt = new QLineEdit(QString::fromStdString(model_.desired().ui.prompt));
    unlock_form->addRow("Prompt", prompt);
    connect(prompt, &QLineEdit::textChanged, this, [this](const QString& text) {
        model_.desired().ui.prompt = text.toStdString();
        refresh();
    });
    auto* fail = new QLineEdit(QString::fromStdString(model_.desired().ui.fail_text));
    unlock_form->addRow("If the password is wrong", fail);
    connect(fail, &QLineEdit::textChanged, this,
            [this](const QString& text) { model_.desired().ui.fail_text = text.toStdString(); });
    auto* empty = new QCheckBox(QStringLiteral("Reject an empty password"));
    empty->setChecked(model_.desired().auth.reject_empty);
    unlock_form->addRow(empty);
    connect(empty, &QCheckBox::toggled, this, [this](bool on) { model_.desired().auth.reject_empty = on; });
    auto* pam = new QLineEdit(QString::fromStdString(model_.desired().auth.pam_service));
    unlock_form->addRow("PAM service", pam);
    connect(pam, &QLineEdit::textChanged, this,
            [this](const QString& text) { model_.desired().auth.pam_service = text.toStdString(); });
    tabs_->addTab(unlock, QStringLiteral("Unlock"));

    auto* when = new QWidget;
    auto* when_form = new QFormLayout(when);
    auto* sleep = new QCheckBox(QStringLiteral("Lock before sleep"));
    sleep->setChecked(model_.desired().logind.inhibit_sleep);
    when_form->addRow(sleep);
    connect(sleep, &QCheckBox::toggled, this, [this](bool on) { model_.desired().logind.inhibit_sleep = on; });
    auto* shutdown = new QCheckBox(QStringLiteral("Lock before shutdown"));
    shutdown->setChecked(model_.desired().logind.inhibit_shutdown);
    when_form->addRow(shutdown);
    connect(shutdown, &QCheckBox::toggled, this,
            [this](bool on) { model_.desired().logind.inhibit_shutdown = on; });
    auto* resume = new QCheckBox(QStringLiteral("Ask again after resume"));
    resume->setChecked(model_.desired().logind.relock_on_resume);
    when_form->addRow(resume);
    connect(resume, &QCheckBox::toggled, this, [this](bool on) { model_.desired().logind.relock_on_resume = on; });
    auto* honor = new QCheckBox(QStringLiteral("Allow unlock without a password when logind asks"));
    honor->setChecked(model_.desired().logind.honor_unlock_signal);
    when_form->addRow(honor);
    connect(honor, &QCheckBox::toggled, this, [this](bool on) { model_.desired().logind.honor_unlock_signal = on; });
    tabs_->addTab(when, QStringLiteral("When to lock"));

    auto* buttons = new QHBoxLayout;
    auto* restore = new QPushButton(QStringLiteral("Restore all system settings"));
    auto* save = new QPushButton(QStringLiteral("Save"));
    buttons->addWidget(restore);
    buttons->addStretch();
    buttons->addWidget(save);
    root->addLayout(buttons);
    connect(restore, &QPushButton::clicked, this, [this] {
        model_.restore_system();
        refresh();
    });
    connect(save, &QPushButton::clicked, this, [this] { this->save(); });
}

} // namespace latch
