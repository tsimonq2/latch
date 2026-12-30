#include "runtime.hpp"

#include "config.hpp"
#include "daemon.hpp"
#include "logind.hpp"
#include "unique_fd.hpp"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QSocketNotifier>
#include <QTimer>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/pidfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace latch {
namespace {

int g_signal_write_fd = -1;

void on_term_signal(int)
{
    const int saved = errno;
    if (g_signal_write_fd >= 0) {
        const char byte = 'q';
        if (write(g_signal_write_fd, &byte, 1) < 0) {
        }
    }
    errno = saved;
}

bool prepare_directory(const std::filesystem::path& dir, UniqueFd& dirfd)
{
    if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
        return false;
    }
    const int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) {
        close(fd);
        return false;
    }
    if (fchmod(fd, 0700) != 0) {
        close(fd);
        return false;
    }
    dirfd.reset(fd);
    return true;
}

void send_all_and_close(int fd, std::string_view reply)
{
    std::size_t sent = 0;
    while (sent < reply.size()) {
        const ssize_t n = send(fd, reply.data() + sent, reply.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        sent += static_cast<std::size_t>(n);
    }
    close(fd);
}

std::string resolve_lock_program(const std::filesystem::path& configured)
{
    if (!configured.empty() && configured != "/proc/self/exe") {
        return configured.string();
    }
    char exe[4096] = {};
    const ssize_t length = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (length > 0 && static_cast<size_t>(length) < sizeof exe - 1) {
        exe[length] = '\0';
        std::string program(exe, static_cast<size_t>(length));
        constexpr std::string_view kDeleted = " (deleted)";
        if (program.ends_with(kDeleted)) {
            std::string stripped = program.substr(0, program.size() - kDeleted.size());
            if (!stripped.empty() && access(stripped.c_str(), X_OK) == 0) {
                return stripped;
            }
        } else if (access(program.c_str(), X_OK) == 0) {
            return program;
        }
    }
#ifdef LATCH_INSTALL_BINDIR
    const std::string installed = std::string(LATCH_INSTALL_BINDIR) + "/latch";
    if (access(installed.c_str(), X_OK) == 0) {
        return installed;
    }
#endif
    return {};
}

class DaemonLoop : public QObject {
    Q_OBJECT
public:
    DaemonLoop(Config config, SystemLogin1& login, std::function<std::expected<Config, std::string>()> reload,
               DaemonOptions options, QObject* parent = nullptr)
        : QObject(parent)
        , login_(login)
        , daemon_(std::move(config), login_, [this] { spawn(); })
        , options_(std::move(options))
    {
        if (reload) {
            daemon_.set_reload(std::move(reload));
        }
        daemon_.set_unlock_child([this] { signal_child_unlock(); });

        ready_timer_.setSingleShot(true);
        ready_timer_.setInterval(4000);
        connect(&ready_timer_, &QTimer::timeout, this, [this] { daemon_.on_ready_timeout(); });

        spawn_timer_.setSingleShot(true);
        spawn_timer_.setInterval(6000);
        connect(&spawn_timer_, &QTimer::timeout, this, [this] { on_spawn_timeout(); });

        respawn_timer_.setSingleShot(true);
        connect(&respawn_timer_, &QTimer::timeout, this, [this] {
            if (child_pid_ <= 0 && daemon_.locked()) {
                daemon_.on_lock_request();
            }
        });

        stable_timer_.setSingleShot(true);
        stable_timer_.setInterval(3000);
        connect(&stable_timer_, &QTimer::timeout, this, [this] { crash_backoff_ms_ = 0; });
    }

    ~DaemonLoop() override
    {
        clear_ready_watch();
        clear_pidfd_watch();
        if (notifier_ != nullptr) {
            notifier_->setEnabled(false);
            notifier_ = nullptr;
        }
        if (signal_notifier_ != nullptr) {
            signal_notifier_->setEnabled(false);
            signal_notifier_ = nullptr;
        }
        g_signal_write_fd = -1;
        finish_lock_clients("ERR daemon stopping\n");
    }

    bool listen()
    {
        const auto dir = runtime_dir();
        if (dir.empty() || !prepare_directory(dir, dirfd_)) {
            return false;
        }
        const auto lock_path = dir / "daemon.lock";
        lock_fd_.reset(open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600));
        if (!lock_fd_) {
            return false;
        }
        if (flock(lock_fd_.get(), LOCK_EX | LOCK_NB) != 0) {
            already_ = (errno == EWOULDBLOCK || errno == EAGAIN);
            return false;
        }
        const auto path = control_socket_path();
        std::error_code ec;
        std::filesystem::remove(path, ec);
        listen_fd_.reset(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
        if (!listen_fd_) {
            return false;
        }
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const auto text = path.string();
        if (text.size() >= sizeof address.sun_path) {
            return false;
        }
        std::memcpy(address.sun_path, text.data(), text.size() + 1);
        const int bound = bind(listen_fd_.get(), reinterpret_cast<sockaddr*>(&address), sizeof address);
        if (bound != 0 || chmod(path.c_str(), 0600) != 0 || ::listen(listen_fd_.get(), 8) != 0) {
            return false;
        }
        notifier_ = new QSocketNotifier(listen_fd_.get(), QSocketNotifier::Read, this);
        connect(notifier_, &QSocketNotifier::activated, this, [this] { accept_one(); });

        int sig_pipe[2] = {-1, -1};
        if (pipe2(sig_pipe, O_CLOEXEC | O_NONBLOCK) == 0) {
            signal_read_fd_.reset(sig_pipe[0]);
            signal_write_fd_.reset(sig_pipe[1]);
            g_signal_write_fd = signal_write_fd_.get();
            std::signal(SIGTERM, on_term_signal);
            std::signal(SIGINT, on_term_signal);
            signal_notifier_ = new QSocketNotifier(signal_read_fd_.get(), QSocketNotifier::Read, this);
            connect(signal_notifier_, &QSocketNotifier::activated, this, [this] {
                char buf[16];
                while (read(signal_read_fd_.get(), buf, sizeof buf) > 0) {
                }
                if (auto* app = QCoreApplication::instance()) {
                    app->quit();
                }
            });
        }

        auto bus = QDBusConnection::systemBus();
        if (bus.isConnected()) {
            bus.connect(QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
                        QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("PrepareForSleep"), this,
                        SLOT(prepare_sleep(bool)));
            bus.connect(QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
                        QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("PrepareForShutdown"), this,
                        SLOT(prepare_shutdown(bool)));
            const QString session = login_.session_path();
            if (!session.isEmpty()) {
                bus.connect(QStringLiteral("org.freedesktop.login1"), session,
                            QStringLiteral("org.freedesktop.login1.Session"), QStringLiteral("Lock"), this,
                            SLOT(session_lock()));
                bus.connect(QStringLiteral("org.freedesktop.login1"), session,
                            QStringLiteral("org.freedesktop.login1.Session"), QStringLiteral("Unlock"), this,
                            SLOT(session_unlock()));
            }
        }
        return true;
    }

    bool already() const { return already_; }

public slots:
    void prepare_sleep(bool sleeping) { prepare(sleeping, true); }
    void prepare_shutdown(bool shutting_down) { prepare(shutting_down, false); }
    void session_lock() { daemon_.on_lock_request(); }
    void session_unlock() { daemon_.on_unlock_signal(); }

private:
    void clear_pidfd_watch()
    {
        if (pidfd_notifier_ != nullptr) {
            pidfd_notifier_->setEnabled(false);
            pidfd_notifier_->deleteLater();
            pidfd_notifier_ = nullptr;
        }
        if (poll_child_timer_ != nullptr) {
            poll_child_timer_->stop();
            poll_child_timer_->deleteLater();
            poll_child_timer_ = nullptr;
        }
        pidfd_.reset();
    }

    void clear_ready_watch()
    {
        if (ready_notifier_ != nullptr) {
            ready_notifier_->setEnabled(false);
            ready_notifier_->deleteLater();
            ready_notifier_ = nullptr;
        }
        ready_fd_.reset();
    }

    void finish_lock_clients(std::string_view reply)
    {
        auto clients = std::move(pending_lock_clients_);
        pending_lock_clients_.clear();
        for (int fd : clients) {
            send_all_and_close(fd, reply);
        }
    }

    void signal_child_unlock()
    {
        respawn_timer_.stop();
        if (unlock_write_fd_) {
            const char byte = 'U';
            if (write(unlock_write_fd_.get(), &byte, 1) < 0) {
            }
            unlock_write_fd_.reset();
        }
    }

    void schedule_respawn()
    {
        const int delay = crash_backoff_ms_;
        crash_backoff_ms_ = crash_backoff_ms_ == 0 ? 250 : std::min(crash_backoff_ms_ * 2, 5000);
        respawn_timer_.start(delay);
    }

    bool child_alive()
    {
        if (child_pid_ <= 0) {
            return false;
        }
        note_child_gone();
        if (child_pid_ <= 0) {
            return false;
        }
        return kill(child_pid_, 0) == 0;
    }

    void prepare(bool starting, bool sleep)
    {
        const bool alive = child_alive();
        if (sleep) {
            daemon_.on_prepare_sleep(starting, alive);
        } else {
            daemon_.on_prepare_shutdown(starting, alive);
        }
        if (starting && daemon_.release_pending()) {
            ready_timer_.start();
        } else if (!starting) {
            ready_timer_.stop();
        }
    }

    void handle_client_line(int client, std::string_view line)
    {
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
            line.remove_suffix(1);
        }
        if (line == "lock") {
            if (daemon_.locked() && !daemon_.starting() && child_alive()) {
                send_all_and_close(client, "OK\n");
                return;
            }
            if (pending_lock_clients_.size() >= 32) {
                send_all_and_close(client, "ERR too many pending requests\n");
                return;
            }
            pending_lock_clients_.push_back(client);
            daemon_.on_lock_request();
            return;
        }
        const auto reply = daemon_.on_line(line);
        send_all_and_close(client, reply);
    }

    void accept_one()
    {
        while (true) {
            const int client = accept4(listen_fd_.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (client < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return;
            }
            if (!peer_is_us(client) || active_readers_ >= 16) {
                close(client);
                continue;
            }
            ++active_readers_;
            auto* note = new QSocketNotifier(client, QSocketNotifier::Read, this);
            auto* timer = new QTimer(this);
            timer->setSingleShot(true);
            timer->setInterval(500);

            auto cleanup = [this, note, timer]() {
                note->setEnabled(false);
                note->deleteLater();
                timer->stop();
                timer->deleteLater();
                if (active_readers_ > 0) {
                    --active_readers_;
                }
            };

            connect(timer, &QTimer::timeout, this, [client, cleanup]() {
                cleanup();
                close(client);
            });
            connect(note, &QSocketNotifier::activated, this, [this, client, cleanup]() {
                char buffer[256] = {};
                ssize_t got = 0;
                do {
                    got = read(client, buffer, sizeof buffer - 1);
                } while (got < 0 && errno == EINTR);
                if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    return;
                }
                cleanup();
                if (got > 0) {
                    handle_client_line(client, std::string_view(buffer, static_cast<size_t>(got)));
                } else {
                    close(client);
                }
            });
            timer->start();
        }
    }

    void note_child_gone()
    {
        if (child_pid_ <= 0) {
            return;
        }
        int status = 0;
        const pid_t got = waitpid(child_pid_, &status, WNOHANG);
        if (got == 0) {
            return;
        }
        if (got < 0 && errno == EINTR) {
            return;
        }
        child_pid_ = -1;
        clear_pidfd_watch();
        clear_ready_watch();
        unlock_write_fd_.reset();
        spawn_timer_.stop();
        stable_timer_.stop();
        const bool clean_exit = (got > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        const bool fatal_compositor =
            (got > 0 && WIFEXITED(status) && (WEXITSTATUS(status) == 3 || WEXITSTATUS(status) == 5));
        const bool should_respawn = daemon_.on_child_exited(clean_exit, fatal_compositor);
        if (should_respawn) {
            schedule_respawn();
        } else {
            ready_timer_.stop();
            crash_backoff_ms_ = 0;
            finish_lock_clients(clean_exit ? "OK\n" : "ERR lock failed\n");
        }
    }

    void on_spawn_timeout()
    {
        if (!daemon_.starting()) {
            return;
        }
        const pid_t stuck = child_pid_;
        clear_ready_watch();
        unlock_write_fd_.reset();
        finish_lock_clients("ERR lock timed out\n");
        daemon_.on_spawn_timeout();
        if (stuck > 0) {
            (void)kill(stuck, SIGTERM);
            QTimer::singleShot(500, this, [this, stuck] {
                if (child_pid_ == stuck) {
                    (void)kill(stuck, SIGKILL);
                }
            });
        }
    }

    void watch_child(pid_t pid)
    {
        clear_pidfd_watch();
        child_pid_ = pid;
        const int raw = static_cast<int>(syscall(SYS_pidfd_open, pid, static_cast<unsigned int>(PIDFD_NONBLOCK)));
        if (raw < 0) {
            poll_child_timer_ = new QTimer(this);
            poll_child_timer_->setInterval(200);
            connect(poll_child_timer_, &QTimer::timeout, this, [this] { note_child_gone(); });
            poll_child_timer_->start();
            return;
        }
        pidfd_.reset(raw);
        pidfd_notifier_ = new QSocketNotifier(pidfd_.get(), QSocketNotifier::Read, this);
        connect(pidfd_notifier_, &QSocketNotifier::activated, this, [this] { note_child_gone(); });
    }

    void spawn()
    {
        respawn_timer_.stop();
        clear_ready_watch();
        unlock_write_fd_.reset();

        const std::string program = resolve_lock_program(options_.lock_program);
        if (program.empty()) {
            const bool should_respawn = daemon_.on_child_exited(false, false);
            finish_lock_clients("ERR cannot find latch binary\n");
            if (should_respawn) {
                schedule_respawn();
            }
            return;
        }

        int ready_pipe[2] = {-1, -1};
        if (pipe2(ready_pipe, O_CLOEXEC) != 0) {
            const bool should_respawn = daemon_.on_child_exited(false, false);
            finish_lock_clients("ERR lock failed\n");
            if (should_respawn) {
                schedule_respawn();
            }
            return;
        }
        int unlock_pipe[2] = {-1, -1};
        if (pipe2(unlock_pipe, O_CLOEXEC) != 0) {
            close(ready_pipe[0]);
            close(ready_pipe[1]);
            const bool should_respawn = daemon_.on_child_exited(false, false);
            finish_lock_clients("ERR lock failed\n");
            if (should_respawn) {
                schedule_respawn();
            }
            return;
        }

        std::vector<std::string> arg_storage;
        arg_storage.push_back(program);
        arg_storage.push_back("lock");
        arg_storage.push_back("--ready-fd");
        arg_storage.push_back("3");
        arg_storage.push_back("--unlock-fd");
        arg_storage.push_back("4");
        if (options_.config_path) {
            arg_storage.push_back("--config");
            arg_storage.push_back(options_.config_path->string());
        }
        if (!options_.pam_service.empty()) {
            arg_storage.push_back("--pam-service");
            arg_storage.push_back(options_.pam_service);
        }
        std::vector<char*> argv;
        argv.reserve(arg_storage.size() + 1);
        for (auto& s : arg_storage) {
            argv.push_back(s.data());
        }
        argv.push_back(nullptr);

        const pid_t pid = fork();
        if (pid < 0) {
            close(ready_pipe[0]);
            close(ready_pipe[1]);
            close(unlock_pipe[0]);
            close(unlock_pipe[1]);
            const bool should_respawn = daemon_.on_child_exited(false, false);
            finish_lock_clients("ERR lock failed\n");
            if (should_respawn) {
                schedule_respawn();
            }
            return;
        }
        if (pid == 0) {
            // Move pipe fds >= 5 first so dup2 onto 3 and 4 cannot collide.
            const int ready_src = fcntl(ready_pipe[1], F_DUPFD_CLOEXEC, 5);
            const int unlock_src = fcntl(unlock_pipe[0], F_DUPFD_CLOEXEC, 5);
            close(ready_pipe[0]);
            close(ready_pipe[1]);
            close(unlock_pipe[0]);
            close(unlock_pipe[1]);
            if (ready_src < 0 || unlock_src < 0 || dup2(ready_src, 3) < 0 || dup2(unlock_src, 4) < 0) {
                _exit(127);
            }
            close(ready_src);
            close(unlock_src);
            execv(argv[0], argv.data());
            _exit(127);
        }

        close(ready_pipe[1]);
        close(unlock_pipe[0]);
        ready_fd_.reset(ready_pipe[0]);
        unlock_write_fd_.reset(unlock_pipe[1]);
        watch_child(pid);
        spawn_timer_.start();

        ready_notifier_ = new QSocketNotifier(ready_fd_.get(), QSocketNotifier::Read, this);
        connect(ready_notifier_, &QSocketNotifier::activated, this, [this] {
            char byte = 0;
            ssize_t n = 0;
            do {
                n = read(ready_fd_.get(), &byte, 1);
            } while (n < 0 && errno == EINTR);
            clear_ready_watch();
            if (n == 1 && byte == '\n') {
                ready_timer_.stop();
                spawn_timer_.stop();
                daemon_.on_child_ready();
                finish_lock_clients("OK\n");
                stable_timer_.start();
                return;
            }
            // Child closed ready fd without signalling ready. Reap without
            // blocking; if it is still running, spawn_timer_ will clean it up.
            note_child_gone();
        });
    }

    SystemLogin1& login_;
    SessionDaemon daemon_;
    DaemonOptions options_;
    UniqueFd dirfd_;
    UniqueFd lock_fd_;
    UniqueFd listen_fd_;
    UniqueFd pidfd_;
    UniqueFd ready_fd_;
    UniqueFd unlock_write_fd_;
    UniqueFd signal_read_fd_;
    UniqueFd signal_write_fd_;
    QSocketNotifier* notifier_ = nullptr;
    QSocketNotifier* pidfd_notifier_ = nullptr;
    QSocketNotifier* ready_notifier_ = nullptr;
    QSocketNotifier* signal_notifier_ = nullptr;
    QTimer* poll_child_timer_ = nullptr;
    QTimer ready_timer_;
    QTimer spawn_timer_;
    QTimer respawn_timer_;
    QTimer stable_timer_;
    std::vector<int> pending_lock_clients_;
    int active_readers_ = 0;
    int crash_backoff_ms_ = 0;
    pid_t child_pid_ = -1;
    bool already_ = false;
};

} // namespace

int run_daemon(const Config& config, std::function<std::expected<Config, std::string>()> reload,
               DaemonOptions options)
{
    SystemLogin1 login;
    DaemonLoop loop(config, login, std::move(reload), std::move(options));
    if (!loop.listen()) {
        return loop.already() ? 0 : 4;
    }
    return QCoreApplication::instance()->exec();
}

} // namespace latch

#include "runtime.moc"
