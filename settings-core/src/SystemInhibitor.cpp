#include "SystemInhibitor.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusUnixFileDescriptor>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcSystemInhibitor, "lerp.system.inhibitor", QtInfoMsg)

SystemInhibitor::SystemInhibitor(QObject *parent)
    : QObject(parent)
{
}

SystemInhibitor::~SystemInhibitor()
{
    drop();
}

QString SystemInhibitor::what() { return QStringLiteral("idle:sleep"); }
QString SystemInhibitor::who() { return QStringLiteral("Lerp"); }
QString SystemInhibitor::why() { return QStringLiteral("Keep Awake"); }

void SystemInhibitor::setActive(bool active)
{
    if (m_active == active)
        return;

    if (active) {
        if (!m_error.isEmpty()) {
            m_error.clear();
            emit errorChanged();
        }
        if (!acquire())
            return;
        m_active = true;
    } else {
        drop();
        m_active = false;
    }

    emit activeChanged();
}

namespace {

QDBusMessage requestInhibit(QDBusConnection &bus, const QString &whatLocks)
{
    QDBusMessage message = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
        QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("Inhibit"));
    message << whatLocks << SystemInhibitor::who() << SystemInhibitor::why() << QStringLiteral("block");
    return bus.call(message, QDBus::Block, 3000);
}

bool isAccessDeniedError(const QDBusMessage &reply)
{
    const QString name = reply.errorName();
    return name == QLatin1String("org.freedesktop.DBus.Error.AccessDenied")
        || name == QLatin1String("org.freedesktop.DBus.Error.InteractiveAuthorizationRequired");
}

} // namespace

bool SystemInhibitor::acquire()
{
    drop();

    QDBusConnection bus = qEnvironmentVariable("LERP_LOGIND_BUS") == QLatin1String("session")
        ? QDBusConnection::sessionBus()
        : QDBusConnection::systemBus();

    QString heldLocks = what();
    QDBusMessage reply = requestInhibit(bus, heldLocks);
    // Sleep block requires an active local seat in polkit; fall back to idle if denied.
    if (reply.type() != QDBusMessage::ReplyMessage && isAccessDeniedError(reply)) {
        heldLocks = QStringLiteral("idle");
        reply = requestInhibit(bus, heldLocks);
    }

    if (reply.type() != QDBusMessage::ReplyMessage) {
        fail(reply.errorMessage().isEmpty() ? reply.errorName() : reply.errorMessage());
        return false;
    }

    const QVariant value = reply.arguments().value(0);
    if (!value.canConvert<QDBusUnixFileDescriptor>()) {
        fail(QStringLiteral("logind returned no inhibitor file descriptor"));
        return false;
    }
    m_fd = value.value<QDBusUnixFileDescriptor>();
    if (!m_fd.isValid()) {
        fail(QStringLiteral("logind returned an invalid inhibitor file descriptor"));
        return false;
    }
    qCInfo(lcSystemInhibitor) << "holding logind inhibitor" << heldLocks;
    return true;
}

void SystemInhibitor::drop()
{
    if (m_fd.isValid())
        qCInfo(lcSystemInhibitor) << "releasing logind inhibitor";
    m_fd = QDBusUnixFileDescriptor();
}

void SystemInhibitor::fail(const QString &message)
{
    qCInfo(lcSystemInhibitor) << "logind inhibitor failed:" << message;
    drop();
    const bool wasActive = m_active;
    m_active = false;
    if (m_error != message) {
        m_error = message;
        emit errorChanged();
    }
    if (wasActive)
        emit activeChanged();
}
