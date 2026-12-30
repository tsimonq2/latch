#include "auth.hpp"
#include "cli.hpp"
#include "config.hpp"
#include "lock_view.hpp"
#include "logind.hpp"
#include "runtime.hpp"
#include "session.hpp"
#include "settings.hpp"
#include "version.hpp"

#include <QApplication>
#include <QCoreApplication>
#include <QDateTime>

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <iostream>
#include <string>
#include <thread>

namespace {

void print_help()
{
    std::cout << "latch " << latch::version() << "\n\n"
              << "latch [lock]             lock the Wayland session\n"
              << "latch daemon             watch logind and start the locker\n"
              << "latch settings           edit the user config\n"
              << "latch status             ask a running daemon\n"
              << "latch reload             tell a running daemon to reload\n"
              << "latch --config file      read this file instead of the XDG files\n"
              << "latch --ready-fd n       write a newline when the screen is covered\n"
              << "latch --pam-service name PAM service (default latch)\n"
              << "latch --require-lock     fail if another locker holds the session\n"
              << "latch --print-config     show the effective config\n"
              << "latch --show-origin      with --print-config, name each layer\n"
              << "latch --version\n"
              << "latch --help\n";
}

// Loads XDG config without ever refusing to lock or protect sleep if a config
// file has a syntax error or typo: tries full XDG, then system-only, then
// compiled defaults.
latch::Loaded load_config_resilient(const latch::LoadRequest& request)
{
    if (auto full = latch::load_config(request)) {
        return std::move(*full);
    } else {
        std::cerr << "latch: ignoring broken config (" << full.error() << ")\n";
    }
    if (!request.only_file && request.config_home) {
        latch::LoadRequest system_only = request;
        system_only.config_home.reset();
        if (auto fallback = latch::load_config(system_only)) {
            return std::move(*fallback);
        } else {
            std::cerr << "latch: ignoring broken system config (" << fallback.error() << ")\n";
        }
    }
    return latch::Loaded{};
}

} // namespace

