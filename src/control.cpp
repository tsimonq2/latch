// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "control.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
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

int remaining_ms(std::chrono::steady_clock::time_point deadline)
{
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
        return 0;
    }
    return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
}

bool wait_fd(int fd, short events, std::chrono::steady_clock::time_point deadline)
{
    while (true) {
        const int left = remaining_ms(deadline);
        if (left <= 0) {
            return false;
        }
        pollfd wait{};
        wait.fd = fd;
        wait.events = events;
        const int ready = poll(&wait, 1, left);
        if (ready > 0) {
            return (wait.revents & (events | POLLERR | POLLHUP)) != 0;
        }
        if (ready == 0) {
            return false;
        }
        if (errno != EINTR) {
            return false;
        }
    }
}

} // namespace

bool control_socket_present()
{
    const auto path = socket_path();
    std::error_code ec;
    return !path.empty() && std::filesystem::exists(path, ec);
}

bool ask_daemon(const std::string& command, std::string& reply)
{
    const auto path = socket_path();
    if (path.empty()) {
        return false;
    }
    const int timeout_ms = command == "lock" ? 8000 : 2000;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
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
    int connected = connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address);
    // A full accept queue is EAGAIN, and poll() cannot wait for it.
    while (connected != 0 && (errno == EAGAIN || errno == EINTR) && remaining_ms(deadline) > 0) {
        (void)poll(nullptr, 0, std::min(20, remaining_ms(deadline)));
        connected = connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address);
    }
    if (connected != 0) {
        if (errno != EINPROGRESS || !wait_fd(fd, POLLOUT, deadline)) {
            close(fd);
            return false;
        }
        int err = 0;
        socklen_t len = sizeof err;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
            close(fd);
            return false;
        }
    }
    if (!peer_is_us(fd)) {
        close(fd);
        return false;
    }
    const auto line = command + "\n";
    std::size_t sent = 0;
    while (sent < line.size()) {
        const ssize_t n = send(fd, line.data() + sent, line.size() - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && wait_fd(fd, POLLOUT, deadline)) {
            continue;
        }
        close(fd);
        return false;
    }
    reply.clear();
    while (reply.find('\n') == std::string::npos) {
        if (!wait_fd(fd, POLLIN, deadline)) {
            close(fd);
            return false;
        }
        char buffer[256] = {};
        const ssize_t got = read(fd, buffer, sizeof buffer);
        if (got > 0) {
            reply.append(buffer, static_cast<size_t>(got));
            continue;
        }
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        }
        break;
    }
    close(fd);
    // A reply cut off before its newline is not an answer.
    return reply.find('\n') != std::string::npos;
}

} // namespace latch
