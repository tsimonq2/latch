#include "cli.hpp"

#include "auth.hpp"

#include <cstdlib>
#include <string>

namespace latch {
namespace {

bool is_command(const std::string& text)
{
    return text == "lock" || text == "daemon" || text == "settings" || text == "status" || text == "reload";
}

Invocation::Command command_from(const std::string& text)
{
    if (text == "daemon") {
        return Invocation::Command::Daemon;
    }
    if (text == "settings") {
        return Invocation::Command::Settings;
    }
    if (text == "status") {
        return Invocation::Command::Status;
    }
    if (text == "reload") {
        return Invocation::Command::Reload;
    }
    return Invocation::Command::Lock;
}

bool parse_fd(const char* value, int& out)
{
    char* end = nullptr;
    const long number = std::strtol(value, &end, 10);
    if (end == value || *end != '\0' || number < 3 || number > 1024) {
        return false;
    }
    out = static_cast<int>(number);
    return true;
}

} // namespace

Invocation parse_invocation(int argc, char** argv)
{
    Invocation parsed;
    bool saw_command = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i] == nullptr ? "" : argv[i];
        if (arg == "--help" || arg == "-h") {
            parsed.help = true;
            return parsed;
        }
        if (arg == "--version" || arg == "-v") {
            parsed.version = true;
            return parsed;
        }
        auto need_value = [&](const char* name) -> const char* {
            if (i + 1 >= argc || argv[i + 1] == nullptr || argv[i + 1][0] == '\0') {
                parsed.error = std::string("missing value for ") + name;
                return nullptr;
            }
            return argv[++i];
        };
        if (arg == "--print-config") {
            parsed.print_config = true;
        } else if (arg == "--show-origin") {
            parsed.show_origin = true;
        } else if (arg == "--require-lock") {
            parsed.require_lock = true;
        } else if (arg == "--config") {
            const char* value = need_value("--config");
            if (value == nullptr) {
                return parsed;
            }
            parsed.config = value;
        } else if (arg == "--ready-fd") {
            const char* value = need_value("--ready-fd");
            if (value == nullptr) {
                return parsed;
            }
            if (!parse_fd(value, parsed.ready_fd)) {
                parsed.error = "ready fd must be an integer >= 3";
                return parsed;
            }
        } else if (arg == "--unlock-fd") {
            const char* value = need_value("--unlock-fd");
            if (value == nullptr) {
                return parsed;
            }
            if (!parse_fd(value, parsed.unlock_fd)) {
                parsed.error = "unlock fd must be an integer >= 3";
                return parsed;
            }
        } else if (arg == "--pam-service") {
            const char* value = need_value("--pam-service");
            if (value == nullptr) {
                return parsed;
            }
            if (!valid_pam_service_name(value)) {
                parsed.error = "invalid pam service";
                return parsed;
            }
            parsed.pam_service = value;
        } else if (!arg.empty() && arg[0] != '-') {
            if (saw_command || !is_command(arg)) {
                parsed.error = "unknown command " + arg;
                return parsed;
            }
            parsed.command = command_from(arg);
            saw_command = true;
        } else {
            parsed.error = "unknown option " + arg;
            return parsed;
        }
    }

    if (parsed.show_origin && !parsed.print_config) {
        parsed.error = "--show-origin requires --print-config";
        return parsed;
    }
    if (parsed.ready_fd >= 0 && parsed.unlock_fd == parsed.ready_fd) {
        parsed.error = "--ready-fd and --unlock-fd must differ";
        return parsed;
    }
    const bool lock_only = parsed.require_lock || parsed.ready_fd >= 0 || parsed.unlock_fd >= 0;
    if (lock_only && (parsed.print_config || parsed.command != Invocation::Command::Lock)) {
        parsed.error = "--require-lock, --ready-fd, and --unlock-fd only apply to lock";
        return parsed;
    }
    if (parsed.command == Invocation::Command::Status || parsed.command == Invocation::Command::Reload) {
        if (parsed.print_config || parsed.config.has_value() || !parsed.pam_service.empty()) {
            parsed.error = "status and reload do not take config or pam options";
            return parsed;
        }
    }
    if (parsed.command == Invocation::Command::Settings && !parsed.pam_service.empty()) {
        parsed.error = "--pam-service does not apply to settings";
        return parsed;
    }
    return parsed;
}

LoadRequest request_from_environment(const std::optional<std::filesystem::path>& only)
{
    const char* home_env = std::getenv("XDG_CONFIG_HOME");
    const char* user_home = std::getenv("HOME");
    std::string home;
    bool home_set = false;
    if (home_env != nullptr && home_env[0] == '/') {
        home = home_env;
        home_set = true;
    } else if (user_home != nullptr && user_home[0] == '/') {
        // Per the XDG Base Directory Specification, a relative XDG_CONFIG_HOME
        // is invalid and must be ignored, falling back to $HOME/.config.
        home = std::string(user_home) + "/.config";
        home_set = true;
    }
    const char* dirs = std::getenv("XDG_CONFIG_DIRS");
    const bool dirs_set = dirs != nullptr && dirs[0] != '\0';
    return request_from_xdg(only, home, home_set, dirs_set ? dirs : "", dirs_set);
}

} // namespace latch
