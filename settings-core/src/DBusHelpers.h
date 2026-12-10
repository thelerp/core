#pragma once

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusVariant>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>

#include <atomic>
#include <functional>
#include <optional>

namespace LerpDBus {

inline bool hasControlChars(const QString &s)
{
    for (const QChar ch : s) {
        const char16_t u = ch.unicode();
        if (u < 0x20 || u == 0x7f)
            return true;
    }
    return false;
}

inline bool isAuthCancelled(const QDBusError &err)
{
    const QString name = err.name();
    if (name == QLatin1String("org.freedesktop.DBus.Error.AccessDenied")
        || name == QLatin1String("org.freedesktop.DBus.Error.InteractiveAuthorizationRequired")
        || name == QLatin1String("org.freedesktop.DBus.Error.AuthFailed")
        || name == QLatin1String("org.freedesktop.Accounts.Error.PermissionDenied")
        || name == QLatin1String("org.freedesktop.NetworkManager.PermissionDenied")
        || name == QLatin1String("org.freedesktop.systemd1.AuthFailed")
        || name.endsWith(QLatin1String(".AccessDenied"))
        || name.endsWith(QLatin1String(".InteractiveAuthorizationRequired"))
        || name.endsWith(QLatin1String(".PermissionDenied"))
        || name.endsWith(QLatin1String(".AuthFailed"))) {
        return true;
    }
    const QString msg = err.message();
    return msg.contains(QLatin1String("not authorized"), Qt::CaseInsensitive)
        || msg.contains(QLatin1String("interactive authentication required"), Qt::CaseInsensitive);
}

inline QString formatError(const QDBusError &err, const QString &fallback = {})
{
    if (isAuthCancelled(err))
        return QStringLiteral("Authentication was cancelled.");
    const QString msg = err.message().trimmed();
    if (!msg.isEmpty())
        return msg;
    const QString name = err.name().trimmed();
    if (!name.isEmpty())
        return name;
    return fallback;
}

inline QString formatPkexecError(int exitCode, const QString &stderrText, const QString &fallback)
{
    const QString detail = stderrText.simplified();
    if (exitCode == 126
        || detail.contains(QLatin1String("dismissed"), Qt::CaseInsensitive)
        || detail.contains(QLatin1String("not authorized"), Qt::CaseInsensitive)) {
        return QStringLiteral("Authentication was cancelled.");
    }
    return detail.isEmpty() ? fallback : detail;
}

inline QVariant unwrapVariant(const QVariant &value)
{
    QVariant inner = value;
    for (int i = 0; i < 3 && inner.userType() == qMetaTypeId<QDBusVariant>(); ++i)
        inner = inner.value<QDBusVariant>().variant();
    return inner;
}

inline QVariantMap unpackVariantMap(const QVariant &raw)
{
    QVariantMap out;
    const QVariant arg = unwrapVariant(raw);
    if (arg.canConvert<QDBusArgument>()) {
        const QDBusArgument dbusArg = arg.value<QDBusArgument>();
        if (dbusArg.currentType() == QDBusArgument::MapType)
            dbusArg >> out;
    } else if (arg.canConvert<QVariantMap>()) {
        out = arg.toMap();
    }
    for (auto it = out.begin(); it != out.end(); ++it)
        it.value() = unwrapVariant(it.value());
    return out;
}

inline QStringList variantToStringList(const QVariant &raw)
{
    const QVariant unwrapped = unwrapVariant(raw);
    if (unwrapped.typeId() == QMetaType::QStringList)
        return unwrapped.toStringList();
    if (unwrapped.canConvert<QDBusArgument>()) {
        QStringList list;
        const QDBusArgument arg = unwrapped.value<QDBusArgument>();
        if (arg.currentType() == QDBusArgument::ArrayType) {
            arg.beginArray();
            while (!arg.atEnd()) {
                QString item;
                arg >> item;
                list.append(item);
            }
            arg.endArray();
            return list;
        }
    }
    return unwrapped.toStringList();
}

inline std::optional<QVariant> getProperty(const QDBusConnection &bus,
                                           const QString &service,
                                           const QString &path,
                                           const QString &interface,
                                           const QString &property,
                                           int timeoutMs = 1500)
{
    if (!bus.isConnected())
        return std::nullopt;
    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, path, QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
    msg << interface << property;
    const QDBusMessage reply = bus.call(msg, QDBus::Block, timeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty())
        return std::nullopt;
    return unwrapVariant(reply.arguments().constFirst());
}

inline std::optional<QVariantMap> getAllProperties(const QDBusConnection &bus,
                                                   const QString &service,
                                                   const QString &path,
                                                   const QString &interface,
                                                   int timeoutMs = 1500)
{
    if (!bus.isConnected())
        return std::nullopt;
    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, path, QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("GetAll"));
    msg << interface;
    const QDBusMessage reply = bus.call(msg, QDBus::Block, timeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty())
        return std::nullopt;
    return unpackVariantMap(reply.arguments().constFirst());
}

