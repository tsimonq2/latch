// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "check.hpp"
#include "control.hpp"
#include "settings.hpp"

#include "lock_view.hpp"

#include <QApplication>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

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
    qputenv("DBUS_SYSTEM_BUS_ADDRESS", "unix:path=/nonexistent/latch-test-bus");
    QApplication app(argc, argv);
    const auto root = make_temp_dir("latch-settings-test");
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
    write_file(explicit_file, "version: 1\nui:\n  prompt: \"Explicit\"\n  fail_text: \"Keep fail\"\n");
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
    CHECK(explicit_model->desired().ui.fail_text == "Keep fail");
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
    CHECK(explicit_text.find("Keep fail") != std::string::npos);
    auto reloaded = latch::SettingsModel::open(only);
    CHECK(reloaded.has_value());
    CHECK(reloaded->desired().ui.prompt == "Changed");
    CHECK(reloaded->desired().ui.fail_text == "Keep fail");
    CHECK(xdg_before == [&] {
        std::ifstream in(home / "latch" / "config.yaml");
        return std::string((std::istreambuf_iterator<char>(in)), {});
    }());
    explicit_model->desired().auth.pam_service = "../nope";
    CHECK(!explicit_model->save({}).has_value());
    explicit_model->desired().auth.pam_service = "latch";
    explicit_model->restore_system();
    CHECK(explicit_model->save({}).has_value());
    auto restored = latch::SettingsModel::open(only);
    CHECK(restored.has_value());
    CHECK(restored->desired().ui.prompt == "Password");
    CHECK(restored->desired().ui.fail_text == "Try again");
    CHECK(xdg_before == [&] {
        std::ifstream in(home / "latch" / "config.yaml");
        return std::string((std::istreambuf_iterator<char>(in)), {});
    }());

    const auto linked_target = root / "linked-target.yaml";
    const auto linked = root / "linked.yaml";
    write_file(linked_target, "version: 1\nui:\n  prompt: \"Linked\"\n");
    fs::create_symlink(linked_target, linked);
    latch::LoadRequest linked_request;
    linked_request.only_file = linked;
    auto linked_model = latch::SettingsModel::open(linked_request);
    CHECK(linked_model.has_value());
    linked_model->desired().ui.prompt = "Through link";
    CHECK(linked_model->save({}).has_value());
    CHECK(fs::is_symlink(linked));
    std::ifstream linked_in(linked_target);
    std::string linked_text((std::istreambuf_iterator<char>(linked_in)), {});
    CHECK(linked_text.find("Through link") != std::string::npos);

    const auto xdg_target = root / "xdg-target.yaml";
    write_file(xdg_target, "version: 1\nui:\n  prompt: \"Xdg\"\n");
    fs::remove(home / "latch" / "config.yaml");
    fs::create_symlink(xdg_target, home / "latch" / "config.yaml");
    auto xdg_model = latch::SettingsModel::open(request);
    CHECK(xdg_model.has_value());
    xdg_model->desired().ui.prompt = "Xdg link";
    CHECK(xdg_model->save(home).has_value());
    CHECK(fs::is_symlink(home / "latch" / "config.yaml"));
    std::ifstream xdg_in(xdg_target);
    std::string xdg_text((std::istreambuf_iterator<char>(xdg_in)), {});
    CHECK(xdg_text.find("Xdg link") != std::string::npos);

    {
        // selected.yaml -> dir/../config.yaml, where dir is itself a link. The
        // file that was loaded is elsewhere/config.yaml, not config.yaml.
        const auto tree = root / "dotdot";
        fs::create_directories(tree / "elsewhere" / "subdir");
        const std::string unrelated = "version: 1\nui:\n  prompt: \"Unrelated\"\n";
        write_file(tree / "config.yaml", unrelated);
        write_file(tree / "elsewhere" / "config.yaml", "version: 1\nui:\n  prompt: \"Loaded\"\n");
        fs::create_symlink("elsewhere/subdir", tree / "dir");
        fs::create_symlink("dir/../config.yaml", tree / "selected.yaml");
        const auto read = [](const fs::path& path) {
            std::ifstream in(path);
            return std::string((std::istreambuf_iterator<char>(in)), {});
        };
        latch::LoadRequest selected;
        selected.only_file = tree / "selected.yaml";
        auto model = latch::SettingsModel::open(selected);
        CHECK(model.has_value());
        CHECK(model->desired().ui.prompt == "Loaded");
        model->desired().ui.prompt = "Saved";
        CHECK(model->save({}).has_value());
        CHECK(read(tree / "config.yaml") == unrelated);
        CHECK(read(tree / "elsewhere" / "config.yaml").find("Saved") != std::string::npos);
        CHECK(fs::is_symlink(tree / "selected.yaml"));
        // The same through a target that does not exist yet.
        fs::remove(tree / "elsewhere" / "config.yaml");
        CHECK(model->save({}).has_value());
        CHECK(read(tree / "config.yaml") == unrelated);
        CHECK(read(tree / "elsewhere" / "config.yaml").find("Saved") != std::string::npos);
    }

    {
        const auto runtime = root / "run";
        fs::create_directories(runtime);
        fs::permissions(runtime, fs::perms::owner_all);
        setenv("XDG_RUNTIME_DIR", runtime.c_str(), 1);
        setenv("XDG_CONFIG_HOME", (root / "reload-home").c_str(), 1);
        setenv("XDG_CONFIG_DIRS", (root / "reload-xdg").c_str(), 1);
        write_file(root / "reload-home" / "latch" / "config.yaml", "version: 1\nui:\n  nope: true\n");
        const pid_t daemon = fork();
        CHECK(daemon >= 0);
        if (daemon == 0) {
            execl(LATCH_BIN, LATCH_BIN, "daemon", nullptr);
            _exit(127);
        }
        bool answered = false;
        for (int i = 0; i < 50; ++i) {
            std::string reply;
            if (latch::ask_daemon("status", reply)) {
                answered = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(answered);
        const auto message = latch::settings_reload_message();
        CHECK(message.find("did not apply") != std::string::npos);
        CHECK(signal_child(daemon, SIGTERM));
        int status = 0;
        reap_child(daemon, &status);
    }

    {
        // Values that each fit can add up to a file that the loader refuses.
        // Saving it must fail and leave the file that works.
        const auto read = [](const fs::path& path) {
            std::ifstream in(path);
            return std::string((std::istreambuf_iterator<char>(in)), {});
        };
        const auto leftovers = [](const fs::path& dir) {
            return std::distance(fs::directory_iterator(dir), fs::directory_iterator());
        };
        const auto big = root / "big";
        const auto big_file = big / "explicit.yaml";
        write_file(big_file, "version: 1\nui:\n  prompt: \"Keep\"\n");
        latch::LoadRequest big_only;
        big_only.only_file = big_file;
        auto big_model = latch::SettingsModel::open(big_only);
        CHECK(big_model.has_value());
        const std::string big_before = read(big_file);
        big_model->desired().ui.prompt.assign(140000, 'a');
        big_model->desired().ui.fail_text.assign(140000, 'b');
        CHECK(!big_model->save({}).has_value());
        CHECK(read(big_file) == big_before);
        CHECK(leftovers(big) == 1);

        const auto big_home = root / "big-home";
        write_file(big_home / "latch" / "config.yaml", "version: 1\nui:\n  prompt: \"Keep\"\n");
        latch::LoadRequest big_request;
        big_request.config_home = big_home;
        big_request.config_dirs = {system};
        auto big_xdg = latch::SettingsModel::open(big_request);
        CHECK(big_xdg.has_value());
        const std::string xdg_kept = read(big_home / "latch" / "config.yaml");
        big_xdg->desired().ui.prompt.assign(140000, 'a');
        big_xdg->desired().ui.fail_text.assign(140000, 'b');
        CHECK(!big_xdg->save(big_home).has_value());
        CHECK(read(big_home / "latch" / "config.yaml") == xdg_kept);
        CHECK(leftovers(big_home / "latch") == 1);
    }

    {
        const auto locked = root / "readonly";
        fs::create_directories(locked / "latch");
        write_file(locked / "latch" / "config.yaml", "version: 1\nui:\n  prompt: \"Stay\"\n");
        latch::LoadRequest locked_request;
        locked_request.config_home = locked;
        locked_request.config_dirs = {system};
        auto locked_model = latch::SettingsModel::open(locked_request);
        CHECK(locked_model.has_value());
        locked_model->restore_system();
        fs::remove(locked / "latch" / "config.yaml");
        fs::create_directory(locked / "latch" / "config.yaml");
        fs::create_directory(locked / "latch" / "config.yaml" / "stuck");
        CHECK(!locked_model->save(locked).has_value());
    }

    fs::remove_all(root);
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
