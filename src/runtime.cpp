#include "runtime.hpp"

#include "daemon.hpp"
#include "logind.hpp"

#include <QDBusConnection>
#include <QCoreApplication>
#include <QSocketNotifier>
#include <QTimer>

#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace latch {
namespace {

std::filesystem::path runtime_dir()
{
    const char* dir = std::getenv("XDG_RUNTIME_DIR");
    if (dir == nullptr || dir[0] != '/') {
        return {};
    }
    return std::filesystem::path(dir) / "latch";
}

std::filesystem::path socket_path()
{
    const auto dir = runtime_dir();
    if (dir.empty()) {
        return {};
    }
    return dir / "control.sock";
}

class DaemonLoop : public QObject {
    Q_OBJECT
public:
    DaemonLoop(Config config, QObject* parent = nullptr)
        : QObject(parent)
        , login_()
        , daemon_(std::move(config), login_, [this] { spawn(); })
    {
    }

    bool listen()
    {
        const auto dir = runtime_dir();
        if (dir.empty()) {
            return false;
        }
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::filesystem::permissions(dir, std::filesystem::perms::owner_all, ec);
        const auto lock_path = dir / "daemon.lock";
        lock_fd_ = open(lock_path.c_str(), O_CREAT | O_RDWR, 0600);
        if (lock_fd_ < 0 || flock(lock_fd_, LOCK_EX | LOCK_NB) != 0) {
            already_ = lock_fd_ >= 0;
            return false;
        }
        const auto path = socket_path();
        std::filesystem::remove(path, ec);
        listen_fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listen_fd_ < 0) {
            return false;
        }
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const auto text = path.string();
        if (text.size() >= sizeof address.sun_path) {
            return false;
        }
        std::strncpy(address.sun_path, text.c_str(), sizeof address.sun_path - 1);
        if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 ||
            ::listen(listen_fd_, 4) != 0) {
            return false;
        }
        notifier_ = new QSocketNotifier(listen_fd_, QSocketNotifier::Read, this);
        connect(notifier_, &QSocketNotifier::activated, this, [this] { accept_one(); });
        auto bus = QDBusConnection::systemBus();
        if (bus.isConnected()) {
            bus.connect(QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
                        QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("PrepareForSleep"), this,
                        SLOT(prepare_sleep(bool)));
        }
        return true;
    }

    bool already() const { return already_; }

public slots:
    void prepare_sleep(bool sleeping)
    {
        const bool child = child_pid_ > 0 && kill(child_pid_, 0) == 0;
        daemon_.on_prepare_sleep(sleeping, child && daemon_.locked());
        if (sleeping) {
            auto* timer = new QTimer(this);
            timer->setSingleShot(true);
            connect(timer, &QTimer::timeout, this, [this, timer] {
                daemon_.on_ready_timeout();
                timer->deleteLater();
            });
            timer->start(4000);
        }
    }

private:
    void accept_one()
    {
        const int client = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) {
            return;
        }
        char buffer[256] = {};
        const ssize_t got = read(client, buffer, sizeof buffer - 1);
        if (got > 0) {
            const auto reply = daemon_.on_line(std::string_view(buffer, static_cast<size_t>(got)));
            (void)write(client, reply.data(), reply.size());
        }
        close(client);
    }

    void spawn()
    {
        int pipe_fd[2] = {-1, -1};
        if (pipe(pipe_fd) != 0) {
            return;
        }
        const pid_t pid = fork();
        if (pid == 0) {
            dup2(pipe_fd[1], 3);
            close(pipe_fd[0]);
            if (pipe_fd[1] != 3) {
                close(pipe_fd[1]);
            }
            char exe[4096] = {};
            const ssize_t length = readlink("/proc/self/exe", exe, sizeof exe - 1);
            if (length > 0) {
                exe[length] = '\0';
                execl(exe, exe, "lock", "--ready-fd", "3", nullptr);
            }
            _exit(127);
        }
        close(pipe_fd[1]);
        child_pid_ = pid;
        auto* ready = new QSocketNotifier(pipe_fd[0], QSocketNotifier::Read, this);
        connect(ready, &QSocketNotifier::activated, this, [this, ready] {
            char byte = 0;
            (void)read(ready->socket(), &byte, 1);
            daemon_.on_child_ready();
            ready->setEnabled(false);
            ready->deleteLater();
        });
    }

    SystemLogin1 login_;
    SessionDaemon daemon_;
    int lock_fd_ = -1;
    int listen_fd_ = -1;
    pid_t child_pid_ = -1;
    QSocketNotifier* notifier_ = nullptr;
    bool already_ = false;
};

} // namespace

int run_daemon(const Config& config)
{
    DaemonLoop loop(config);
    if (!loop.listen()) {
        return loop.already() ? 0 : 4;
    }
    return QCoreApplication::instance()->exec();
}

bool ask_daemon(const std::string& command, std::string& reply)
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
    std::strncpy(address.sun_path, text.c_str(), sizeof address.sun_path - 1);
    if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) {
        close(fd);
        return false;
    }
    const auto line = command + "\n";
    if (write(fd, line.data(), line.size()) < 0) {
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

#include "runtime.moc"
