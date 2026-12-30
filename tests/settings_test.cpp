#include "check.hpp"
#include "settings.hpp"

#include "lock_view.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>

#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;

namespace {

fs::path make_unique_root()
{
    std::string pattern = (fs::temp_directory_path() / "latch-settings-test-XXXXXX").string();
    char* created = mkdtemp(pattern.data());
    CHECK(created != nullptr);
    return created != nullptr ? fs::path(created) : fs::path{};
}

void write_file(const fs::path& path, std::string_view text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path);
    out << text;
}

} // namespace

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    const fs::path root = make_unique_root();
    const auto system = root / "system";
    const auto home = root / "home";
    write_file(system / "latch" / "config.yaml",
               "version: 1\nui:\n  prompt: \"System prompt\"\n  fail_text: \"System fail\"\n");
    write_file(home / "latch" / "config.yaml",
               "version: 1\nui:\n  fail_text: \"Nope\"\n  background: \"#ff0000\"\nlogind:\n  inhibit_sleep: false\n");
    latch::LoadRequest request;
    request.config_dirs = {system};
    request.config_home = home;
    auto opened = latch::SettingsModel::open(request);
    CHECK(opened.has_value());
    CHECK(opened->desired().ui.fail_text == "Nope");
    CHECK(opened->desired().ui.prompt == "System prompt");
    CHECK(opened->differs("ui.background"));
    CHECK(!opened->differs("ui.prompt"));
    opened->desired().ui.prompt = "Hello";
    CHECK(opened->save(home).has_value());
    {
        std::ifstream in(home / "latch" / "config.yaml");
        std::string text((std::istreambuf_iterator<char>(in)), {});
        CHECK(text.find("prompt") != std::string::npos);
        CHECK(text.find("fail_text") != std::string::npos);
        CHECK(text.find("background") != std::string::npos);
    }
    opened->use_system("ui.prompt");
    CHECK(opened->save(home).has_value());
    {
        std::ifstream again(home / "latch" / "config.yaml");
        std::string after((std::istreambuf_iterator<char>(again)), {});
        CHECK(after.find("prompt:") == std::string::npos);
        CHECK(after.find("Nope") != std::string::npos);
    }

    latch::SettingsWindow window(std::move(*opened), home);
    window.resize(800, 600);
    window.refresh();
    const QColor red_pixel = window.preview()->grab().toImage().pixelColor(2, 2);
    CHECK(std::abs(red_pixel.red() - 0xff) <= 2);

    // Changing Clock format must update preview clock text.
    QComboBox* clock_combo = nullptr;
    for (auto* combo : window.findChildren<QComboBox*>()) {
        if (combo->findData(QStringLiteral("%H:%M:%S")) >= 0) {
            clock_combo = combo;
        }
    }
    CHECK(clock_combo != nullptr);
    if (clock_combo != nullptr) {
        clock_combo->setCurrentIndex(clock_combo->findData(QStringLiteral("%H:%M:%S")));
        CHECK(window.preview()->clock_label()->text() == QStringLiteral("13:45:00"));
    }

    // Editing fail_text must refresh the preview.
    QLineEdit* fail_edit = nullptr;
    for (auto* edit : window.findChildren<QLineEdit*>()) {
        if (edit->text() == QStringLiteral("Nope")) {
            fail_edit = edit;
        }
    }
    CHECK(fail_edit != nullptr);
    window.preview()->set_failed(true);
    if (fail_edit != nullptr) {
        fail_edit->setText(QStringLiteral("Wrong!"));
        CHECK(window.preview()->fail_label()->text() == QStringLiteral("Wrong!"));
    }

    // Restore all system settings must synchronize every widget and swatch.
    QPushButton* restore = nullptr;
    QPushButton* bg_button = nullptr;
    for (auto* button : window.findChildren<QPushButton*>()) {
        if (button->text() == QStringLiteral("Restore all system settings")) {
            restore = button;
        } else if (button->text() == QStringLiteral("#ff0000")) {
            bg_button = button;
        }
    }
    QCheckBox* sleep_box = nullptr;
    for (auto* box : window.findChildren<QCheckBox*>()) {
        if (box->text() == QStringLiteral("Lock before sleep")) {
            sleep_box = box;
        }
    }
    CHECK(restore != nullptr);
    CHECK(bg_button != nullptr);
    CHECK(sleep_box != nullptr);
    if (restore != nullptr) {
        restore->click();
    }
    if (bg_button != nullptr) {
        CHECK(bg_button->text() == QStringLiteral("#1a1c1e"));
        CHECK(bg_button->styleSheet().contains(QStringLiteral("#1a1c1e")));
    }
    if (sleep_box != nullptr) {
        CHECK(sleep_box->isChecked());
    }
    if (fail_edit != nullptr) {
        CHECK(fail_edit->text() == QStringLiteral("System fail"));
    }
    const QColor reset_pixel = window.preview()->grab().toImage().pixelColor(2, 2);
    CHECK(std::abs(reset_pixel.red() - 0x1a) <= 2);

    // Explicit --config file must edit and save directly to that file, not config_home.
    const auto explicit_file = root / "explicit.yaml";
    write_file(explicit_file, "version: 1\nui:\n  prompt: \"Explicit\"\n");
    latch::LoadRequest only_req;
    only_req.only_file = explicit_file;
    only_req.config_home = home;
    auto only_model = latch::SettingsModel::open(only_req);
    CHECK(only_model.has_value());
    CHECK(only_model->desired().ui.prompt == "Explicit");
    CHECK(only_model->baseline().ui.prompt == "Password");
    only_model->desired().ui.prompt = "Updated";
    CHECK(only_model->save(home).has_value());
    {
        std::ifstream in(explicit_file);
        std::string text((std::istreambuf_iterator<char>(in)), {});
        CHECK(text.find("Updated") != std::string::npos);
    }

    fs::remove_all(root);
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
