// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "auth.hpp"
#include "cli.hpp"
#include "config.hpp"
#include "lock_view.hpp"
#include "locker_record.hpp"
#include "logind.hpp"
#include "runtime.hpp"
#include "session.hpp"
#include "settings.hpp"
#include "version.hpp"

#include <QApplication>
#include <QCoreApplication>

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>

#include <csignal>
#include <chrono>
#include <iostream>
#include <thread>
#include <vector>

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

void warn_ineffective(const latch::Config& config)
{
    for (const auto& key : latch::ineffective_keys(config)) {
        std::cerr << "latch: " << key << " is set, but this version of latch does not act on it\n";
    }
}

} // namespace

int main(int argc, char** argv)
{
    std::signal(SIGPIPE, SIG_IGN);
    if (prctl(PR_SET_DUMPABLE, 0) == 0) {
        const rlimit core{0, 0};
        setrlimit(RLIMIT_CORE, &core);
    }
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

    if (invocation.command == latch::Invocation::Command::Status ||
        invocation.command == latch::Invocation::Command::Reload) {
        std::string reply;
        const char* name = invocation.command == latch::Invocation::Command::Status ? "status" : "reload";
        if (!latch::ask_daemon(name, reply)) {
            std::cerr << "latch daemon is not running\n";
            return 1;
        }
        std::cout << reply;
        if (invocation.command == latch::Invocation::Command::Reload && reply.rfind("ERR", 0) == 0) {
            return 1;
        }
        return 0;
    }

    const auto load_request = latch::request_from_environment(invocation.config);
    auto loaded = latch::load_config(load_request);
    if (!loaded) {
        if (invocation.config.has_value()) {
            std::cerr << loaded.error() << "\n";
            return 4;
        }
        std::vector<std::string> problems;
        loaded = latch::load_config_or_fall_back(load_request, problems);
        for (const auto& problem : problems) {
            std::cerr << "latch: " << problem << "\n";
        }
    }
    // The daemon already warned about the settings it hands to its locker.
    if (invocation.unlock_fd < 0) {
        warn_ineffective(loaded->config);
    }
    if (invocation.print_config) {
        std::cout << latch::print_config(*loaded, invocation.show_origin);
        return 0;
    }
    if (!invocation.pam_service.empty()) {
        if (!latch::valid_pam_service_name(invocation.pam_service)) {
            std::cerr << "latch: pam service is not a valid name\n";
            return 4;
        }
        loaded->config.auth.pam_service = invocation.pam_service;
    }
    if (!latch::valid_pam_service_name(loaded->config.auth.pam_service)) {
        std::cerr << "latch: pam service is not a valid name\n";
        return 4;
    }

    if (invocation.command == latch::Invocation::Command::Settings) {
        QApplication app(argc, argv);
        auto model = latch::SettingsModel::open(latch::request_from_environment(invocation.config));
        if (!model) {
            std::cerr << model.error() << "\n";
            return 4;
        }
        const auto request = latch::request_from_environment(invocation.config);
        std::filesystem::path home;
        if (request.only_file) {
            home = request.config_home.value_or(std::filesystem::path{});
        } else if (!request.config_home) {
            std::cerr << "config home is not an absolute path\n";
            return 4;
        } else {
            home = *request.config_home;
        }
        latch::SettingsWindow window(std::move(*model), home);
        window.resize(880, 640);
        window.show();
        return app.exec();
    }

    if (invocation.command == latch::Invocation::Command::Daemon) {
        QCoreApplication app(argc, argv);
        auto reload = [invocation]() -> std::expected<latch::Config, std::string> {
            auto again = latch::load_config(latch::request_from_environment(invocation.config));
            if (!again) {
                return std::unexpected(again.error());
            }
            warn_ineffective(again->config);
            if (!invocation.pam_service.empty()) {
                again->config.auth.pam_service = invocation.pam_service;
            }
            return again->config;
        };
        return latch::run_daemon(loaded->config, reload, {}, invocation.config.value_or(std::filesystem::path{}),
                                 invocation.pam_service);
    }

    const bool forced = invocation.require_lock || invocation.config.has_value() || !invocation.pam_service.empty() ||
                        invocation.ready_fd >= 0;
    std::string reply;
    if (invocation.ready_fd >= 0) {
        const int flags = fcntl(invocation.ready_fd, F_GETFL);
        struct stat info {};
        const bool writable = flags >= 0 && ((flags & O_ACCMODE) == O_WRONLY || (flags & O_ACCMODE) == O_RDWR);
        if (fcntl(invocation.ready_fd, F_GETFD) == -1 || fstat(invocation.ready_fd, &info) != 0 || !S_ISFIFO(info.st_mode) ||
            !writable) {
            std::cerr << "latch: ready fd is not a writable pipe\n";
            return 4;
        }
    }

    bool require_lock = invocation.require_lock;
    if (!forced && latch::control_socket_present()) {
        if (latch::ask_daemon("lock", reply)) {
            while (!reply.empty() && (reply.back() == '\n' || reply.back() == '\r')) {
                reply.pop_back();
            }
            if (reply == "OK") {
                return 0;
            }
            std::cerr << "latch: " << reply << "\n";
        } else {
            std::cerr << "latch: daemon did not answer the lock request\n";
        }
        // The daemon did not cover the screen. Try a direct lock, and refuse
        // to report success if another locker already holds the session.
        require_lock = true;
    }

    if (!latch::pam_service_present(loaded->config.auth.pam_service)) {
        if (invocation.ready_fd >= 0) {
            std::cerr << "latch: PAM service " << loaded->config.auth.pam_service
                      << " is missing; locking with the default latch service\n";
            loaded->config.auth.pam_service = "latch";
            if (!latch::pam_service_present("latch")) {
                std::cerr << "latch: default PAM service latch is missing\n";
                return 4;
            }
        } else {
            std::cerr << "latch: PAM service " << loaded->config.auth.pam_service << " is missing\n";
            return 4;
        }
    }

    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    const latch::Config config = loaded->config;
    latch::SystemLogin1 login;
    latch::SessionRequest request;
    request.require_lock = require_lock;
    request.ready_fd = invocation.ready_fd;
    request.unlock_fd = invocation.unlock_fd;
    request.authenticate = [config](std::string_view password) {
        const auto result = latch::authenticate_user(config.auth.pam_service, password, config.auth.reject_empty);
        if (!result.ok && config.auth.fail_delay_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(config.auth.fail_delay_ms));
        }
        latch::AuthReply reply;
        reply.ok = result.ok;
        reply.message = result.message;
        return reply;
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
    // The daemon that started this locker may be gone by now, and a direct lock
    // never had one. The record lets the next daemon watch it either way. A
    // replacement keeps the time at which the session was first locked.
    request.on_ready = [&login] {
        const auto record = latch::read_locker_record();
        const bool known = record && record->pid == getpid() && record->locked_at > 0;
        (void)latch::write_locker_record(getpid(), known ? record->locked_at : latch::epoch_seconds());
        login.set_locked(true);
    };
    request.on_unlock = [&login, config] {
        latch::clear_locker_record();
        login.set_locked(false);
        if (config.logind.emit_unlock_signal) {
            login.emit_unlock();
        }
    };
    const int code = latch::run_session(request);
    if (code == 1) {
        std::cerr << "latch: another locker already holds the session; this one did not lock it\n";
    }
    return code;
}
