#include "logind.hpp"

#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusObjectPath>
#include <QDBusReply>
#include <QDBusUnixFileDescriptor>

#include <cstdint>
#include <unistd.h>

namespace latch {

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

bool SystemLogin1::inhibit()
{
    if (impl_->inhibitor >= 0) {
        return true;
    }
    auto bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        return false;
    }
    QDBusInterface manager(QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
                           QStringLiteral("org.freedesktop.login1.Manager"), bus);
    QDBusMessage reply = manager.call(QStringLiteral("Inhibit"), QStringLiteral("sleep:shutdown"),
                                      QStringLiteral("latch"), QStringLiteral("Lock before sleep or shutdown"),
                                      QStringLiteral("delay"));
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        return false;
    }
    const auto fd = reply.arguments().at(0).value<QDBusUnixFileDescriptor>();
    if (!fd.isValid()) {
        return false;
    }
    impl_->inhibitor = dup(fd.fileDescriptor());
    return impl_->inhibitor >= 0;
}

void SystemLogin1::release()
{
    if (impl_ && impl_->inhibitor >= 0) {
        close(impl_->inhibitor);
        impl_->inhibitor = -1;
    }
}

void SystemLogin1::set_locked(bool locked)
{
    auto bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        return;
    }
    QDBusInterface manager(QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
                           QStringLiteral("org.freedesktop.login1.Manager"), bus);
    QDBusReply<QDBusObjectPath> session = manager.call(QStringLiteral("GetSessionByPID"), static_cast<uint32_t>(getpid()));
    if (!session.isValid()) {
        return;
    }
    QDBusInterface object(QStringLiteral("org.freedesktop.login1"), session.value().path(),
                          QStringLiteral("org.freedesktop.login1.Session"), bus);
    object.call(QStringLiteral("SetLockedHint"), locked);
}

} // namespace latch
