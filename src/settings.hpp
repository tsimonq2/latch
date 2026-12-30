#pragma once

#include "compiler.hpp"
#include "config.hpp"

#include <QWidget>

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTabWidget;

namespace latch {

class LockView;

// Edits the user file only (or an explicit --config file). The system file stays the fallback.
class SettingsModel {
public:
    static std::expected<SettingsModel, std::string> open(LoadRequest request);

    Config& desired();
    const Config& desired() const;
    const Config& baseline() const;
    const std::optional<std::filesystem::path>& only_file() const;
    bool differs(std::string_view key) const;
    void use_system(std::string_view key);
    void restore_system();

    // Writes a sparse file (or removes it when nothing differs in XDG mode).
    std::expected<void, std::string> save(const std::filesystem::path& config_home) const;

private:
    SettingsModel(Config desired, Config baseline, std::optional<std::filesystem::path> only_file);
    Config desired_;
    Config baseline_;
    std::optional<std::filesystem::path> only_file_;
};

class SettingsWindow : public QWidget {
public:
    explicit SettingsWindow(SettingsModel model, std::filesystem::path config_home, QWidget* parent = nullptr);

    SettingsModel& model();
    LockView* preview() const;
    void refresh();
    void sync_widgets();

private:
    struct ColorControl {
        std::string key;
        std::string* field = nullptr;
        QPushButton* button = nullptr;
        QPushButton* reset = nullptr;
    };

    void build();
    void save();

    SettingsModel model_;
    std::filesystem::path home_;
    LockView* preview_ = nullptr;
    LockView* other_ = nullptr;
    QTabWidget* tabs_ = nullptr;
    std::vector<ColorControl> colors_;
    QComboBox* clock_ = nullptr;
    QComboBox* where_ = nullptr;
    QLineEdit* prompt_ = nullptr;
    QLineEdit* fail_ = nullptr;
    QCheckBox* empty_ = nullptr;
    QCheckBox* sleep_ = nullptr;
    QCheckBox* shutdown_ = nullptr;
    QCheckBox* resume_ = nullptr;
    QCheckBox* honor_ = nullptr;
    QLabel* status_ = nullptr;
};

} // namespace latch
