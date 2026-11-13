#include "auth.hpp"
#include "config.hpp"
#include "lock_view.hpp"
#include "logind.hpp"
#include "runtime.hpp"
#include "session.hpp"
#include "settings.hpp"
#include "version.hpp"

#include <QApplication>
#include <QCommandLineParser>

#include <sys/prctl.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>

namespace {

latch::LoadRequest request_from_environment(const std::optional<std::filesystem::path>& only)
{
    const char* home_env = std::getenv("XDG_CONFIG_HOME");
    const bool home_set = home_env != nullptr;
    std::string home = home_set ? home_env : "";
    if (!home_set) {
        if (const char* user_home = std::getenv("HOME")) {
            home = std::string(user_home) + "/.config";
        }
    }
    const char* dirs = std::getenv("XDG_CONFIG_DIRS");
    auto request = latch::request_from_xdg(only, home, home_set || !home.empty(), dirs != nullptr ? dirs : "",
                                           dirs != nullptr);
    if (!home_set && !home.empty()) {
        request.config_home = home;
    }
    return request;
}

void print_help()
{
    std::cout << "latch " << latch::version() << "\n\n"
              << "latch [lock]             lock the Wayland session\n"
              << "latch daemon             watch logind and start the locker\n"
              << "latch settings           edit the user config\n"
              << "latch status             ask a running daemon\n"
              << "latch reload             tell a running daemon to reload\n"
              << "latch --print-config     show the effective config\n"
              << "latch --version\n"
              << "latch --help\n";
}

} // namespace

int main(int argc, char** argv)
{
    prctl(PR_SET_DUMPABLE, 0);
    QStringList arguments;
    for (int i = 0; i < argc; ++i) {
        arguments.push_back(QString::fromLocal8Bit(argv[i]));
    }
    QString command = arguments.size() > 1 && !arguments.at(1).startsWith('-') ? arguments.at(1) : QStringLiteral("lock");
    std::optional<std::filesystem::path> only;
    int ready_fd = -1;
    QString pam_service;
    bool require_lock = false;
    bool show_origin = false;
    bool print_config = false;
    for (int i = 1; i < arguments.size(); ++i) {
        const auto arg = arguments.at(i);
        if (arg == "--help" || arg == "-h") {
            print_help();
            return 0;
        }
        if (arg == "--version" || arg == "-v") {
            std::cout << latch::version() << "\n";
            return 0;
        }
        if (arg == "--print-config") {
            print_config = true;
        } else if (arg == "--show-origin") {
            show_origin = true;
        } else if (arg == "--require-lock") {
            require_lock = true;
        } else if (arg == "--config" && i + 1 < arguments.size()) {
            only = arguments.at(++i).toStdString();
        } else if (arg == "--ready-fd" && i + 1 < arguments.size()) {
            ready_fd = arguments.at(++i).toInt();
        } else if (arg == "--pam-service" && i + 1 < arguments.size()) {
            pam_service = arguments.at(++i);
        } else if (!arg.startsWith('-') && i == 1) {
            command = arg;
        } else if (arg.startsWith('-')) {
            std::cerr << "unknown option " << arg.toStdString() << "\n";
            return 4;
        }
    }

    auto loaded = latch::load_config(request_from_environment(only));
    if (!loaded) {
        std::cerr << loaded.error() << "\n";
        return 4;
    }
    if (print_config) {
        std::cout << latch::print_config(*loaded, show_origin);
        return 0;
    }
    if (!pam_service.isEmpty()) {
        loaded->config.auth.pam_service = pam_service.toStdString();
    }

    if (command == "status" || command == "reload") {
        std::string reply;
        if (!latch::ask_daemon(command.toStdString(), reply)) {
            std::cerr << "latch daemon is not running\n";
            return 1;
        }
        std::cout << reply;
        return 0;
    }

    if (command == "settings") {
        QApplication app(argc, argv);
        const char* home_env = std::getenv("XDG_CONFIG_HOME");
        std::filesystem::path home = home_env != nullptr ? home_env : std::filesystem::path(std::getenv("HOME") ? std::getenv("HOME") : "") / ".config";
        auto model = latch::SettingsModel::open(request_from_environment(only));
        if (!model) {
            std::cerr << model.error() << "\n";
            return 4;
        }
        latch::SettingsWindow window(std::move(*model), home);
        window.resize(880, 640);
        window.show();
        return app.exec();
    }

    if (command == "daemon") {
        QCoreApplication app(argc, argv);
        return latch::run_daemon(loaded->config);
    }

    if (command != "lock") {
        std::cerr << "unknown command " << command.toStdString() << "\n";
        return 4;
    }

    std::string reply;
    if (ready_fd < 0 && latch::ask_daemon("lock", reply)) {
        return 0;
    }

    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    const latch::Config config = loaded->config;
    latch::SystemLogin1 login;
    latch::SessionRequest request;
    request.require_lock = require_lock;
    request.ready_fd = ready_fd;
    request.authenticate = [config](std::string_view password) {
        return latch::authenticate_user(config.auth.pam_service, password, config.auth.reject_empty).ok;
    };
    request.paint = [config](const latch::PaintRequest& frame, uint8_t* pixels, int stride) {
        auto painted = frame;
        latch::Config colored = config;
        const auto resolved = latch::resolve_output(config, frame.output_name, frame.focused);
        colored.ui.background = resolved.background;
        colored.ui.foreground = resolved.foreground;
        colored.ui.accent = resolved.accent;
        colored.ui.error = resolved.error;
        colored.ui.image = resolved.image;
        painted.show_field = resolved.show_field;
        latch::render_lock_frame(colored, painted, pixels, stride);
    };
    request.on_ready = [&login] { login.set_locked(true); };
    request.on_unlock = [&login] { login.set_locked(false); };
    return latch::run_session(request);
}
