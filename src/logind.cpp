#include "logind.hpp"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusObjectPath>
#include <QDBusReply>
#include <QDBusUnixFileDescriptor>
#include <QDBusVariant>
#include <QVariant>

#include <fcntl.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>

namespace latch {
namespace {

QString path_from_display(const QDBusArgument& argument)
{
    argument.beginStructure();
    QString name;
    QDBusObjectPath path;
    argument >> name >> path;
    argument.endStructure();
    const QString value = path.path();
    if (value.isEmpty() || value == QLatin1String("/")) {
        return {};
    }
    return value;
}

} // namespace

struct SystemLogin1::Impl {
    int inhibitor = -1;
};

SystemLogin1::SystemLogin1()
    : impl_(std::make_unique<Impl>())
{
}

SystemLogin1::~SystemLogin1()
{
    release();
}

bool SystemLogin1::inhibit(std::string_view what)
{
    if (what.empty()) {
        return false;
    }
    if (impl_->inhibitor >= 0) {
        return true;
    }
    auto bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        return false;
    }
    QDBusInterface manager(QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
                           QStringLiteral("org.freedesktop.login1.Manager"), bus);
    const QString which = QString::fromUtf8(what.data(), static_cast<qsizetype>(what.size()));
    QDBusMessage reply = manager.call(QStringLiteral("Inhibit"), which, QStringLiteral("latch"),
                                      QStringLiteral("Lock before sleep or shutdown"), QStringLiteral("delay"));
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        return false;
    }
    const auto fd = reply.arguments().at(0).value<QDBusUnixFileDescriptor>();
    if (!fd.isValid()) {
        return false;
    }
    impl_->inhibitor = fcntl(fd.fileDescriptor(), F_DUPFD_CLOEXEC, 0);
    return impl_->inhibitor >= 0;
}

void SystemLogin1::release()
{
    if (impl_ && impl_->inhibitor >= 0) {
        close(impl_->inhibitor);
        impl_->inhibitor = -1;
    }
}

QString SystemLogin1::session_path() const
{
    auto bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        return {};
    }
    QDBusInterface manager(QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
                           QStringLiteral("org.freedesktop.login1.Manager"), bus);
    if (const char* id = std::getenv("XDG_SESSION_ID"); id != nullptr && id[0] != '\0') {
        QDBusReply<QDBusObjectPath> session = manager.call(QStringLiteral("GetSession"), QString::fromLocal8Bit(id));
        if (session.isValid() && !session.value().path().isEmpty()) {
            return session.value().path();
        }
    }
    QDBusReply<QDBusObjectPath> by_pid =
        manager.call(QStringLiteral("GetSessionByPID"), static_cast<uint32_t>(getpid()));
    if (by_pid.isValid() && !by_pid.value().path().isEmpty()) {
        return by_pid.value().path();
    }
    QDBusInterface user(QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1/user/self"),
                        QStringLiteral("org.freedesktop.DBus.Properties"), bus);
    QDBusReply<QDBusVariant> display =
        user.call(QStringLiteral("Get"), QStringLiteral("org.freedesktop.login1.User"), QStringLiteral("Display"));
    if (!display.isValid()) {
        return {};
    }
    auto argument = display.value().variant().value<QDBusArgument>();
    if (argument.currentType() != QDBusArgument::StructureType) {
        return {};
    }
    const QString resolved = path_from_display(argument);
    if (resolved.isEmpty() || resolved == QLatin1String("/")) {
        return {};
    }
    return resolved;
}

void SystemLogin1::set_locked(bool locked)
{
    const QString path = session_path();
    if (path.isEmpty()) {
        return;
    }
    auto bus = QDBusConnection::systemBus();
    QDBusInterface object(QStringLiteral("org.freedesktop.login1"), path,
                          QStringLiteral("org.freedesktop.login1.Session"), bus);
    object.call(QStringLiteral("SetLockedHint"), locked);
}

void SystemLogin1::emit_unlock()
{
    const QString path = session_path();
    if (path.isEmpty()) {
        return;
    }
    auto bus = QDBusConnection::systemBus();
    QDBusInterface object(QStringLiteral("org.freedesktop.login1"), path,
                          QStringLiteral("org.freedesktop.login1.Session"), bus);
    object.call(QStringLiteral("Unlock"));
}

} // namespace latch