inline bool isServiceKnown(const QDBusConnection &bus,
                           const QString &serviceName,
                           int timeoutMs = 1000)
{
    if (!bus.isConnected() || serviceName.isEmpty())
        return false;
    QDBusMessage owned = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("NameHasOwner"));
    owned << serviceName;
    const QDBusMessage ownedReply = bus.call(owned, QDBus::Block, timeoutMs);
    if (ownedReply.type() == QDBusMessage::ReplyMessage
        && !ownedReply.arguments().isEmpty()
        && ownedReply.arguments().constFirst().toBool()) {
        return true;
    }

    QDBusMessage act = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("ListActivatableNames"));
    const QDBusMessage actReply = bus.call(act, QDBus::Block, timeoutMs);
    if (actReply.type() != QDBusMessage::ReplyMessage || actReply.arguments().isEmpty())
        return false;
    return variantToStringList(actReply.arguments().constFirst()).contains(serviceName);
}

inline bool isServiceUnavailable(const QDBusError &err)
{
    const QString name = err.name();
    return name == QLatin1String("org.freedesktop.DBus.Error.ServiceUnknown")
        || name == QLatin1String("org.freedesktop.DBus.Error.NameHasNoOwner")
        || name == QLatin1String("org.freedesktop.DBus.Error.ServiceNotFound")
        || name == QLatin1String("org.freedesktop.DBus.Error.Spawn.ServiceNotFound")
        || name == QLatin1String("org.freedesktop.DBus.Error.UnknownObject")
        || name == QLatin1String("org.freedesktop.DBus.Error.UnknownInterface");
}

// Per-worker private D-Bus connection so QThreadPool tasks never share the
// GUI thread's QDBusConnection::systemBus() / sessionBus() handles.
class ScopedConnection
{
public:
    ScopedConnection(QDBusConnection::BusType type, const char *prefix)
        : m_name(QStringLiteral("%1-%2")
                     .arg(QLatin1String(prefix))
                     .arg(nextId()))
        , m_conn(QDBusConnection::connectToBus(type, m_name))
    {
    }

    ~ScopedConnection()
    {
        m_conn.reset();
        QDBusConnection::disconnectFromBus(m_name);
    }

    ScopedConnection(const ScopedConnection &) = delete;
    ScopedConnection &operator=(const ScopedConnection &) = delete;

    const QDBusConnection &connection() const { return *m_conn; }

private:
    static quint64 nextId()
    {
        static std::atomic<quint64> counter{1};
        return counter.fetch_add(1, std::memory_order_relaxed);
    }

    QString m_name;
    std::optional<QDBusConnection> m_conn;
};

// Asynchronous D-Bus call with interactive Polkit authorization enabled.
inline void callAsyncInteractive(
    QObject *context,
    const QDBusConnection &bus,
    const QString &service,
    const QString &path,
    const QString &interface,
    const QString &method,
    const QVariantList &args,
    const std::function<void(const QDBusMessage &reply)> &onSuccess,
    const std::function<void(const QDBusError &err)> &onError,
    int timeoutMs = 120000)
{
    if (!bus.isConnected()) {
        if (onError)
            onError(QDBusError(QDBusError::Disconnected, QStringLiteral("D-Bus is not connected.")));
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(service, path, interface, method);
    msg.setInteractiveAuthorizationAllowed(true);
    if (!args.isEmpty())
        msg.setArguments(args);

    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg, timeoutMs), context);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, context,
                     [onSuccess, onError](QDBusPendingCallWatcher *w) {
                         const QDBusMessage reply = w->reply();
                         w->deleteLater();
                         if (reply.type() == QDBusMessage::ErrorMessage) {
                             if (onError)
                                 onError(QDBusError(reply));
                             return;
                         }
                         if (onSuccess)
                             onSuccess(reply);
                     });
}

// Asynchronous desktop notification over org.freedesktop.Notifications.Notify.
inline void sendDesktopNotification(const QString &summary,
                                    const QString &body,
                                    int timeoutMs = 2000)
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;

    QDBusMessage msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.Notifications"),
        QStringLiteral("/org/freedesktop/Notifications"),
        QStringLiteral("org.freedesktop.Notifications"),
        QStringLiteral("Notify"));
    msg << QStringLiteral("Lerp")
        << static_cast<quint32>(0U)
        << QString()
        << summary
        << body
        << QStringList()
        << QVariantMap()
        << static_cast<qint32>(-1);
    bus.asyncCall(msg, timeoutMs);
}

} // namespace LerpDBus
