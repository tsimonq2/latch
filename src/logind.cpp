#include "logind.hpp"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusUnixFileDescriptor>
#include <QDBusVariant>
#include <QVariant>

#include <fcntl.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>

namespace latch {
namespace {

constexpr int kDbusTimeoutMs = 1000;

QString path_from_display(QDBusArgument argument)
{
    argument.beginStructure();
    QString name;
    QDBusObjectPath path;
    argument >> name >> path;
    argument.endStructure();
    return path.path();
}

QString lookup_session_path(QDBusConnection& bus)
{
    if (!bus.isConnected()) {
        return {};
    }
    if (const char* id = std::getenv("XDG_SESSION_ID"); id != nullptr && id[0] != '\0') {
        QDBusMessage call = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
            QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("GetSession"));
        call << QString::fromLocal8Bit(id);
        const QDBusMessage reply = bus.call(call, QDBus::Block, kDbusTimeoutMs);
        if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
            const auto path = reply.arguments().at(0).value<QDBusObjectPath>().path();
            if (!path.isEmpty()) {
                return path;
            }
        }
    }
    {
        QDBusMessage call = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
            QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("GetSessionByPID"));
        call << static_cast<quint32>(getpid());
        const QDBusMessage reply = bus.call(call, QDBus::Block, kDbusTimeoutMs);
        if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
            const auto path = reply.arguments().at(0).value<QDBusObjectPath>().path();
            if (!path.isEmpty()) {
                return path;
            }
        }
    }
    {
        QDBusMessage call = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1/user/self"),
            QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
        call << QStringLiteral("org.freedesktop.login1.User") << QStringLiteral("Display");
        const QDBusMessage reply = bus.call(call, QDBus::Block, kDbusTimeoutMs);
        if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
            const auto outer = reply.arguments().at(0).value<QDBusVariant>();
            auto argument = outer.variant().value<QDBusArgument>();
            if (argument.currentType() == QDBusArgument::StructureType) {
                return path_from_display(argument);
            }
        }
    }
    return {};
}

} // namespace

struct SystemLogin1::Impl {
    int inhibitor = -1;
    QString cached_session;
    bool session_checked = false;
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
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
        QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("Inhibit"));
    call << QString::fromUtf8(what.data(), static_cast<qsizetype>(what.size())) << QStringLiteral("latch")
         << QStringLiteral("Lock before sleep or shutdown") << QStringLiteral("delay");
    const QDBusMessage reply = bus.call(call, QDBus::Block, kDbusTimeoutMs);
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
    if (impl_->session_checked) {
        return impl_->cached_session;
    }
    auto bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        return {};
    }
    impl_->cached_session = lookup_session_path(bus);
    impl_->session_checked = true;
    return impl_->cached_session;
}

void SystemLogin1::set_locked(bool locked)
{
    const QString path = session_path();
    if (path.isEmpty()) {
        return;
    }
    auto bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        return;
    }
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"), path, QStringLiteral("org.freedesktop.login1.Session"),
        QStringLiteral("SetLockedHint"));
    call << locked;
    // Non-blocking send so a slow system bus never stalls the Wayland lock loop.
    (void)bus.send(call);
}

void SystemLogin1::emit_unlock()
{
    const QString path = session_path();
    if (path.isEmpty()) {
        return;
    }
    auto bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        return;
    }
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"), path, QStringLiteral("org.freedesktop.login1.Session"),
        QStringLiteral("Unlock"));
    (void)bus.call(call, QDBus::Block, kDbusTimeoutMs);
}

} // namespace latch