int main(int argc, char** argv)
{
    std::signal(SIGPIPE, SIG_IGN);
    (void)prctl(PR_SET_DUMPABLE, 0);
    const rlimit core{0, 0};
    (void)setrlimit(RLIMIT_CORE, &core);

    const latch::Invocation invocation = latch::parse_invocation(argc, argv);
    if (invocation.help) {
        print_help();
        return 0;
    }
    if (invocation.version) {
        std::cout << latch::version() << "\n";
        return 0;
    }
    if (!invocation.error.empty()) {
        std::cerr << invocation.error << "\n";
        return 4;
    }

    if (invocation.ready_fd >= 0) {
        (void)fcntl(invocation.ready_fd, F_SETFD, FD_CLOEXEC);
    }
    if (invocation.unlock_fd >= 0) {
        (void)fcntl(invocation.unlock_fd, F_SETFD, FD_CLOEXEC);
    }

    // status and reload talk directly to the daemon; a typo in the local config
    // file must not prevent inspecting status or requesting a reload.
    if (invocation.command == latch::Invocation::Command::Status ||
        invocation.command == latch::Invocation::Command::Reload) {
        std::string reply;
        const char* name = invocation.command == latch::Invocation::Command::Status ? "status" : "reload";
        if (!latch::ask_daemon(name, reply, 2000)) {
            std::cerr << "latch daemon is not running\n";
            return 1;
        }
        if (reply.rfind("ERR", 0) == 0) {
            std::cerr << reply;
            return 1;
        }
        std::cout << reply;
        return 0;
    }

    const auto load_req = latch::request_from_environment(invocation.config);

    if (invocation.print_config) {
        auto loaded = latch::load_config(load_req);
        if (!loaded) {
            std::cerr << loaded.error() << "\n";
            return 4;
        }
        if (!invocation.pam_service.empty()) {
            loaded->config.auth.pam_service = invocation.pam_service;
            loaded->origin["auth.pam_service"] = latch::Origin::User;
        }
        std::cout << latch::print_config(*loaded, invocation.show_origin);
        return 0;
    }

    char default_arg0[] = "latch";
    char* qt_argv[] = {argc > 0 && argv != nullptr && argv[0] != nullptr ? argv[0] : default_arg0, nullptr};
    int qt_argc = 1;

    if (invocation.command == latch::Invocation::Command::Settings) {
        QApplication app(qt_argc, qt_argv);
        auto model = latch::SettingsModel::open(load_req);
        if (!model) {
            std::cerr << model.error() << "\n";
            return 4;
        }
        if (!load_req.only_file && !load_req.config_home) {
            std::cerr << "config home is not an absolute path\n";
            return 4;
        }
        const std::filesystem::path home = load_req.config_home.value_or(std::filesystem::path{});
        latch::SettingsWindow window(std::move(*model), home);
        window.resize(880, 640);
        window.show();
        return app.exec();
    }

    if (invocation.command == latch::Invocation::Command::Daemon) {
        latch::Loaded loaded;
        if (invocation.config.has_value()) {
            auto strict = latch::load_config(load_req);
            if (!strict) {
                std::cerr << strict.error() << "\n";
                return 4;
            }
            loaded = std::move(*strict);
        } else {
            loaded = load_config_resilient(load_req);
        }
        if (!invocation.pam_service.empty()) {
            loaded.config.auth.pam_service = invocation.pam_service;
        }
        QCoreApplication app(qt_argc, qt_argv);
        auto reload = [invocation]() -> std::expected<latch::Config, std::string> {
            auto again = latch::load_config(latch::request_from_environment(invocation.config));
            if (!again) {
                return std::unexpected(again.error());
            }
            if (!invocation.pam_service.empty()) {
                again->config.auth.pam_service = invocation.pam_service;
            }
            return again->config;
        };
        latch::DaemonOptions options;
        options.config_path = invocation.config;
        options.pam_service = invocation.pam_service;
        return latch::run_daemon(loaded.config, reload, std::move(options));
    }

    const bool forced = invocation.require_lock || invocation.config.has_value() || !invocation.pam_service.empty() ||
                        invocation.ready_fd >= 0 || invocation.unlock_fd >= 0;
    std::string reply;
    if (!forced && latch::ask_daemon("lock", reply, 8000)) {
        if (reply.rfind("OK", 0) == 0) {
            return 0;
        }
        while (!reply.empty() && (reply.back() == '\n' || reply.back() == '\r')) {
            reply.pop_back();
        }
        if (reply.find("timed out") != std::string::npos) {
            std::cerr << "latch: " << reply << "\n";
            return 2;
        }
        std::cerr << "latch: daemon could not lock (" << reply << "); locking directly\n";
    }

    latch::Loaded loaded;
    // Explicit --config in a direct invocation fails fast (e.g. testing a file),
    // while normal locking and daemon-spawned lockers never fail open on typos.
    if (invocation.config.has_value() && invocation.ready_fd < 0) {
        auto strict = latch::load_config(load_req);
        if (!strict) {
            std::cerr << strict.error() << "\n";
            return 4;
        }
        loaded = std::move(*strict);
    } else {
        loaded = load_config_resilient(load_req);
    }
    if (!invocation.pam_service.empty()) {
        loaded.config.auth.pam_service = invocation.pam_service;
    }

    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(qt_argc, qt_argv);
    const latch::Config config = loaded.config;
    latch::SystemLogin1 login;
    latch::SessionRequest request;
    request.require_lock = invocation.require_lock;
    request.ready_fd = invocation.ready_fd;
    request.unlock_fd = invocation.unlock_fd;
    request.authenticate_detailed = [config](std::string_view password, std::string& detail) {
        const auto result = latch::authenticate_user(config.auth.pam_service, password, config.auth.reject_empty);
        if (!result.ok) {
            if (result.has_detail) {
                detail = result.message;
            }
            if (config.auth.fail_delay_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(config.auth.fail_delay_ms));
            }
        }
        return result.ok;
    };
    request.clock_tick_key = [config]() {
        const QDateTime now = QDateTime::currentDateTime();
        return latch::format_time_pattern(config.ui.clock_format, now).toStdString() + "\n" +
               latch::format_time_pattern(config.ui.date_format, now).toStdString();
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
    int ready_fd_to_close = invocation.ready_fd;
    request.on_ready = [&login, &ready_fd_to_close, spawned_by_daemon = (invocation.ready_fd >= 0)] {
        if (ready_fd_to_close >= 0) {
            close(ready_fd_to_close);
            ready_fd_to_close = -1;
        }
        if (!spawned_by_daemon) {
            login.set_locked(true);
        }
    };
    request.on_unlock = [&login, config, spawned_by_daemon = (invocation.ready_fd >= 0)] {
        if (!spawned_by_daemon) {
            login.set_locked(false);
        }
        if (config.logind.emit_unlock_signal) {
            login.emit_unlock();
        }
    };
    const int rc = latch::run_session(request);
    if (ready_fd_to_close >= 0) {
        close(ready_fd_to_close);
    }
    if (invocation.unlock_fd >= 0) {
        close(invocation.unlock_fd);
    }
    return rc;
}
