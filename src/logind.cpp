// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "logind.hpp"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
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
    const QString which = QString::fromUtf8(what.data(), static_cast<qsizetype>(what.size()));
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
        QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("Inhibit"));
    call << which << QStringLiteral("latch") << QStringLiteral("Lock before sleep or shutdown")
         << QStringLiteral("delay");
    QDBusMessage reply = bus.call(call, QDBus::Block, 1000);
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

bool SystemLogin1::locked_hint() const
{
    const QString path = session_path();
    if (path.isEmpty()) {
        return false;
    }
    auto bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        return false;
    }
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"), path, QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("Get"));
    call << QStringLiteral("org.freedesktop.login1.Session") << QStringLiteral("LockedHint");
    const QDBusMessage reply = bus.call(call, QDBus::Block, 1000);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        return false;
    }
    return reply.arguments().at(0).value<QDBusVariant>().variant().toBool();
}

QString SystemLogin1::session_path() const
{
    auto bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        return {};
    }
    if (const char* id = std::getenv("XDG_SESSION_ID"); id != nullptr && id[0] != '\0') {
        QDBusMessage call = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
            QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("GetSession"));
        call << QString::fromLocal8Bit(id);
        const QDBusMessage reply = bus.call(call, QDBus::Block, 1000);
        if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
            const QString path = reply.arguments().at(0).value<QDBusObjectPath>().path();
            if (!path.isEmpty() && path != QLatin1String("/")) {
                return path;
            }
        }
    }
    QDBusMessage by_pid_call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
        QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("GetSessionByPID"));
    by_pid_call << static_cast<uint32_t>(getpid());
    const QDBusMessage by_pid = bus.call(by_pid_call, QDBus::Block, 1000);
    if (by_pid.type() == QDBusMessage::ReplyMessage && !by_pid.arguments().isEmpty()) {
        const QString path = by_pid.arguments().at(0).value<QDBusObjectPath>().path();
        if (!path.isEmpty() && path != QLatin1String("/")) {
            return path;
        }
    }
    QDBusMessage display_call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1/user/self"),
        QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
    display_call << QStringLiteral("org.freedesktop.login1.User") << QStringLiteral("Display");
    const QDBusMessage display = bus.call(display_call, QDBus::Block, 1000);
    if (display.type() != QDBusMessage::ReplyMessage || display.arguments().isEmpty()) {
        return {};
    }
    auto argument = display.arguments().at(0).value<QDBusVariant>().variant().value<QDBusArgument>();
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
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"), path, QStringLiteral("org.freedesktop.login1.Session"),
        QStringLiteral("SetLockedHint"));
    call << locked;
    (void)bus.send(call);
}

void SystemLogin1::emit_unlock()
{
    const QString path = session_path();
    if (path.isEmpty()) {
        return;
    }
    auto bus = QDBusConnection::systemBus();
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"), path, QStringLiteral("org.freedesktop.login1.Session"),
        QStringLiteral("Unlock"));
    (void)bus.call(call, QDBus::Block, 1000);
}

} // namespace latch
