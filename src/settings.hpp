// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#pragma once

#include "compiler.hpp"
#include "config.hpp"

#include <QWidget>

#include <expected>
#include <filesystem>
#include <optional>
#include <string>

class QTabWidget;

namespace latch {

class LockView;

// Edits the user file only. The system file stays the fallback.
class SettingsModel {
public:
    static std::expected<SettingsModel, std::string> open(LoadRequest request);

    Config& desired();
    const Config& desired() const;
    const Config& baseline() const;
    bool differs(std::string_view key) const;
    void use_system(std::string_view key);
    void restore_system();

    // Writes a sparse file, or removes it when nothing differs.
    std::expected<void, std::string> save(const std::filesystem::path& config_home) const;

private:
    SettingsModel(Config desired, Config baseline, std::optional<std::filesystem::path> only_file);
    Config desired_;
    Config baseline_;
    std::optional<std::filesystem::path> only_file_;
};

// Empty when the daemon applied the saved config or is not running.
// Otherwise a message that the file was saved but not applied.
std::string settings_reload_message();

class SettingsWindow : public QWidget {
public:
    explicit SettingsWindow(SettingsModel model, std::filesystem::path config_home, QWidget* parent = nullptr);

    SettingsModel& model();
    LockView* preview() const;
    void refresh();

private:
    void build();
    void save();

    SettingsModel model_;
    std::filesystem::path home_;
    LockView* preview_ = nullptr;
    LockView* other_ = nullptr;
    QTabWidget* tabs_ = nullptr;
};

} // namespace latch
