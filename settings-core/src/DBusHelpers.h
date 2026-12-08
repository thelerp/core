#pragma once

#include <QDBusArgument>
#include <QDBusError>
#include <QDBusVariant>
#include <QString>
#include <QVariant>
#include <QVariantMap>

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

} // namespace LerpDBus
