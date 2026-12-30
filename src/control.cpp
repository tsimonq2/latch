#include "control.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace latch {
namespace {

std::filesystem::path socket_path()
{
    const char* dir = std::getenv("XDG_RUNTIME_DIR");
    if (dir == nullptr || dir[0] != '/') {
        return {};
    }
    return std::filesystem::path(dir) / "latch" / "control.sock";
}

bool peer_is_us(int fd)
{
    ucred cred{};
    socklen_t len = sizeof cred;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
        return false;
    }
    return cred.uid == geteuid();
}

} // namespace

bool ask_daemon(const std::string& command, std::string& reply, int timeout_ms)
{
    const auto path = socket_path();
    if (path.empty()) {
        return false;
    }
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto text = path.string();
    if (text.size() >= sizeof address.sun_path) {
        close(fd);
        return false;
    }
    std::memcpy(address.sun_path, text.data(), text.size() + 1);
    if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 || !peer_is_us(fd)) {
        close(fd);
        return false;
    }
    const auto line = command + "\n";
    if (send(fd, line.data(), line.size(), MSG_NOSIGNAL) < 0) {
        close(fd);
        return false;
    }
    pollfd wait{};
    wait.fd = fd;
    wait.events = POLLIN;
    if (poll(&wait, 1, timeout_ms) <= 0) {
        close(fd);
        return false;
    }
    char buffer[256] = {};
    const ssize_t got = read(fd, buffer, sizeof buffer - 1);
    close(fd);
    if (got <= 0) {
        return false;
    }
    reply.assign(buffer, static_cast<size_t>(got));
    return true;
}

} // namespace latch
