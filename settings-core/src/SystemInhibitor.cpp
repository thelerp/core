#include "SystemInhibitor.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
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
    if (m_desiredActive == active)
        return;

    m_desiredActive = active;
    if (active) {
        if (!m_error.isEmpty()) {
            m_error.clear();
            emit errorChanged();
        }
        acquire();
    } else {
        ++m_requestId;
        drop();
        if (m_active) {
            m_active = false;
            emit activeChanged();
        }
    }
}

namespace {

bool isAccessDeniedError(const QDBusMessage &reply)
{
    const QString name = reply.errorName();
    return name == QLatin1String("org.freedesktop.DBus.Error.AccessDenied")
        || name == QLatin1String("org.freedesktop.DBus.Error.InteractiveAuthorizationRequired");
}

} // namespace

void SystemInhibitor::acquire()
{
    drop();
    const quint64 requestId = ++m_requestId;
    sendInhibit(what(), requestId, true);
}

void SystemInhibitor::sendInhibit(const QString &whatLocks, quint64 requestId, bool allowFallback)
{
    QDBusConnection bus = qEnvironmentVariable("LERP_LOGIND_BUS") == QLatin1String("session")
        ? QDBusConnection::sessionBus()
        : QDBusConnection::systemBus();

    QDBusMessage message = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
        QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("Inhibit"));
    message << whatLocks << who() << why() << QStringLiteral("block");

    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(message, 3000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, whatLocks, requestId, allowFallback](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                if (requestId != m_requestId || !m_desiredActive)
                    return;

                const QDBusMessage reply = w->reply();
                // Sleep block requires an active local seat in polkit; fall back to idle if denied.
                if (reply.type() != QDBusMessage::ReplyMessage) {
                    if (allowFallback && isAccessDeniedError(reply)) {
                        sendInhibit(QStringLiteral("idle"), requestId, false);
                        return;
                    }
                    fail(reply.errorMessage().isEmpty() ? reply.errorName() : reply.errorMessage());
                    return;
                }

                const QVariant value = reply.arguments().value(0);
                if (!value.canConvert<QDBusUnixFileDescriptor>()) {
                    fail(QStringLiteral("logind returned no inhibitor file descriptor"));
                    return;
                }
                QDBusUnixFileDescriptor fd = value.value<QDBusUnixFileDescriptor>();
                if (!fd.isValid()) {
                    fail(QStringLiteral("logind returned an invalid inhibitor file descriptor"));
                    return;
                }
                m_fd = fd;
                qCInfo(lcSystemInhibitor) << "holding logind inhibitor" << whatLocks;
                if (!m_active) {
                    m_active = true;
                    emit activeChanged();
                }
            });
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
    m_desiredActive = false;
    const bool wasActive = m_active;
    m_active = false;
    if (m_error != message) {
        m_error = message;
        emit errorChanged();
    }
    if (wasActive)
        emit activeChanged();
}
