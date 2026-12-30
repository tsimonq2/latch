#include "control.hpp"

#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace latch {

std::filesystem::path runtime_dir()
{
    const char* dir = std::getenv("XDG_RUNTIME_DIR");
    if (dir == nullptr || dir[0] != '/') {
        return {};
    }
    return std::filesystem::path(dir) / "latch";
}

std::filesystem::path control_socket_path()
{
    const auto dir = runtime_dir();
    if (dir.empty()) {
        return {};
    }
    return dir / "control.sock";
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

bool ask_daemon(const std::string& command, std::string& reply, int timeout_ms)
{
    reply.clear();
    const auto path = control_socket_path();
    if (path.empty()) {
        return false;
    }
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }
    if (timeout_ms > 0) {
        timeval tv{};
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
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
    std::size_t sent = 0;
    while (sent < line.size()) {
        const ssize_t n = send(fd, line.data() + sent, line.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }
    char buffer[256] = {};
    ssize_t got = 0;
    do {
        got = read(fd, buffer, sizeof buffer - 1);
    } while (got < 0 && errno == EINTR);
    close(fd);
    if (got <= 0) {
        return false;
    }
    reply.assign(buffer, static_cast<size_t>(got));
    return true;
}

} // namespace latch
