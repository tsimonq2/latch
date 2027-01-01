// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "runtime.hpp"

#include "config.hpp"
#include "daemon.hpp"
#include "locker_record.hpp"
#include "logind.hpp"
#include "spawn_path.hpp"
#include "unique_fd.hpp"

#include <QDBusConnection>
#include <QCoreApplication>
#include <QFileSystemWatcher>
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
#include <utility>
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
                if (auto saved = save_snapshot(*next); !saved) {
                    return std::unexpected(saved.error());
                }
                current_config_ = *next;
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
        recovery_retry_timer_.setSingleShot(true);
        recovery_retry_timer_.setTimerType(Qt::PreciseTimer);
        connect(&recovery_retry_timer_, &QTimer::timeout, this, [this] { retry_recovery(); });
        connect(&record_watch_, &QFileSystemWatcher::directoryChanged, this, [this] { note_record_change(); });
    }

    bool listen()
    {
        const auto dir = runtime_dir();
        if (dir.empty() || !prepare_directory(dir, dirfd_)) {
            return false;
        }
        // Without inotify the record is still checked on every request.
        (void)record_watch_.addPath(QString::fromStdString(dir.string()));
        const auto lock_path = dir / "daemon.lock";
        lock_fd_.reset(open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600));
        if (!lock_fd_ || flock(lock_fd_.get(), LOCK_EX | LOCK_NB) != 0) {
            already_ = static_cast<bool>(lock_fd_);
            return false;
        }
        if (auto saved = save_snapshot(current_config_); !saved) {
            // Locking matters more than the looks. Keep the PAM settings.
            std::cerr << "latch: " << saved.error() << "; the lock screen uses compiled defaults\n";
            Config plain;
            plain.auth = current_config_.auth;
            if (auto fallback = save_snapshot(plain); !fallback) {
                std::cerr << "latch: " << fallback.error() << "\n";
                return false;
            }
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
        if (adopt_recorded()) {
            return;
        }
        auto record = read_locker_record();
        if (record && record->display != locker_display()) {
            record.reset();
        }
        if (record || login_.locked_hint()) {
            // The previous locker died before this daemon started, or logind
            // still believes the session is locked. Recover it instead of
            // reporting unlocked.
            recovering_ = true;
            daemon_.set_recovering(true);
            locked_since_epoch_ = record ? record->locked_at : 0;
            if (record && !record->covered && record_is_live(*record)) {
                // The previous daemon stopped while this locker was starting.
                // Give it the usual time to cover the screen.
                adopted_ = true;
                adopted_start_ = record->start;
                watch_child(record->pid);
            }
            daemon_.on_lock_request();
            start_recovery_watch();
            note_record_change();
        }
    }

public slots:
    void prepare_sleep(bool sleeping) { prepare(sleeping, true); }
    void prepare_shutdown(bool shutting_down) { prepare(shutting_down, false); }
    void session_lock()
    {
        note_record_change();
        unlock_when_ready_ = false;
        daemon_.on_lock_request();
    }
    void session_unlock() { daemon_.on_unlock_signal(); }

