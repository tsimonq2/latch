#include "check.hpp"
#include "settings.hpp"

#include "lock_view.hpp"

#include <QApplication>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;

void write_file(const fs::path& path, std::string_view text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path);
    out << text;
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    const auto root = fs::temp_directory_path() / "latch-settings-test";
    fs::remove_all(root);
    const auto system = root / "system";
    const auto home = root / "home";
    write_file(system / "latch" / "config.yaml",
               "version: 1\nui:\n  prompt: \"System prompt\"\n  fail_text: \"System fail\"\n");
    write_file(home / "latch" / "config.yaml", "version: 1\nui:\n  fail_text: \"Nope\"\n");
    latch::LoadRequest request;
    request.config_dirs = {system};
    request.config_home = home;
    auto opened = latch::SettingsModel::open(request);
    CHECK(opened.has_value());
    CHECK(opened->desired().ui.fail_text == "Nope");
    CHECK(opened->desired().ui.prompt == "System prompt");
    opened->desired().ui.prompt = "Hello";
    CHECK(opened->save(home).has_value());
    std::ifstream in(home / "latch" / "config.yaml");
    std::string text((std::istreambuf_iterator<char>(in)), {});
    CHECK(text.find("prompt") != std::string::npos);
    CHECK(text.find("fail_text") != std::string::npos);
    CHECK(text.find("background") == std::string::npos);
    opened->use_system("ui.prompt");
    CHECK(opened->save(home).has_value());
    std::ifstream again(home / "latch" / "config.yaml");
    std::string after((std::istreambuf_iterator<char>(again)), {});
    CHECK(after.find("prompt:") == std::string::npos);
    CHECK(after.find("Nope") != std::string::npos);

    latch::SettingsWindow window(std::move(*opened), home);
    window.resize(800, 600);
    window.refresh();
    const QColor pixel = window.preview()->grab().toImage().pixelColor(2, 2);
    CHECK(std::abs(pixel.red() - 0x1a) <= 2);

    const auto explicit_file = root / "explicit.yaml";
    write_file(explicit_file, "version: 1\nui:\n  prompt: \"Explicit\"\n");
    write_file(home / "latch" / "config.yaml", "version: 1\nui:\n  fail_text: \"Keep me\"\n");
    const auto xdg_before = [&] {
        std::ifstream in(home / "latch" / "config.yaml");
        return std::string((std::istreambuf_iterator<char>(in)), {});
    }();
    latch::LoadRequest only;
    only.only_file = explicit_file;
    auto explicit_model = latch::SettingsModel::open(only);
    CHECK(explicit_model.has_value());
    CHECK(explicit_model->desired().ui.prompt == "Explicit");
    CHECK(explicit_model->save({}).has_value());
    CHECK(xdg_before == [&] {
        std::ifstream in(home / "latch" / "config.yaml");
        return std::string((std::istreambuf_iterator<char>(in)), {});
    }());
    explicit_model->desired().ui.prompt = "Changed";
    CHECK(explicit_model->save({}).has_value());
    std::ifstream explicit_in(explicit_file);
    std::string explicit_text((std::istreambuf_iterator<char>(explicit_in)), {});
    CHECK(explicit_text.find("Changed") != std::string::npos);
    CHECK(xdg_before == [&] {
        std::ifstream in(home / "latch" / "config.yaml");
        return std::string((std::istreambuf_iterator<char>(in)), {});
    }());
    explicit_model->desired().auth.pam_service = "../nope";
    CHECK(!explicit_model->save({}).has_value());
    explicit_model->desired().auth.pam_service = "latch";
    explicit_model->restore_system();
    CHECK(explicit_model->save({}).has_value());
    CHECK(xdg_before == [&] {
        std::ifstream in(home / "latch" / "config.yaml");
        return std::string((std::istreambuf_iterator<char>(in)), {});
    }());

    fs::remove_all(root);
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
