#include "runtime.hpp"

#include "config.hpp"
#include "daemon.hpp"
#include "logind.hpp"
#include "spawn_path.hpp"
#include "unique_fd.hpp"

#include <QDBusConnection>
#include <QCoreApplication>
#include <QSocketNotifier>
#include <QTimer>

#include <sys/file.h>
#include <sys/pidfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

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

bool peer_is_us(int fd)
{
    ucred cred{};
    socklen_t len = sizeof cred;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
        return false;
    }
    return cred.uid == geteuid();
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

class DaemonLoop : public QObject {
    Q_OBJECT
public:
    DaemonLoop(Config config, SystemLogin1& login, std::function<std::expected<Config, std::string>()> reload,
               std::filesystem::path program, std::filesystem::path config_file, std::string pam_service,
               QObject* parent = nullptr)
        : QObject(parent)
        , login_(login)
        , daemon_(std::move(config), login_, [this] { spawn(); })
        , program_(std::move(program))
        , config_file_(std::move(config_file))
        , pam_service_(std::move(pam_service))
        , current_config_(daemon_.config())
    {
        daemon_.set_unlock_child([this] { signal_child_unlock(); });
        if (reload) {
            daemon_.set_reload([this, reload = std::move(reload)]() -> std::expected<Config, std::string> {
                auto next = reload();
                if (!next) {
                    return next;
                }
                current_config_ = *next;
                if (!save_snapshot()) {
                    return std::unexpected(std::string("cannot save validated config"));
                }
                return next;
            });
        }
        ready_timer_.setSingleShot(true);
        ready_timer_.setInterval(4000);
        connect(&ready_timer_, &QTimer::timeout, this, [this] { daemon_.on_ready_timeout(); });
        lock_wait_timer_.setSingleShot(true);
        lock_wait_timer_.setInterval(kLockReadyTimeoutMs);
        connect(&lock_wait_timer_, &QTimer::timeout, this, [this] { on_lock_wait_timeout(); });
        child_ready_timer_.setSingleShot(true);
        child_ready_timer_.setInterval(kLockReadyTimeoutMs);
        connect(&child_ready_timer_, &QTimer::timeout, this, [this] { on_child_ready_timeout(); });
    }