private:
    // Watches a live locker that this daemon did not start.
    bool adopt_recorded()
    {
        const auto record = read_locker_record();
        if (!record || !record->covered || record->display != locker_display() || !record_is_live(*record)) {
            return false;
        }
        adopted_ = true;
        adopted_start_ = record->start;
        locked_since_epoch_ = record->locked_at;
        recovering_ = false;
        recovery_armed_ = false;
        recovery_delay_ms_ = 250;
        recovery_retry_timer_.stop();
        child_ready_timer_.stop();
        const long long now = epoch_seconds();
        const long long age = record->locked_at > 0 && now > record->locked_at ? now - record->locked_at : 0;
        daemon_.on_child_adopted(std::chrono::seconds(age));
        watch_child(record->pid);
        record_seen_ = true;
        return true;
    }

    bool child_alive()
    {
        if (child_pid_ <= 0) {
            return false;
        }
        if (adopted_) {
            if (same_process(child_pid_, adopted_start_)) {
                return true;
            }
            note_adopted_gone();
            return child_pid_ > 0;
        }
        int status = 0;
        pid_t got = 0;
        do {
            got = waitpid(child_pid_, &status, WNOHANG);
        } while (got < 0 && errno == EINTR);
        if (got == child_pid_) {
            note_child_status(status);
            return child_pid_ > 0;
        }
        if (got < 0 && errno == ECHILD) {
            note_child_lost();
            return child_pid_ > 0;
        }
        return kill(child_pid_, 0) == 0;
    }

    void prepare(bool starting, bool sleep)
    {
        note_record_change();
        const bool alive = child_alive();
        if (starting) {
            unlock_when_ready_ = false;
        }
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
        note_record_change();
        const auto reply = daemon_.on_line(line);
        send_reply(client, reply);
        close(client);
    }

    void handle_lock(int client)
    {
        // Checking the child can reap a crash and start a replacement, so look
        // at the coverage only afterwards.
        note_record_change();
        const bool alive = child_alive();
        if (alive && daemon_.covered()) {
            send_reply(client, "OK\n");
            close(client);
            return;
        }
        pending_lock_clients_.push_back(client);
        unlock_when_ready_ = false;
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

    void note_adopted_gone()
    {
        // This daemon is not the adopted locker's parent, so waitpid returns
        // ECHILD. A clean unlock removes the runtime record before exit; if
        // the record is still there, the locker died and we must recover.
        adopted_ = false;
        adopted_start_ = 0;
        note_child_status(locker_record_absent() ? 0 : SIGKILL);
    }

    void note_child_gone()
    {
        if (child_pid_ <= 0) {
            return;
        }
        if (adopted_) {
            if (!same_process(child_pid_, adopted_start_)) {
                note_adopted_gone();
            }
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

    void note_ready()
    {
        daemon_.on_child_ready();
        const auto record = read_locker_record();
        if (record && record->covered && record->pid == child_pid_) {
            locked_since_epoch_ = record->locked_at;
            record_seen_ = true;
        } else {
            if (locked_since_epoch_ <= 0) {
                locked_since_epoch_ = epoch_seconds();
            }
            record_seen_ = child_pid_ > 0 && write_locker_record(child_pid_, locked_since_epoch_);
        }
        recovering_ = false;
        daemon_.set_recovering(false);
        recovery_armed_ = false;
        recovery_delay_ms_ = 250;
        ready_timer_.stop();
        child_ready_timer_.stop();
        finish_lock_clients("OK\n");
        if (unlock_when_ready_) {
            signal_child_unlock();
        }
    }

    bool take_ready_byte()
    {
        if (!ready_fd_) {
            return false;
        }
        char byte = 0;
        const ssize_t n = read(ready_fd_.get(), &byte, 1);
        if (n == 1 && byte == '\n') {
            note_ready();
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
        note_record_change();
        if (!recovering_ || child_pid_ > 0 || !daemon_.locked()) {
            return;
        }
        if (!recovery_armed_) {
            if (!daemon_.on_child_crashed()) {
                schedule_recovery_retry(kBudgetRetryMs);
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
        // One retry chain. A lock request that fails again while a retry is
        // already waiting must not start a second one.
        if (!recovery_retry_timer_.isActive()) {
            recovery_retry_timer_.start(delay_ms);
        }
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
                schedule_recovery_retry(kBudgetRetryMs);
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
        note_record_change();
        if (daemon_.covered() || child_pid_ <= 0) {
            return;
        }
        const pid_t dying = child_pid_;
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

    void note_record_change()
    {
        note_coverage_gone();
        note_other_locker();
    }

    // The fallback of a lock request that timed out is a direct lock. While
    // that one covers the screen, watch it instead of trying again, so that its
    // unlock is not followed by another lock.
    void note_other_locker()
    {
        if (!recovering_ || daemon_.covered()) {
            return;
        }
        const auto record = read_locker_record();
        if (!record || !record->covered || record->display != locker_display() || !record_is_live(*record)) {
            return;
        }
        if (record->pid == child_pid_ && !adopted_) {
            // Its ready byte follows.
            return;
        }
        if (child_pid_ > 0 && record->pid != child_pid_) {
            // The compositor grants one lock, so this child does not have it.
            superseded_ = true;
            kill(child_pid_, SIGTERM);
            return;
        }
        if (adopt_recorded()) {
            finish_lock_clients("OK\n");
        }
    }

    // A locker removes its record once the compositor has released the lock. It
    // can stay alive long after that, until a PAM check returns, so the end of
    // the process is too late to end the coverage. Let it finish on its own: a
    // signal could kill a locker that still holds the screen if something else
    // removed the record.
    void note_coverage_gone()
    {
        if (!record_seen_ || !daemon_.covered() || child_pid_ <= 0 || !locker_record_absent()) {
            return;
        }
        record_seen_ = false;
        if (!adopted_) {
            leaving_.push_back(child_pid_);
        }
        adopted_ = false;
        adopted_start_ = 0;
        child_pid_ = -1;
        retire_child_watch();
        retire_ready();
        unlock_write_fd_.reset();
        recovery_delay_ms_ = 250;
        locked_since_epoch_ = 0;
        daemon_.on_child_exited();
        reap_leaving();
    }

    void reap_leaving()
    {
        std::erase_if(leaving_, [](pid_t pid) { return waitpid(pid, nullptr, WNOHANG) != 0; });
        if (!leaving_.empty()) {
            QTimer::singleShot(1000, this, [this] { reap_leaving(); });
        }
    }

    void retire_child_watch()
    {
        if (child_note_ != nullptr) {
            child_note_->setEnabled(false);
            child_note_->deleteLater();
            child_note_ = nullptr;
        }
        pidfd_.reset();
        stop_poll_timer();
    }

    void note_child_status(int status)
    {
        (void)take_ready_byte();
        retire_ready();
        record_seen_ = false;
        const bool superseded = std::exchange(superseded_, false);
        const bool was_covered = daemon_.covered();
        const bool unlocked = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        const pid_t child = child_pid_;
        child_pid_ = -1;
        retire_child_watch();
        if (!daemon_.release_pending()) {
            ready_timer_.stop();
        }
        child_ready_timer_.stop();
        if (unlocked && was_covered && !recovering_) {
            recovering_ = false;
            recovery_armed_ = false;
            recovery_delay_ms_ = 250;
            locked_since_epoch_ = 0;
            clear_locker_record(child);
            daemon_.on_child_exited();
            return;
        }
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if ((code == 1 || superseded) && !was_covered && adopt_recorded()) {
            // Another latch already covers the screen, for example a direct
            // lock. Watch that one instead of competing with it.
            finish_lock_clients("OK\n");
            return;
        }
        // A locker that was killed or lost the display may have taken the
        // compositor lock before it died. The other codes prove it did not.
        const bool may_hold_lock = code == -1 || code == 2;
        if (was_covered || recovering_ || may_hold_lock) {
            recovering_ = true;
            daemon_.set_recovering(true);
            if (daemon_.on_child_crashed()) {
                recovery_armed_ = false;
                daemon_.on_lock_request();
                start_recovery_watch();
            } else {
                recovery_armed_ = false;
                schedule_recovery_retry(kBudgetRetryMs);
            }
            return;
        }
        clear_locker_record(child);
        if (daemon_.release_pending()) {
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
        daemon_.on_child_exited();
        finish_lock_clients("ERR lock failed\n");
    }

    void watch_child(pid_t pid)
    {
        retire_child_watch();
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
        child_note_ = new QSocketNotifier(pidfd_.get(), QSocketNotifier::Read, this);
        connect(child_note_, &QSocketNotifier::activated, this, [this] { note_child_gone(); });
    }

    std::expected<void, std::string> save_snapshot(const Config& config)
    {
        const auto dir = runtime_dir();
        if (dir.empty()) {
            return std::unexpected("XDG_RUNTIME_DIR is not an absolute path");
        }
        snapshot_ = dir / "validated.yaml";
        return write_config_snapshot(config, snapshot_);
    }

    void signal_child_unlock()
    {
        if (!daemon_.covered()) {
            // Only a locker that holds the session can unlock it. Ask the
            // next one that covers the screen.
            unlock_when_ready_ = true;
            return;
        }
        unlock_when_ready_ = false;
        if (!unlock_write_fd_) {
            std::cerr << "latch: this locker cannot take an unlock signal; use the password\n";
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
            program = executable_file(std::move(program));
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
        std::vector<std::string> args = {program, "lock", "--ready-fd", "3", "--unlock-fd", "4", "--require-lock"};
        if (!snapshot_.empty()) {
            args.insert(args.end(), {"--config", snapshot_.string()});
        }
        if (!pam_service_.empty()) {
            args.insert(args.end(), {"--pam-service", pam_service_});
        }
        std::vector<char*> argv;
        for (auto& arg : args) {
            argv.push_back(arg.data());
        }
        argv.push_back(nullptr);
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
            // Move both ends clear of 3 and 4 first, so neither dup2 can close
            // a descriptor that is still needed. Everything else is CLOEXEC.
            const int ready_end = fcntl(pipe_fd[1], F_DUPFD_CLOEXEC, 10);
            const int unlock_end = fcntl(unlock_pipe[0], F_DUPFD_CLOEXEC, 10);
            if (ready_end < 0 || unlock_end < 0 || dup2(ready_end, 3) < 0 || dup2(unlock_end, 4) < 0) {
                _exit(127);
            }
            const int flags = fcntl(3, F_GETFL, 0);
            if (flags >= 0) {
                (void)fcntl(3, F_SETFL, flags & ~O_NONBLOCK);
            }
            execv(argv[0], argv.data());
            _exit(127);
        }
        close(unlock_pipe[0]);
        unlock_write_fd_.reset(unlock_pipe[1]);
        close(pipe_fd[1]);
        std::cerr << "latch: spawn locker\n";
        watch_child(pid);
        (void)write_locker_record(pid, locked_since_epoch_, false);
        ready_fd_.reset(pipe_fd[0]);
        ready_note_ = new QSocketNotifier(ready_fd_.get(), QSocketNotifier::Read, this);
        connect(ready_note_, &QSocketNotifier::activated, this, [this] {
            if (!ready_fd_) {
                return;
            }
            char byte = 0;
            const ssize_t n = read(ready_fd_.get(), &byte, 1);
            if (n == 1 && byte == '\n') {
                note_ready();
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
    QSocketNotifier* child_note_ = nullptr;
    QFileSystemWatcher record_watch_;
    UniqueFd ready_fd_;
    UniqueFd unlock_write_fd_;
    QTimer ready_timer_;
    QTimer lock_wait_timer_;
    QTimer child_ready_timer_;
    QTimer recovery_retry_timer_;
    QTimer* poll_timer_ = nullptr;
    std::vector<int> pending_lock_clients_;
    // Lockers that released the screen and have not exited yet.
    std::vector<pid_t> leaving_;
    pid_t child_pid_ = -1;
    bool already_ = false;
    bool recovering_ = false;
    bool recovery_armed_ = false;
    bool adopted_ = false;
    bool record_seen_ = false;
    bool superseded_ = false;
    unsigned long long adopted_start_ = 0;
    long long locked_since_epoch_ = 0;
    bool unlock_when_ready_ = false;
    int recovery_delay_ms_ = 250;
    static constexpr int kLockReadyTimeoutMs = 5000;
    // Longer than the 10 second crash window. A retry inside that window is
    // refused and would leave the user without an unlock screen for another
    // full wait.
    static constexpr int kBudgetRetryMs = 10250;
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