    bool listen()
    {
        const auto dir = runtime_dir();
        if (dir.empty() || !prepare_directory(dir, dirfd_)) {
            return false;
        }
        if (!save_snapshot()) {
            return false;
        }
        const auto lock_path = dir / "daemon.lock";
        lock_fd_.reset(open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600));
        if (!lock_fd_ || flock(lock_fd_.get(), LOCK_EX | LOCK_NB) != 0) {
            already_ = static_cast<bool>(lock_fd_);
            return false;
        }
        const auto path = socket_path();
        std::error_code ec;
        std::filesystem::remove(path, ec);
        listen_fd_.reset(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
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
        const mode_t previous = umask(0077);
        const int bound = bind(listen_fd_.get(), reinterpret_cast<sockaddr*>(&address), sizeof address);
        umask(previous);
        if (bound != 0 || ::listen(listen_fd_.get(), 4) != 0) {
            return false;
        }
        if (chmod(path.c_str(), 0600) != 0) {
            return false;
        }
        notifier_ = new QSocketNotifier(listen_fd_.get(), QSocketNotifier::Read, this);
        connect(notifier_, &QSocketNotifier::activated, this, [this] { accept_one(); });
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

    void adopt_existing()
    {
        const auto path = runtime_dir() / "locker";
        std::ifstream in(path);
        pid_t pid = -1;
        unsigned long long start = 0;
        long long locked_for = 0;
        if (!(in >> pid >> start >> locked_for) || pid <= 0) {
            return;
        }
        if (!same_process(pid, start)) {
            if (locked_for > 0) {
                daemon_.on_lock_request();
            }
            return;
        }
        watch_child(pid);
        daemon_.on_lock_request();
        daemon_.on_child_ready();
    }

public slots:
    void prepare_sleep(bool sleeping) { prepare(sleeping, true); }
    void prepare_shutdown(bool shutting_down) { prepare(shutting_down, false); }
    void session_lock() { daemon_.on_lock_request(); }
    void session_unlock() { daemon_.on_unlock_signal(); }

private:
    bool child_alive()
    {
        if (child_pid_ <= 0) {
            return false;
        }
        int status = 0;
        const pid_t got = waitpid(child_pid_, &status, WNOHANG);
        if (got == child_pid_) {
            note_child_status(status);
            return child_pid_ > 0;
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
        if (starting) {
            ready_timer_.start();
        } else {
            ready_timer_.stop();
        }
    }

    void accept_one()
    {
        const int client = accept4(listen_fd_.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (client < 0) {
            return;
        }
        if (!peer_is_us(client)) {
            close(client);
            return;
        }
        pollfd wait{};
        wait.fd = client;
        wait.events = POLLIN;
        if (poll(&wait, 1, 500) <= 0) {
            close(client);
            return;
        }
        char buffer[256] = {};
        const ssize_t got = read(client, buffer, sizeof buffer - 1);
        if (got > 0) {
            handle_client_line(client, std::string_view(buffer, static_cast<size_t>(got)));
            return;
        }
        close(client);
    }

    void handle_client_line(int client, std::string_view line)
    {
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
            line.remove_suffix(1);
        }
        if (line == "lock") {
            handle_lock(client);
            return;
        }
        const auto reply = daemon_.on_line(line);
        send_reply(client, reply);
        close(client);
    }

    void handle_lock(int client)
    {
        if (daemon_.covered() && child_alive()) {
            send_reply(client, "OK\n");
            close(client);
            return;
        }
        pending_lock_clients_.push_back(client);
        daemon_.on_lock_request();
        if (child_pid_ <= 0 && !daemon_.covered() && !recovering_) {
            finish_lock_clients("ERR lock failed\n");
            return;
        }
        if (!lock_wait_timer_.isActive()) {
            lock_wait_timer_.start();
        }
    }

    void send_reply(int client, std::string_view reply)
    {
        std::size_t sent = 0;
        while (sent < reply.size()) {
            const ssize_t n = send(client, reply.data() + sent, reply.size() - sent, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            sent += static_cast<std::size_t>(n);
        }
    }

    void finish_lock_clients(std::string_view reply)
    {
        lock_wait_timer_.stop();
        auto clients = std::move(pending_lock_clients_);
        pending_lock_clients_.clear();
        for (int fd : clients) {
            send_reply(fd, reply);
            close(fd);
        }
    }

    void on_lock_wait_timeout()
    {
        if (daemon_.covered()) {
            finish_lock_clients("OK\n");
            return;
        }
        finish_lock_clients("ERR lock timed out\n");
    }

    void note_child_lost()
    {
        // waitpid cannot report the exit. Treat the missing child as a crash,
        // not as a clean unlock.
        note_child_status(SIGKILL);
    }

    void note_child_gone()
    {
        if (child_pid_ <= 0) {
            return;
        }
        int status = 0;
        pid_t got = 0;
        do {
            got = waitpid(child_pid_, &status, WNOHANG);
        } while (got < 0 && errno == EINTR);
        if (got == 0) {
            return;
        }
        if (got == child_pid_) {
            note_child_status(status);
            return;
        }
        if (got < 0 && errno == ECHILD) {
            note_child_lost();
        }
    }

    void retire_ready()
    {
        if (ready_note_ != nullptr) {
            ready_note_->setEnabled(false);
            ready_note_->deleteLater();
            ready_note_ = nullptr;
        }
        ready_fd_.reset();
    }

    bool take_ready_byte()
    {
        if (!ready_fd_) {
            return false;
        }
        char byte = 0;
        const ssize_t n = read(ready_fd_.get(), &byte, 1);
        if (n == 1 && byte == '\n') {
            daemon_.on_child_ready();
            recovering_ = false;
            daemon_.set_recovering(false);
            recovery_armed_ = false;
            recovery_delay_ms_ = 250;
            child_ready_timer_.stop();
            finish_lock_clients("OK\n");
            return true;
        }
        return false;
    }

    void start_recovery_watch()
    {
        if (child_pid_ > 0 && !daemon_.covered()) {
            child_ready_timer_.start();
        }
    }

    void retry_recovery()
    {
        if (!recovering_ || child_pid_ > 0 || !daemon_.locked()) {
            return;
        }
        if (!recovery_armed_) {
            if (!daemon_.on_child_crashed()) {
                schedule_recovery_retry(10000);
                return;
            }
            recovery_armed_ = true;
        }
        recovery_armed_ = false;
        daemon_.on_lock_request();
        start_recovery_watch();
    }

    void schedule_recovery_retry(int delay_ms)
    {
        QTimer::singleShot(delay_ms, this, [this] { retry_recovery(); });
    }

    void fail_spawn()
    {
        child_ready_timer_.stop();
        retire_ready();
        if (daemon_.release_pending()) {
            std::cerr << "latch: locker could not start before sleep; releasing sleep delay\n";
            daemon_.on_ready_timeout();
        }
        if (recovering_) {
            daemon_.on_spawn_failed();
            if (daemon_.on_child_crashed()) {
                recovery_armed_ = true;
                const int delay = recovery_delay_ms_;
                recovery_delay_ms_ = std::min(recovery_delay_ms_ * 2, 5000);
                schedule_recovery_retry(delay);
            } else {
                recovery_armed_ = false;
                schedule_recovery_retry(10000);
            }
            return;
        }
        daemon_.on_child_exited();
        if (daemon_.release_pending()) {
            std::cerr << "latch: locker could not start before sleep; releasing sleep delay\n";
            daemon_.on_ready_timeout();
        }
        finish_lock_clients("ERR lock failed\n");
    }

    void on_child_ready_timeout()
    {
        if (daemon_.covered() || child_pid_ <= 0) {
            return;
        }
        const pid_t dying = child_pid_;
        retiring_ = true;
        // The daemon cannot prove the child never acquired the compositor
        // lock. Keep the session locked and recover after this child exits.
        recovering_ = true;
        daemon_.set_recovering(true);
        if (!pending_lock_clients_.empty()) {
            finish_lock_clients("ERR lock timed out\n");
        }
        kill(dying, SIGTERM);
        QTimer::singleShot(200, this, [this, dying] {
            if (child_pid_ == dying && !daemon_.covered()) {
                kill(dying, SIGKILL);
            }
        });
    }

    void note_child_status(int status)
    {
        (void)take_ready_byte();
        retire_ready();
        const bool was_covered = daemon_.covered();
        const bool unlocked = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        child_pid_ = -1;
        pidfd_.reset();
        stop_poll_timer();
        if (!daemon_.release_pending()) {
            ready_timer_.stop();
        }
        child_ready_timer_.stop();
        if (unlocked && was_covered && !recovering_) {
            recovering_ = false;
            recovery_armed_ = false;
            recovery_delay_ms_ = 250;
            clear_locker_record();
            daemon_.on_child_exited();
            return;
        }
        if (was_covered || recovering_) {
            recovering_ = true;
            daemon_.set_recovering(true);
            if (daemon_.on_child_crashed()) {
                recovery_armed_ = false;
                daemon_.on_lock_request();
                start_recovery_watch();
            } else {
                recovery_armed_ = false;
                schedule_recovery_retry(10000);
            }
            return;
        }
        if (daemon_.release_pending() && !was_covered) {
            daemon_.on_child_exited();
            finish_lock_clients("ERR lock failed\n");
            QTimer::singleShot(250, this, [this] {
                if (!daemon_.release_pending() || child_pid_ > 0 || daemon_.covered()) {
                    return;
                }
                daemon_.on_lock_request();
                if (child_pid_ > 0) {
                    start_recovery_watch();
                    return;
                }
                std::cerr << "latch: locker exited before the screen was covered; releasing sleep delay\n";
                daemon_.on_ready_timeout();
            });
            return;
        }
        if (retiring_ || recovering_) {
            retiring_ = false;
            recovering_ = true;
            daemon_.set_recovering(true);
            daemon_.on_spawn_failed();
            if (daemon_.on_child_crashed()) {
                recovery_armed_ = false;
                daemon_.on_lock_request();
                start_recovery_watch();
            } else {
                recovery_armed_ = false;
                schedule_recovery_retry(10000);
            }
            return;
        }
        daemon_.on_child_exited();
        finish_lock_clients("ERR lock failed\n");
    }

    void watch_child(pid_t pid)
    {
        stop_poll_timer();
        child_pid_ = pid;
        int raw = static_cast<int>(syscall(SYS_pidfd_open, pid, static_cast<unsigned int>(PIDFD_NONBLOCK)));
        if (std::getenv("LATCH_FORCE_CHILD_POLL") != nullptr) {
            if (raw >= 0) {
                close(raw);
            }
            raw = -1;
        }
        if (raw < 0) {
            if (poll_timer_ == nullptr) {
                poll_timer_ = new QTimer(this);
                poll_timer_->setInterval(200);
                connect(poll_timer_, &QTimer::timeout, this, [this] {
                    note_child_gone();
                    if (child_pid_ < 0) {
                        stop_poll_timer();
                    }
                });
            }
            poll_timer_->start();
            return;
        }
        pidfd_.reset(raw);
        auto* note = new QSocketNotifier(pidfd_.get(), QSocketNotifier::Read, this);
        connect(note, &QSocketNotifier::activated, this, [this, note] {
            note_child_gone();
            note->setEnabled(false);
            note->deleteLater();
        });
    }

    static bool same_process(pid_t pid, unsigned long long start)
    {
        std::ifstream in(std::filesystem::path("/proc") / std::to_string(pid) / "stat");
        std::string line;
        if (!std::getline(in, line)) {
            return false;
        }
        const auto close = line.rfind(')');
        if (close == std::string::npos) {
            return false;
        }
        std::istringstream rest(line.substr(close + 2));
        std::string field;
        for (int i = 0; i < 19; ++i) {
            if (!(rest >> field)) {
                return false;
            }
        }
        unsigned long long got = 0;
        return (rest >> got) && got == start;
    }

    static unsigned long long process_start(pid_t pid)
    {
        std::ifstream in(std::filesystem::path("/proc") / std::to_string(pid) / "stat");
        std::string line;
        if (!std::getline(in, line)) {
            return 0;
        }
        const auto close = line.rfind(')');
        if (close == std::string::npos) {
            return 0;
        }
        std::istringstream rest(line.substr(close + 2));
        std::string field;
        for (int i = 0; i < 19; ++i) {
            if (!(rest >> field)) {
                return 0;
            }
        }
        unsigned long long start = 0;
        rest >> start;
        return start;
    }

    void write_locker_record(pid_t pid)
    {
        const auto path = runtime_dir() / "locker";
        std::ofstream out(path, std::ios::trunc);
        out << pid << ' ' << process_start(pid) << " 1\n";
        std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    }

    void clear_locker_record()
    {
        std::error_code ec;
        std::filesystem::remove(runtime_dir() / "locker", ec);
    }

    bool save_snapshot()
    {
        const auto dir = runtime_dir();
        if (dir.empty()) {
            return false;
        }
        snapshot_ = dir / "validated.yaml";
        return static_cast<bool>(write_config_snapshot(current_config_, snapshot_));
    }

    void signal_child_unlock()
    {
        if (!unlock_write_fd_) {
            return;
        }
        const char byte = 'u';
        if (write(unlock_write_fd_.get(), &byte, 1) < 0) {
            std::cerr << "latch: failed to ask the locker to unlock\n";
        }
    }

    void stop_poll_timer()
    {
        if (poll_timer_ != nullptr) {
            poll_timer_->stop();
        }
    }

    void spawn()
    {
        if (child_pid_ > 0) {
            return;
        }
        retire_ready();
        std::string program = program_.string();
        if (program.empty() || program == "/proc/self/exe") {
            char exe[4096] = {};
            const ssize_t length = readlink("/proc/self/exe", exe, sizeof exe - 1);
            if (length <= 0 || static_cast<size_t>(length) >= sizeof exe - 1) {
                fail_spawn();
                return;
            }
            exe[length] = '\0';
            program = usable_exe_path(std::string(exe, static_cast<size_t>(length)));
            if (program.empty()) {
                std::cerr << "latch: cannot spawn locker after upgrade; executable is missing\n";
                fail_spawn();
                return;
            }
        } else {
            program = usable_exe_path(std::move(program));
            if (program.empty()) {
                std::cerr << "latch: locker executable is missing or not executable\n";
                fail_spawn();
                return;
            }
        }
        int pipe_fd[2] = {-1, -1};
        int unlock_pipe[2] = {-1, -1};
        if (pipe2(pipe_fd, O_CLOEXEC | O_NONBLOCK) != 0) {
            fail_spawn();
            return;
        }
        if (pipe2(unlock_pipe, O_CLOEXEC) != 0) {
            close(pipe_fd[0]);
            close(pipe_fd[1]);
            fail_spawn();
            return;
        }
        const pid_t pid = fork();
        if (pid < 0) {
            close(pipe_fd[0]);
            close(pipe_fd[1]);
            close(unlock_pipe[0]);
            close(unlock_pipe[1]);
            fail_spawn();
            return;
        }
        if (pid == 0) {
            if (pipe_fd[1] != 3) {
                if (dup2(pipe_fd[1], 3) < 0) {
                    _exit(127);
                }
                close(pipe_fd[1]);
            } else if (fcntl(3, F_SETFD, 0) != 0) {
                _exit(127);
            }
            const int flags = fcntl(3, F_GETFL, 0);
            if (flags >= 0) {
                (void)fcntl(3, F_SETFL, flags & ~O_NONBLOCK);
            }
            if (pipe_fd[0] != 3) {
                close(pipe_fd[0]);
            }
            if (dup2(unlock_pipe[0], 4) < 0 || fcntl(4, F_SETFD, 0) != 0) {
                _exit(127);
            }
            close(unlock_pipe[0]);
            close(unlock_pipe[1]);
            const char* config_arg = snapshot_.empty() ? nullptr : snapshot_.c_str();
            const char* pam_arg = pam_service_.empty() ? nullptr : pam_service_.c_str();
            if (config_arg != nullptr && pam_arg != nullptr) {
                execl(program.c_str(), program.c_str(), "lock", "--ready-fd", "3", "--unlock-fd", "4",
                      "--require-lock", "--config", config_arg, "--pam-service", pam_arg, nullptr);
            } else if (config_arg != nullptr) {
                execl(program.c_str(), program.c_str(), "lock", "--ready-fd", "3", "--unlock-fd", "4",
                      "--require-lock", "--config", config_arg, nullptr);
            } else if (pam_arg != nullptr) {
                execl(program.c_str(), program.c_str(), "lock", "--ready-fd", "3", "--unlock-fd", "4",
                      "--require-lock", "--pam-service", pam_arg, nullptr);
            } else {
                execl(program.c_str(), program.c_str(), "lock", "--ready-fd", "3", "--unlock-fd", "4",
                      "--require-lock", nullptr);
            }
            _exit(127);
        }
        close(unlock_pipe[0]);
        unlock_write_fd_.reset(unlock_pipe[1]);
        close(pipe_fd[1]);
        std::cerr << "latch: spawn locker\n";
        watch_child(pid);
        write_locker_record(pid);
        ready_fd_.reset(pipe_fd[0]);
        ready_note_ = new QSocketNotifier(ready_fd_.get(), QSocketNotifier::Read, this);
        connect(ready_note_, &QSocketNotifier::activated, this, [this] {
            if (!ready_fd_) {
                return;
            }
            char byte = 0;
            const ssize_t n = read(ready_fd_.get(), &byte, 1);
            if (n == 1 && byte == '\n') {
                daemon_.on_child_ready();
                recovering_ = false;
                daemon_.set_recovering(false);
                recovery_armed_ = false;
                recovery_delay_ms_ = 250;
                ready_timer_.stop();
                child_ready_timer_.stop();
                finish_lock_clients("OK\n");
                retire_ready();
                return;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return;
            }
            // The locker closed the ready pipe without becoming ready, or the
            // pipe failed. Drop the channel and let the child watcher reap it.
            retire_ready();
            note_child_gone();
        });
        start_recovery_watch();
    }

    SystemLogin1& login_;
    SessionDaemon daemon_;
    std::filesystem::path program_;
    std::filesystem::path config_file_;
    std::filesystem::path snapshot_;
    std::string pam_service_;
    Config current_config_;
    UniqueFd dirfd_;
    UniqueFd lock_fd_;
    UniqueFd listen_fd_;
    UniqueFd pidfd_;
    QSocketNotifier* notifier_ = nullptr;
    QSocketNotifier* ready_note_ = nullptr;
    UniqueFd ready_fd_;
    UniqueFd unlock_write_fd_;
    QTimer ready_timer_;
    QTimer lock_wait_timer_;
    QTimer child_ready_timer_;
    QTimer* poll_timer_ = nullptr;
    std::vector<int> pending_lock_clients_;
    pid_t child_pid_ = -1;
    bool already_ = false;
    bool recovering_ = false;
    bool recovery_armed_ = false;
    bool retiring_ = false;
    int recovery_delay_ms_ = 250;
    static constexpr int kLockReadyTimeoutMs = 5000;
};

} // namespace

int run_daemon(const Config& config, std::function<std::expected<Config, std::string>()> reload,
               std::filesystem::path lock_program, std::filesystem::path config_file, std::string pam_service)
{
    std::signal(SIGCHLD, SIG_DFL);
    SystemLogin1 login;
    DaemonLoop loop(config, login, std::move(reload), std::move(lock_program), std::move(config_file),
                    std::move(pam_service));
    if (!loop.listen()) {
        return loop.already() ? 0 : 4;
    }
    loop.adopt_existing();
    return QCoreApplication::instance()->exec();
}

} // namespace latch

#include "runtime.moc"
