#include "NetworkBridge.h"
#include "DBusHelpers.h"

#include <QByteArray>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusVariant>
#include <QFile>
#include <QHash>
#include <QHostAddress>
#include <QHostInfo>
#include <QList>
#include <QLoggingCategory>
#include <QMap>
#include <QSet>
#include <QTimer>
#include <QUrl>
#include <QUuid>

#include <algorithm>
#include <arpa/inet.h>
#include <cmath>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>

Q_LOGGING_CATEGORY(lcNetworkBridge, "lerp.system.networkbridge", QtInfoMsg)

struct NMIPv6Address
{
    QByteArray address;
    quint32 prefix = 0;
    QByteArray gateway;
};

struct NMIPv6Route
{
    QByteArray dest;
    quint32 prefix = 0;
    QByteArray nextHop;
    quint32 metric = 0;
};

Q_DECLARE_METATYPE(NMIPv6Address)
Q_DECLARE_METATYPE(NMIPv6Route)

QDBusArgument &operator<<(QDBusArgument &arg, const NMIPv6Address &a)
{
    arg.beginStructure();
    arg << a.address << a.prefix << a.gateway;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, NMIPv6Address &a)
{
    arg.beginStructure();
    arg >> a.address >> a.prefix >> a.gateway;
    arg.endStructure();
    return arg;
}

QDBusArgument &operator<<(QDBusArgument &arg, const NMIPv6Route &r)
{
    arg.beginStructure();
    arg << r.dest << r.prefix << r.nextHop << r.metric;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, NMIPv6Route &r)
{
    arg.beginStructure();
    arg >> r.dest >> r.prefix >> r.nextHop >> r.metric;
    arg.endStructure();
    return arg;
}

using NMSettingsMap = QMap<QString, QVariantMap>;
using NMManagedObjectsMap = QMap<QDBusObjectPath, NMSettingsMap>;
using NMStringMap = QMap<QString, QString>;
using NMVariantMapList = QList<QVariantMap>;
using NMUIntList = QList<quint32>;
using NMUIntListList = QList<QList<quint32>>;
using NMByteArrayList = QList<QByteArray>;
using NMObjectPathList = QList<QDBusObjectPath>;
using NMIPv6AddressList = QList<NMIPv6Address>;
using NMIPv6RouteList = QList<NMIPv6Route>;

namespace {

constexpr int kQueryTimeoutMs = 1500;
constexpr int kMutateTimeoutMs = 5000;
constexpr int kInteractiveTimeoutMs = 120000;

constexpr auto kUnsupportedSettingsError =
    "Connection contains unsupported settings that cannot be safely updated.";

constexpr auto kDBusService = "org.freedesktop.DBus";
constexpr auto kDBusPath = "/org/freedesktop/DBus";
constexpr auto kDBusInterface = "org.freedesktop.DBus";
constexpr auto kPropsInterface = "org.freedesktop.DBus.Properties";
constexpr auto kObjectManagerInterface = "org.freedesktop.DBus.ObjectManager";

constexpr auto kNmPath = "/org/freedesktop/NetworkManager";
constexpr auto kNmInterface = "org.freedesktop.NetworkManager";
constexpr auto kNmSettingsPath = "/org/freedesktop/NetworkManager/Settings";
constexpr auto kNmSettingsInterface = "org.freedesktop.NetworkManager.Settings";
constexpr auto kNmConnectionInterface = "org.freedesktop.NetworkManager.Settings.Connection";
constexpr auto kNmDeviceInterface = "org.freedesktop.NetworkManager.Device";
constexpr auto kNmWirelessInterface = "org.freedesktop.NetworkManager.Device.Wireless";
constexpr auto kNmAccessPointInterface = "org.freedesktop.NetworkManager.AccessPoint";
constexpr auto kNmActiveConInterface = "org.freedesktop.NetworkManager.Connection.Active";
constexpr auto kNmIp4ConfigInterface = "org.freedesktop.NetworkManager.IP4Config";
constexpr auto kNmIp6ConfigInterface = "org.freedesktop.NetworkManager.IP6Config";

constexpr auto kBluezDeviceInterface = "org.bluez.Device1";
constexpr auto kBluezBatteryInterface = "org.bluez.Battery1";

constexpr quint32 kNmDeviceTypeWifi = 2;
constexpr quint32 kNmActiveStateActivating = 1;
constexpr quint32 kNmActiveStateActivated = 2;
constexpr quint32 kNmActiveStateDeactivating = 3;

constexpr quint32 kNmApFlagsPrivacy = 0x00000001u;
constexpr quint32 kNmApSecKeyMgmtPsk = 0x00000100u;
constexpr quint32 kNmApSecKeyMgmt8021x = 0x00000200u;
constexpr quint32 kNmApSecKeyMgmtSae = 0x00000400u;
constexpr quint32 kNmApSecKeyMgmtOwe = 0x00000800u;
constexpr quint32 kNmApSecKeyMgmtOweTm = 0x00001000u;
constexpr quint32 kNmApSecKeyMgmtEapSuiteB192 = 0x00002000u;
constexpr int kApDebounceMs = 250;

bool isApEnterprise(quint32 wpaFlags, quint32 rsnFlags)
{
    return (rsnFlags & (kNmApSecKeyMgmt8021x | kNmApSecKeyMgmtEapSuiteB192)) != 0u
        || (wpaFlags & kNmApSecKeyMgmt8021x) != 0u;
}

bool isApPskOrSae(quint32 wpaFlags, quint32 rsnFlags)
{
    return (rsnFlags & (kNmApSecKeyMgmtPsk | kNmApSecKeyMgmtSae)) != 0u
        || (wpaFlags & kNmApSecKeyMgmtPsk) != 0u;
}

bool isApEnterpriseOnly(quint32 wpaFlags, quint32 rsnFlags)
{
    return isApEnterprise(wpaFlags, rsnFlags) && !isApPskOrSae(wpaFlags, rsnFlags);
}

bool isApWepOnly(quint32 flags, quint32 wpaFlags, quint32 rsnFlags)
{
    return (flags & kNmApFlagsPrivacy) != 0u && wpaFlags == 0u && rsnFlags == 0u;
}

bool isApOweOnly(quint32 flags, quint32 wpaFlags, quint32 rsnFlags)
{
    Q_UNUSED(flags);
    return wpaFlags == 0u
        && (rsnFlags & (kNmApSecKeyMgmtOwe | kNmApSecKeyMgmtOweTm)) != 0u
        && !isApPskOrSae(wpaFlags, rsnFlags)
        && !isApEnterprise(wpaFlags, rsnFlags);
}

bool isApPureOwe(quint32 wpaFlags, quint32 rsnFlags)
{
    return wpaFlags == 0u
        && (rsnFlags & kNmApSecKeyMgmtOwe) != 0u
        && (rsnFlags & kNmApSecKeyMgmtOweTm) == 0u
        && !isApPskOrSae(wpaFlags, rsnFlags)
        && !isApEnterprise(wpaFlags, rsnFlags);
}

bool isApSaeOnly(quint32 wpaFlags, quint32 rsnFlags)
{
    return (rsnFlags & kNmApSecKeyMgmtSae) != 0u
        && (rsnFlags & kNmApSecKeyMgmtPsk) == 0u
        && (wpaFlags & kNmApSecKeyMgmtPsk) == 0u;
}

void ensureMetaTypesRegistered()
{
    static std::once_flag once;
    std::call_once(once, []() {
        qDBusRegisterMetaType<NMSettingsMap>();
        qDBusRegisterMetaType<NMManagedObjectsMap>();
        qDBusRegisterMetaType<NMStringMap>();
        qDBusRegisterMetaType<NMVariantMapList>();
        qDBusRegisterMetaType<NMUIntList>();
        qDBusRegisterMetaType<NMUIntListList>();
        qDBusRegisterMetaType<NMByteArrayList>();
        qDBusRegisterMetaType<NMObjectPathList>();
        qDBusRegisterMetaType<NMIPv6Address>();
        qDBusRegisterMetaType<NMIPv6AddressList>();
        qDBusRegisterMetaType<NMIPv6Route>();
        qDBusRegisterMetaType<NMIPv6RouteList>();
    });
}

QDBusConnection::BusType networkBusType()
{
    if (qEnvironmentVariable("LERP_NETWORK_BUS") == QLatin1String("session")
        || qEnvironmentVariable("LERP_NM_BUS") == QLatin1String("session")) {
        return QDBusConnection::SessionBus;
    }
    return QDBusConnection::SystemBus;
}

QDBusConnection networkBus()
{
    return networkBusType() == QDBusConnection::SessionBus
        ? QDBusConnection::sessionBus()
        : QDBusConnection::systemBus();
}

QString nmServiceName()
{
    const QString override = qEnvironmentVariable("LERP_NM_SERVICE").trimmed();
    return override.isEmpty() ? QStringLiteral("org.freedesktop.NetworkManager") : override;
}

QString bluezServiceName()
{
    const QString override = qEnvironmentVariable("LERP_BLUEZ_SERVICE").trimmed();
    return override.isEmpty() ? QStringLiteral("org.bluez") : override;
}

bool parseMtu(const QVariant &v, quint32 *outMtu)
{
    if (v.typeId() == QMetaType::Bool)
        return false;
    if (v.typeId() == QMetaType::QString) {
        const QString raw = v.toString();
        if (LerpDBus::hasControlChars(raw))
            return false;
        const QString s = raw.trimmed();
        if (s.compare(QLatin1String("auto"), Qt::CaseInsensitive) == 0) {
            *outMtu = 0u;
            return true;
        }
        bool ok = false;
        const qlonglong n = s.toLongLong(&ok, 10);
        if (!ok || n < 0 || n > 9000 || (n != 0 && n < 68))
            return false;
        *outMtu = static_cast<quint32>(n);
        return true;
    }
    if (v.typeId() == QMetaType::Double || v.typeId() == QMetaType::Float) {
        const double d = v.toDouble();
        if (!std::isfinite(d) || std::floor(d) != d || d < 0.0 || d > 9000.0)
            return false;
        const qlonglong n = static_cast<qlonglong>(d);
        if (n != 0 && n < 68)
            return false;
        *outMtu = static_cast<quint32>(n);
        return true;
    }
    bool ok = false;
    const qlonglong n = v.toLongLong(&ok);
    if (!ok || n < 0 || n > 9000 || (n != 0 && n < 68))
        return false;
    *outMtu = static_cast<quint32>(n);
    return true;
}

bool parseMetered(const QVariant &v, qint32 *outCode)
{
    if (v.typeId() == QMetaType::Bool) {
        *outCode = v.toBool() ? 1 : 2;
        return true;
    }
    if (v.typeId() == QMetaType::QString) {
        const QString raw = v.toString();
        if (LerpDBus::hasControlChars(raw))
            return false;
        const QString s = raw.trimmed().toLower();
        if (s == QLatin1String("unknown") || s == QLatin1String("0") || s == QLatin1String("default")) {
            *outCode = 0;
            return true;
        }
        if (s == QLatin1String("yes") || s == QLatin1String("1") || s == QLatin1String("true")) {
            *outCode = 1;
            return true;
        }
        if (s == QLatin1String("no") || s == QLatin1String("2") || s == QLatin1String("false")) {
            *outCode = 2;
            return true;
        }
        return false;
    }
    if (v.typeId() == QMetaType::Double || v.typeId() == QMetaType::Float) {
        const double d = v.toDouble();
        if (!std::isfinite(d) || std::floor(d) != d)
            return false;
        const qlonglong n = static_cast<qlonglong>(d);
        if (n < 0 || n > 2)
            return false;
        *outCode = static_cast<qint32>(n);
        return true;
    }
    bool ok = false;
    const qlonglong n = v.toLongLong(&ok);
    if (!ok || n < 0 || n > 2)
        return false;
    *outCode = static_cast<qint32>(n);
    return true;
}

QString ipv6FromBytes(const QByteArray &bytes)
{
    if (bytes.size() != 16)
        return {};
    Q_IPV6ADDR addr;
    std::memcpy(addr.c, bytes.constData(), 16);
    return QHostAddress(addr).toString();
}

void updateConnectionAsync(NetworkBridge *self,
                           const QDBusConnection &conn,
                           const QString &service,
                           const QString &conPath,
                           const NMSettingsMap &settings,
                           const QString &fallbackError,
                           std::function<void(bool ok, const QString &error)> onDone)
{
    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, conPath, QString::fromLatin1(kNmConnectionInterface), QStringLiteral("Update2"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << QVariant::fromValue(settings)
        << static_cast<quint32>(0)
        << QVariantMap{};

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), self);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, self,
                     [self, service, conPath, settings, fallbackError, onDone = std::move(onDone)](
                         QDBusPendingCallWatcher *w) {
                         w->deleteLater();
                         const QDBusMessage reply = w->reply();
                         if (reply.type() == QDBusMessage::ReplyMessage) {
                             onDone(true, QString());
                             return;
                         }
                         if (reply.errorName() == QLatin1String("org.freedesktop.DBus.Error.UnknownMethod")) {
                             QDBusConnection bus = networkBus();
                             QDBusMessage legacy = QDBusMessage::createMethodCall(
                                 service, conPath, QString::fromLatin1(kNmConnectionInterface),
                                 QStringLiteral("Update"));
                             legacy.setInteractiveAuthorizationAllowed(true);
                             legacy << QVariant::fromValue(settings);
                             auto *w2 = new QDBusPendingCallWatcher(
                                 bus.asyncCall(legacy, kInteractiveTimeoutMs), self);
                             QObject::connect(w2, &QDBusPendingCallWatcher::finished, self,
                                              [fallbackError, onDone](QDBusPendingCallWatcher *watcher2) {
                                                  watcher2->deleteLater();
                                                  const QDBusMessage reply2 = watcher2->reply();
                                                  if (reply2.type() == QDBusMessage::ReplyMessage)
                                                      onDone(true, QString());
                                                  else
                                                      onDone(false, LerpDBus::formatError(QDBusError(reply2), fallbackError));
                                              });
                             return;
                         }
                         onDone(false, LerpDBus::formatError(QDBusError(reply), fallbackError));
                     });
}

bool isValidObjectPath(const QString &path)
{
    return !path.isEmpty() && path != QLatin1String("/");
}

QVariant demarshalValue(const QVariant &value, bool *ok = nullptr, bool *hadUnsupported = nullptr);

QVariantMap demarshalMap(const QVariantMap &raw, bool *hadUnsupported = nullptr)
{
    QVariantMap out;
    for (auto it = raw.cbegin(); it != raw.cend(); ++it) {
        bool childOk = true;
        const QVariant v = demarshalValue(it.value(), &childOk, hadUnsupported);
        if (childOk) {
            out.insert(it.key(), v);
        } else if (hadUnsupported) {
            *hadUnsupported = true;
        }
    }
    return out;
}

QVariant demarshalValue(const QVariant &value, bool *ok, bool *hadUnsupported)
{
    if (ok)
        *ok = true;
    const QVariant unwrapped = LerpDBus::unwrapVariant(value);
    if (unwrapped.userType() != qMetaTypeId<QDBusArgument>())
        return unwrapped;

    const QDBusArgument arg = unwrapped.value<QDBusArgument>();
    const QString sig = arg.currentSignature();

    if (sig == QLatin1String("au")) {
        NMUIntList list;
        arg >> list;
        return QVariant::fromValue(list);
    }
    if (sig == QLatin1String("aau")) {
        NMUIntListList list;
        arg >> list;
        return QVariant::fromValue(list);
    }
    if (sig == QLatin1String("a{ss}")) {
        NMStringMap map;
        arg >> map;
        return QVariant::fromValue(map);
    }
    if (sig == QLatin1String("a{sv}")) {
        QVariantMap map;
        arg >> map;
        return demarshalMap(map, hadUnsupported);
    }
    if (sig == QLatin1String("aa{sv}")) {
        NMVariantMapList rawList;
        arg >> rawList;
        NMVariantMapList out;
        out.reserve(rawList.size());
        for (const QVariantMap &m : rawList)
            out.append(demarshalMap(m, hadUnsupported));
        return QVariant::fromValue(out);
    }
    if (sig == QLatin1String("aay")) {
        NMByteArrayList list;
        arg >> list;
        return QVariant::fromValue(list);
    }
    if (sig == QLatin1String("ao")) {
        NMObjectPathList list;
        arg >> list;
        return QVariant::fromValue(list);
    }
    if (sig == QLatin1String("ay")) {
        QByteArray bytes;
        arg >> bytes;
        return bytes;
    }
    if (sig == QLatin1String("as")) {
        QStringList list;
        arg >> list;
        return list;
    }
    if (sig == QLatin1String("a(ayuay)")) {
        NMIPv6AddressList list;
        arg >> list;
        return QVariant::fromValue(list);
    }
    if (sig == QLatin1String("a(ayuayu)")) {
        NMIPv6RouteList list;
        arg >> list;
        return QVariant::fromValue(list);
    }

    qCDebug(lcNetworkBridge) << "skipping unsupported D-Bus signature:" << sig;
    if (ok)
        *ok = false;
    if (hadUnsupported)
        *hadUnsupported = true;
    return {};
}

NMSettingsMap demarshalSettings(const QVariant &raw, bool *hadUnsupported = nullptr)
{
    if (hadUnsupported)
        *hadUnsupported = false;
    NMSettingsMap out;
    const QVariant unwrapped = LerpDBus::unwrapVariant(raw);
    if (unwrapped.userType() == qMetaTypeId<NMSettingsMap>()) {
        const NMSettingsMap src = unwrapped.value<NMSettingsMap>();
        for (auto it = src.cbegin(); it != src.cend(); ++it)
            out.insert(it.key(), demarshalMap(it.value(), hadUnsupported));
        return out;
    }
    if (unwrapped.userType() == qMetaTypeId<QDBusArgument>()) {
        NMSettingsMap src;
        unwrapped.value<QDBusArgument>() >> src;
        for (auto it = src.cbegin(); it != src.cend(); ++it)
            out.insert(it.key(), demarshalMap(it.value(), hadUnsupported));
        return out;
    }
    if (hadUnsupported)
        *hadUnsupported = true;
    return out;
}

NMManagedObjectsMap demarshalManagedObjects(const QVariant &raw)
{
    NMManagedObjectsMap out;
    const QVariant unwrapped = LerpDBus::unwrapVariant(raw);
    if (unwrapped.userType() == qMetaTypeId<NMManagedObjectsMap>()) {
        return unwrapped.value<NMManagedObjectsMap>();
    }
    if (unwrapped.userType() == qMetaTypeId<QDBusArgument>()) {
        unwrapped.value<QDBusArgument>() >> out;
    }
    return out;
}

NMObjectPathList extractObjectPaths(const QVariant &value)
{
    const QVariant v = demarshalValue(value);
    if (v.userType() == qMetaTypeId<NMObjectPathList>())
        return v.value<NMObjectPathList>();
    NMObjectPathList out;
    if (v.typeId() == QMetaType::QVariantList) {
        for (const QVariant &item : v.toList()) {
            if (item.userType() == qMetaTypeId<QDBusObjectPath>())
                out.append(item.value<QDBusObjectPath>());
            else if (!item.toString().isEmpty())
                out.append(QDBusObjectPath(item.toString()));
        }
    } else if (v.typeId() == QMetaType::QStringList) {
        for (const QString &s : v.toStringList()) {
            if (!s.isEmpty())
                out.append(QDBusObjectPath(s));
        }
    }
    return out;
}

NMVariantMapList extractVariantMapList(const QVariant &value)
{
    const QVariant v = demarshalValue(value);
    if (v.userType() == qMetaTypeId<NMVariantMapList>())
        return v.value<NMVariantMapList>();
    NMVariantMapList out;
    if (v.typeId() == QMetaType::QVariantList) {
        for (const QVariant &item : v.toList()) {
            if (item.typeId() == QMetaType::QVariantMap)
                out.append(item.toMap());
        }
    }
    return out;
}

NMStringMap extractStringMap(const QVariant &value)
{
    const QVariant v = demarshalValue(value);
    if (v.userType() == qMetaTypeId<NMStringMap>())
        return v.value<NMStringMap>();
    NMStringMap out;
    if (v.typeId() == QMetaType::QVariantMap) {
        const QVariantMap map = v.toMap();
        for (auto it = map.cbegin(); it != map.cend(); ++it)
            out.insert(it.key(), it.value().toString());
    }
    return out;
}

NMUIntList extractUIntList(const QVariant &value)
{
    const QVariant v = demarshalValue(value);
    if (v.userType() == qMetaTypeId<NMUIntList>())
        return v.value<NMUIntList>();
    NMUIntList out;
    if (v.typeId() == QMetaType::QVariantList) {
        for (const QVariant &item : v.toList())
            out.append(item.toUInt());
    }
    return out;
}

QByteArray extractByteArray(const QVariant &value)
{
    const QVariant v = demarshalValue(value);
    if (v.typeId() == QMetaType::QByteArray)
        return v.toByteArray();
    if (v.typeId() == QMetaType::QString)
        return v.toString().toUtf8();
    return {};
}

QString formatMacBytes(const QByteArray &bytes)
{
    if (bytes.size() != 6)
        return {};
    QStringList parts;
    parts.reserve(6);
    for (int i = 0; i < 6; ++i)
        parts.append(QStringLiteral("%1").arg(static_cast<unsigned char>(bytes.at(i)), 2, 16, QLatin1Char('0')).toUpper());
    return parts.join(QLatin1Char(':'));
}

QString readTrimmedFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(file.readAll()).trimmed();
}

QVariantMap dbusGetAll(const QDBusConnection &conn, const QString &service,
                       const QString &path, const QString &interface,
                       bool *ok = nullptr)
{
    if (ok)
        *ok = false;
    if (!isValidObjectPath(path))
        return {};
    const auto props = LerpDBus::getAllProperties(conn, service, path, interface, kQueryTimeoutMs);
    if (!props)
        return {};
    if (ok)
        *ok = true;
    return demarshalMap(*props);
}

QVariant dbusGetProp(const QDBusConnection &conn, const QString &service,
                     const QString &path, const QString &interface,
                     const QString &prop, bool *ok = nullptr)
{
    if (ok)
        *ok = false;
    if (!isValidObjectPath(path))
        return {};
    const auto val = LerpDBus::getProperty(conn, service, path, interface, prop, kQueryTimeoutMs);
    if (!val)
        return {};
    if (ok)
        *ok = true;
    return demarshalValue(*val);
}

NMObjectPathList listConnectionPaths(const QDBusConnection &conn, const QString &service,
                                     bool *ok = nullptr)
{
    if (ok)
        *ok = false;
    if (!conn.isConnected())
        return {};
    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, QString::fromLatin1(kNmSettingsPath),
        QString::fromLatin1(kNmSettingsInterface), QStringLiteral("ListConnections"));
    const QDBusMessage reply = conn.call(msg, QDBus::Block, kQueryTimeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty())
        return {};
    if (ok)
        *ok = true;
    return extractObjectPaths(reply.arguments().at(0));
}

NMSettingsMap getConnectionSettings(const QDBusConnection &conn, const QString &service,
                                    const QString &conPath, bool *ok = nullptr,
                                    bool *hadUnsupported = nullptr)
{
    if (ok)
        *ok = false;
    if (hadUnsupported)
        *hadUnsupported = false;
    if (!conn.isConnected() || !isValidObjectPath(conPath))
        return {};
    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, conPath, QString::fromLatin1(kNmConnectionInterface),
        QStringLiteral("GetSettings"));
    const QDBusMessage reply = conn.call(msg, QDBus::Block, kQueryTimeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty())
        return {};
    if (ok)
        *ok = true;
    return demarshalSettings(reply.arguments().at(0), hadUnsupported);
}

NMObjectPathList listDevicePaths(const QDBusConnection &conn, const QString &service)
{
    if (!conn.isConnected())
        return {};
    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, QString::fromLatin1(kNmPath),
        QString::fromLatin1(kNmInterface), QStringLiteral("GetDevices"));
    const QDBusMessage reply = conn.call(msg, QDBus::Block, kQueryTimeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty())
        return {};
    return extractObjectPaths(reply.arguments().at(0));
}

NMObjectPathList listAccessPointPaths(const QDBusConnection &conn, const QString &service,
                                      const QString &wifiDevPath)
{
    if (!conn.isConnected() || !isValidObjectPath(wifiDevPath))
        return {};
    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, wifiDevPath,
        QString::fromLatin1(kNmWirelessInterface), QStringLiteral("GetAllAccessPoints"));
    QDBusMessage reply = conn.call(msg, QDBus::Block, kQueryTimeoutMs);
    if (reply.type() == QDBusMessage::ErrorMessage
        && reply.errorName() == QLatin1String("org.freedesktop.DBus.Error.UnknownMethod")) {
        QDBusMessage fallback = QDBusMessage::createMethodCall(
            service, wifiDevPath,
            QString::fromLatin1(kNmWirelessInterface), QStringLiteral("GetAccessPoints"));
        reply = conn.call(fallback, QDBus::Block, kQueryTimeoutMs);
    }
    if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty())
        return extractObjectPaths(reply.arguments().at(0));

    return extractObjectPaths(dbusGetProp(conn, service, wifiDevPath,
                                          QString::fromLatin1(kNmWirelessInterface),
                                          QStringLiteral("AccessPoints")));
}

struct ActiveConInfo
{
    QString path;
    QString conPath;
    QString uuid;
    QString id;
    QString type;
    quint32 state = 0;
    QString ip4ConfigPath;
    QString ip6ConfigPath;
    QStringList devicePaths;
};

QList<ActiveConInfo> listActiveConnections(const QDBusConnection &conn, const QString &service,
                                           const QVariantMap &nmProps)
{
    QList<ActiveConInfo> out;
    const NMObjectPathList paths = extractObjectPaths(nmProps.value(QStringLiteral("ActiveConnections")));
    for (const QDBusObjectPath &p : paths) {
        const QString pathStr = p.path();
        if (!isValidObjectPath(pathStr))
            continue;
        const QVariantMap props = dbusGetAll(conn, service, pathStr,
                                             QString::fromLatin1(kNmActiveConInterface));
        if (props.isEmpty())
            continue;
        ActiveConInfo info;
        info.path = pathStr;
        info.conPath = props.value(QStringLiteral("Connection")).value<QDBusObjectPath>().path();
        info.uuid = props.value(QStringLiteral("Uuid")).toString();
        info.id = props.value(QStringLiteral("Id")).toString();
        info.type = props.value(QStringLiteral("Type")).toString();
        info.state = props.value(QStringLiteral("State")).toUInt();
        info.ip4ConfigPath = props.value(QStringLiteral("Ip4Config")).value<QDBusObjectPath>().path();
        info.ip6ConfigPath = props.value(QStringLiteral("Ip6Config")).value<QDBusObjectPath>().path();
        for (const QDBusObjectPath &dp : extractObjectPaths(props.value(QStringLiteral("Devices")))) {
            if (isValidObjectPath(dp.path()))
                info.devicePaths.append(dp.path());
        }
        out.append(std::move(info));
    }
    return out;
}

struct Ip4Details
{
    QStringList addresses;
    QString firstIp;
    int firstPrefix = 0;
    QString gateway;
    QStringList dns;
    QStringList domains;
};

Ip4Details readIp4Config(const QDBusConnection &conn, const QString &service, const QString &path)
{
    Ip4Details out;
    if (!isValidObjectPath(path))
        return out;
    const QVariantMap props = dbusGetAll(conn, service, path,
                                         QString::fromLatin1(kNmIp4ConfigInterface));
    if (props.isEmpty())
        return out;

    const NMVariantMapList addrData = extractVariantMapList(props.value(QStringLiteral("AddressData")));
    for (const QVariantMap &entry : addrData) {
        const QString addr = entry.value(QStringLiteral("address")).toString();
        const int prefix = entry.value(QStringLiteral("prefix")).toInt();
        if (addr.isEmpty())
            continue;
        if (out.firstIp.isEmpty()) {
            out.firstIp = addr;
            out.firstPrefix = prefix;
        }
        out.addresses.append(QStringLiteral("%1/%2").arg(addr).arg(prefix));
    }
    out.gateway = props.value(QStringLiteral("Gateway")).toString();

    const NMVariantMapList nsData = extractVariantMapList(props.value(QStringLiteral("NameserverData")));
    for (const QVariantMap &entry : nsData) {
        const QString addr = entry.value(QStringLiteral("address")).toString();
        if (!addr.isEmpty() && !out.dns.contains(addr))
            out.dns.append(addr);
    }
    if (out.dns.isEmpty()) {
        const NMUIntList nsRaw = extractUIntList(props.value(QStringLiteral("Nameservers")));
        for (quint32 raw : nsRaw) {
            const QString addr = NetworkBridge::ipv4FromNetworkOrder(raw);
            if (!addr.isEmpty() && !out.dns.contains(addr))
                out.dns.append(addr);
        }
    }

    const QStringList domains = props.value(QStringLiteral("Domains")).toStringList();
    const QStringList searches = props.value(QStringLiteral("Searches")).toStringList();
    for (const QString &d : domains) {
        if (!d.isEmpty() && !out.domains.contains(d))
            out.domains.append(d);
    }
    for (const QString &s : searches) {
        if (!s.isEmpty() && !out.domains.contains(s))
            out.domains.append(s);
    }
    return out;
}

struct Ip6Details
{
    QStringList addresses;
    QString gateway;
    QStringList dns;
};

Ip6Details readIp6Config(const QDBusConnection &conn, const QString &service, const QString &path)
{
    Ip6Details out;
    if (!isValidObjectPath(path))
        return out;
    const QVariantMap props = dbusGetAll(conn, service, path,
                                         QString::fromLatin1(kNmIp6ConfigInterface));
    if (props.isEmpty())
        return out;

    const NMVariantMapList addrData = extractVariantMapList(props.value(QStringLiteral("AddressData")));
    for (const QVariantMap &entry : addrData) {
        const QString addr = entry.value(QStringLiteral("address")).toString();
        const int prefix = entry.value(QStringLiteral("prefix")).toInt();
        if (!addr.isEmpty())
            out.addresses.append(QStringLiteral("%1/%2").arg(addr).arg(prefix));
    }
    out.gateway = props.value(QStringLiteral("Gateway")).toString();

    const QVariant rawNsData = demarshalValue(props.value(QStringLiteral("NameserverData")));
    if (rawNsData.userType() == qMetaTypeId<NMVariantMapList>()) {
        for (const QVariantMap &entry : rawNsData.value<NMVariantMapList>()) {
            const QString addr = entry.value(QStringLiteral("address")).toString().trimmed();
            if (!addr.isEmpty() && !out.dns.contains(addr))
                out.dns.append(addr);
        }
    } else if (rawNsData.typeId() == QMetaType::QStringList) {
        for (const QString &entry : rawNsData.toStringList()) {
            const QString addr = entry.trimmed();
            if (!addr.isEmpty() && !out.dns.contains(addr))
                out.dns.append(addr);
        }
    } else if (rawNsData.typeId() == QMetaType::QVariantList) {
        for (const QVariant &item : rawNsData.toList()) {
            const QString addr = item.typeId() == QMetaType::QVariantMap
                ? item.toMap().value(QStringLiteral("address")).toString().trimmed()
                : item.toString().trimmed();
            if (!addr.isEmpty() && !out.dns.contains(addr))
                out.dns.append(addr);
        }
    }
    if (out.dns.isEmpty()) {
        const QVariant rawNs = demarshalValue(props.value(QStringLiteral("Nameservers")));
        if (rawNs.userType() == qMetaTypeId<NMByteArrayList>()) {
            for (const QByteArray &bytes : rawNs.value<NMByteArrayList>()) {
                const QString addr = ipv6FromBytes(bytes);
                if (!addr.isEmpty() && !out.dns.contains(addr))
                    out.dns.append(addr);
            }
        } else if (rawNs.typeId() == QMetaType::QStringList) {
            for (const QString &entry : rawNs.toStringList()) {
                const QString addr = entry.trimmed();
                if (!addr.isEmpty() && !out.dns.contains(addr))
                    out.dns.append(addr);
            }
        } else if (rawNs.typeId() == QMetaType::QVariantList) {
            for (const QVariant &item : rawNs.toList()) {
                const QString addr = item.typeId() == QMetaType::QByteArray
                    ? ipv6FromBytes(item.toByteArray())
                    : item.toString().trimmed();
                if (!addr.isEmpty() && !out.dns.contains(addr))
                    out.dns.append(addr);
            }
        }
    }
    return out;
}

struct WifiDeviceInfo
{
    QString path;
    QString interface;
    QString hwMac;
    QString permMac;
    QString activeConPath;
    QString activeApPath;
    bool autoconnect = true;
    quint32 state = 0;
    quint32 bitrate = 0;
    int signal = 0;
};

WifiDeviceInfo findPrimaryWifiDevice(const QDBusConnection &conn, const QString &service)
{
    WifiDeviceInfo out;
    const NMObjectPathList devices = listDevicePaths(conn, service);
    for (const QDBusObjectPath &dp : devices) {
        const QString devPath = dp.path();
        const QVariantMap devProps = dbusGetAll(conn, service, devPath,
                                                QString::fromLatin1(kNmDeviceInterface));
        if (devProps.value(QStringLiteral("DeviceType")).toUInt() != kNmDeviceTypeWifi)
            continue;
        out.path = devPath;
        out.interface = devProps.value(QStringLiteral("Interface")).toString();
        out.hwMac = devProps.value(QStringLiteral("HwAddress")).toString();
        out.autoconnect = devProps.contains(QStringLiteral("Autoconnect"))
            ? devProps.value(QStringLiteral("Autoconnect")).toBool()
            : true;
        out.state = devProps.value(QStringLiteral("State")).toUInt();
        out.activeConPath = devProps.value(QStringLiteral("ActiveConnection")).value<QDBusObjectPath>().path();

        const QVariantMap wirelessProps = dbusGetAll(conn, service, devPath,
                                                     QString::fromLatin1(kNmWirelessInterface));
        out.permMac = wirelessProps.value(QStringLiteral("PermHwAddress")).toString();
        if (out.hwMac.isEmpty())
            out.hwMac = wirelessProps.value(QStringLiteral("HwAddress")).toString();
        out.bitrate = wirelessProps.value(QStringLiteral("Bitrate")).toUInt();
        out.activeApPath = wirelessProps.value(QStringLiteral("ActiveAccessPoint")).value<QDBusObjectPath>().path();
        if (isValidObjectPath(out.activeApPath)) {
            out.signal = dbusGetProp(conn, service, out.activeApPath,
                                     QString::fromLatin1(kNmAccessPointInterface),
                                     QStringLiteral("Strength")).toInt();
        }
        break;
    }
    return out;
}

QString decodedSsid(const NMSettingsMap &settings)
{
    const QVariantMap wifi = settings.value(QStringLiteral("802-11-wireless"));
    const QByteArray bytes = extractByteArray(wifi.value(QStringLiteral("ssid")));
    if (!bytes.isEmpty())
        return QString::fromUtf8(bytes);
    return settings.value(QStringLiteral("connection")).value(QStringLiteral("id")).toString();
}

bool settingAutoconnect(const NMSettingsMap &settings)
{
    const QVariantMap con = settings.value(QStringLiteral("connection"));
    return con.contains(QStringLiteral("autoconnect"))
        ? con.value(QStringLiteral("autoconnect")).toBool()
        : true;
}

QString activeStateString(quint32 state)
{
    switch (state) {
    case kNmActiveStateActivating:
        return QStringLiteral("activating");
    case kNmActiveStateActivated:
        return QStringLiteral("activated");
    case kNmActiveStateDeactivating:
        return QStringLiteral("deactivating");
    default:
        return QStringLiteral("disconnected");
    }
}

struct MatchedConnection
{
    QString path;
    NMSettingsMap settings;
    bool hadUnsupported = false;
};

MatchedConnection findConnection(const QDBusConnection &conn, const QString &service,
                                 const QString &uuidOrName, const QString &requiredType = QString())
{
    MatchedConnection byId;
    MatchedConnection bySsid;
    const NMObjectPathList paths = listConnectionPaths(conn, service);
    for (const QDBusObjectPath &p : paths) {
        bool ok = false;
        bool hadUnsupported = false;
        const NMSettingsMap settings = getConnectionSettings(conn, service, p.path(), &ok, &hadUnsupported);
        if (!ok)
            continue;
        const QVariantMap con = settings.value(QStringLiteral("connection"));
        const QString type = con.value(QStringLiteral("type")).toString();
        if (!requiredType.isEmpty() && type != requiredType)
            continue;

        const QString uuid = con.value(QStringLiteral("uuid")).toString();
        if (!uuid.isEmpty() && uuid == uuidOrName)
            return MatchedConnection{p.path(), settings, hadUnsupported};

        const QString id = con.value(QStringLiteral("id")).toString();
        if (byId.path.isEmpty() && id == uuidOrName)
            byId = MatchedConnection{p.path(), settings, hadUnsupported};

        if (bySsid.path.isEmpty() && type == QLatin1String("802-11-wireless")
            && decodedSsid(settings) == uuidOrName) {
            bySsid = MatchedConnection{p.path(), settings, hadUnsupported};
        }
    }
    if (!byId.path.isEmpty())
        return byId;
    return bySsid;
}

QStringList configuredIpv4Addresses(const QVariantMap &ipv4)
{
    QStringList out;
    const NMVariantMapList addrData = extractVariantMapList(ipv4.value(QStringLiteral("address-data")));
    for (const QVariantMap &entry : addrData) {
        const QString addr = entry.value(QStringLiteral("address")).toString();
        const int prefix = entry.value(QStringLiteral("prefix")).toInt();
        if (!addr.isEmpty())
            out.append(QStringLiteral("%1/%2").arg(addr).arg(prefix));
    }
    if (!out.isEmpty())
        return out;

    const QVariant rawLegacy = demarshalValue(ipv4.value(QStringLiteral("addresses")));
    if (rawLegacy.userType() == qMetaTypeId<NMUIntListList>()) {
        for (const QList<quint32> &tuple : rawLegacy.value<NMUIntListList>()) {
            if (tuple.size() >= 2) {
                const QString addr = NetworkBridge::ipv4FromNetworkOrder(tuple.at(0));
                if (!addr.isEmpty())
                    out.append(QStringLiteral("%1/%2").arg(addr).arg(tuple.at(1)));
            }
        }
    }
    return out;
}

QStringList configuredIpv4Dns(const QVariantMap &ipv4)
{
    QStringList out;
    const QVariant dnsData = demarshalValue(ipv4.value(QStringLiteral("dns-data")));
    if (dnsData.typeId() == QMetaType::QStringList) {
        for (const QString &entry : dnsData.toStringList()) {
            const QString ip = entry.trimmed();
            if (!ip.isEmpty() && !out.contains(ip))
                out.append(ip);
        }
    } else if (dnsData.typeId() == QMetaType::QVariantList) {
        for (const QVariant &item : dnsData.toList()) {
            const QString ip = item.toString().trimmed();
            if (!ip.isEmpty() && !out.contains(ip))
                out.append(ip);
        }
    }
    if (!out.isEmpty())
        return out;

    const NMUIntList dns = extractUIntList(ipv4.value(QStringLiteral("dns")));
    for (quint32 raw : dns) {
        const QString ip = NetworkBridge::ipv4FromNetworkOrder(raw);
        if (!ip.isEmpty() && !out.contains(ip))
            out.append(ip);
    }
    return out;
}

QStringList configuredIpv6Addresses(const QVariantMap &ipv6)
{
    QStringList out;
    const NMVariantMapList addrData = extractVariantMapList(ipv6.value(QStringLiteral("address-data")));
    for (const QVariantMap &entry : addrData) {
        const QString addr = entry.value(QStringLiteral("address")).toString().trimmed();
        const int prefix = entry.value(QStringLiteral("prefix")).toInt();
        if (!addr.isEmpty())
            out.append(QStringLiteral("%1/%2").arg(addr).arg(prefix));
    }
    if (!out.isEmpty())
        return out;

    const QVariant rawLegacy = demarshalValue(ipv6.value(QStringLiteral("addresses")));
    if (rawLegacy.userType() == qMetaTypeId<NMIPv6AddressList>()) {
        for (const NMIPv6Address &entry : rawLegacy.value<NMIPv6AddressList>()) {
            const QString addr = ipv6FromBytes(entry.address);
            if (!addr.isEmpty())
                out.append(QStringLiteral("%1/%2").arg(addr).arg(entry.prefix));
        }
    }
    return out;
}

QStringList configuredIpv6Dns(const QVariantMap &ipv6)
{
    QStringList out;
    const QVariant dnsData = demarshalValue(ipv6.value(QStringLiteral("dns-data")));
    if (dnsData.typeId() == QMetaType::QStringList) {
        for (const QString &entry : dnsData.toStringList()) {
            const QString ip = entry.trimmed();
            if (!ip.isEmpty() && !out.contains(ip))
                out.append(ip);
        }
    } else if (dnsData.typeId() == QMetaType::QVariantList) {
        for (const QVariant &item : dnsData.toList()) {
            const QString ip = item.toString().trimmed();
            if (!ip.isEmpty() && !out.contains(ip))
                out.append(ip);
        }
    }
    if (!out.isEmpty())
        return out;

    const QVariant rawDns = demarshalValue(ipv6.value(QStringLiteral("dns")));
    if (rawDns.userType() == qMetaTypeId<NMByteArrayList>()) {
        for (const QByteArray &bytes : rawDns.value<NMByteArrayList>()) {
            const QString ip = ipv6FromBytes(bytes);
            if (!ip.isEmpty() && !out.contains(ip))
                out.append(ip);
        }
    }
    return out;
}

QStringList splitListInput(const QVariant &v)
{
    QStringList out;
    if (v.typeId() == QMetaType::QStringList) {
        for (const QString &s : v.toStringList()) {
            const QString t = s.trimmed();
            if (!t.isEmpty() && !out.contains(t))
                out.append(t);
        }
        return out;
    }
    if (v.typeId() == QMetaType::QVariantList) {
        for (const QVariant &item : v.toList()) {
            const QString t = item.toString().trimmed();
            if (!t.isEmpty() && !out.contains(t))
                out.append(t);
        }
        return out;
    }
    const QString raw = v.toString();
    for (const QString &part : raw.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        const QString t = part.trimmed();
        if (!t.isEmpty() && !out.contains(t))
            out.append(t);
    }
    return out;
}

QVariant lookupChange(const QVariantMap &changes, const char *camel, const char *snake,
                      bool *found = nullptr)
{
    const QString k1 = QString::fromLatin1(camel);
    if (changes.contains(k1)) {
        if (found)
            *found = true;
        return changes.value(k1);
    }
    if (snake) {
        const QString k2 = QString::fromLatin1(snake);
        if (changes.contains(k2)) {
            if (found)
                *found = true;
            return changes.value(k2);
        }
    }
    if (found)
        *found = false;
    return {};
}

QVariantMap queryWifiStateOnBus(const QDBusConnection &conn, const QString &service)
{
    ensureMetaTypesRegistered();

    bool nmOk = false;
    const QVariantMap nmProps = dbusGetAll(conn, service, QString::fromLatin1(kNmPath),
                                           QString::fromLatin1(kNmInterface), &nmOk);
    if (!nmOk) {
        return {
            {QStringLiteral("available"), false},
            {QStringLiteral("enabled"), false},
            {QStringLiteral("hardwareEnabled"), false},
            {QStringLiteral("device"), QString()},
            {QStringLiteral("devicePath"), QString()},
            {QStringLiteral("mac"), QString()},
            {QStringLiteral("permMac"), QString()},
            {QStringLiteral("autoconnect"), true},
            {QStringLiteral("active"), false},
            {QStringLiteral("ssid"), QString()},
            {QStringLiteral("activeConnection"), QString()},
            {QStringLiteral("activeUuid"), QString()},
            {QStringLiteral("state"), 0},
            {QStringLiteral("bitrate"), 0},
            {QStringLiteral("signal"), 0},
        };
    }

    const WifiDeviceInfo wdev = findPrimaryWifiDevice(conn, service);
    bool active = false;
    QString ssid;
    QString activeConName;
    QString activeUuid;

    if (isValidObjectPath(wdev.activeConPath)) {
        const QVariantMap acProps = dbusGetAll(conn, service, wdev.activeConPath,
                                               QString::fromLatin1(kNmActiveConInterface));
        const quint32 acState = acProps.value(QStringLiteral("State")).toUInt();
        if (acState == kNmActiveStateActivated) {
            active = true;
            activeConName = acProps.value(QStringLiteral("Id")).toString();
            activeUuid = acProps.value(QStringLiteral("Uuid")).toString();
            const QString conPath = acProps.value(QStringLiteral("Connection")).value<QDBusObjectPath>().path();
            if (isValidObjectPath(conPath)) {
                const NMSettingsMap settings = getConnectionSettings(conn, service, conPath);
                ssid = decodedSsid(settings);
            }
            if (ssid.isEmpty())
                ssid = activeConName;
        }
    }

    if (ssid.isEmpty() && isValidObjectPath(wdev.activeApPath)) {
        const QByteArray rawSsid = extractByteArray(
            dbusGetProp(conn, service, wdev.activeApPath,
                        QString::fromLatin1(kNmAccessPointInterface), QStringLiteral("Ssid")));
        if (!rawSsid.isEmpty())
            ssid = QString::fromUtf8(rawSsid);
    }

    return {
        {QStringLiteral("available"), true},
        {QStringLiteral("enabled"), nmProps.value(QStringLiteral("WirelessEnabled")).toBool()},
        {QStringLiteral("hardwareEnabled"), nmProps.value(QStringLiteral("WirelessHardwareEnabled")).toBool()},
        {QStringLiteral("device"), wdev.interface},
        {QStringLiteral("devicePath"), wdev.path},
        {QStringLiteral("mac"), wdev.hwMac},
        {QStringLiteral("permMac"), wdev.permMac},
        {QStringLiteral("autoconnect"), wdev.autoconnect},
        {QStringLiteral("active"), active},
        {QStringLiteral("ssid"), ssid},
        {QStringLiteral("activeConnection"), activeConName},
        {QStringLiteral("activeUuid"), activeUuid},
        {QStringLiteral("state"), static_cast<int>(wdev.state)},
        {QStringLiteral("bitrate"), static_cast<int>(wdev.bitrate)},
        {QStringLiteral("signal"), wdev.signal},
    };
}

QVariantList queryWifiAccessPointsOnBus(const QDBusConnection &conn, const QString &service)
{
    ensureMetaTypesRegistered();
    if (!conn.isConnected())
        return {};

    const WifiDeviceInfo wdev = findPrimaryWifiDevice(conn, service);
    if (!isValidObjectPath(wdev.path))
        return {};

    QSet<QString> knownSsids;
    for (const QDBusObjectPath &cp : listConnectionPaths(conn, service)) {
        bool ok = false;
        const NMSettingsMap settings = getConnectionSettings(conn, service, cp.path(), &ok);
        if (!ok)
            continue;
        if (settings.value(QStringLiteral("connection")).value(QStringLiteral("type")).toString()
            != QLatin1String("802-11-wireless")) {
            continue;
        }
        const QString savedSsid = decodedSsid(settings);
        if (!savedSsid.isEmpty())
            knownSsids.insert(savedSsid);
    }

    struct ApEntry
    {
        QString ssid;
        int signal = 0;
        QString security;
        bool secure = false;
        bool owe = false;
        bool active = false;
        bool known = false;
        QString bssid;
        int frequency = 0;
        QString apPath;
    };

    QHash<QString, ApEntry> bySsid;
    const NMObjectPathList apPaths = listAccessPointPaths(conn, service, wdev.path);
    for (const QDBusObjectPath &apObj : apPaths) {
        const QString apPath = apObj.path();
        if (!isValidObjectPath(apPath))
            continue;

        const QVariantMap props = dbusGetAll(conn, service, apPath,
                                             QString::fromLatin1(kNmAccessPointInterface));
        if (props.isEmpty())
            continue;

        const QByteArray rawSsid = extractByteArray(props.value(QStringLiteral("Ssid")));
        if (rawSsid.isEmpty() || rawSsid.contains('\0'))
            continue;
        const QString ssid = QString::fromUtf8(rawSsid);
        if (ssid.isEmpty())
            continue;

        const int signal = qBound(0, props.value(QStringLiteral("Strength")).toInt(), 100);
        const quint32 flags = props.value(QStringLiteral("Flags")).toUInt();
        const quint32 wpaFlags = props.value(QStringLiteral("WpaFlags")).toUInt();
        const quint32 rsnFlags = props.value(QStringLiteral("RsnFlags")).toUInt();
        const QString security = NetworkBridge::apSecurityLabel(flags, wpaFlags, rsnFlags);
        const bool owe = isApOweOnly(flags, wpaFlags, rsnFlags);
        const bool secure = !owe
            && (((flags & kNmApFlagsPrivacy) != 0u) || (wpaFlags != 0u) || (rsnFlags != 0u));
        const bool active = isValidObjectPath(wdev.activeApPath) && (apPath == wdev.activeApPath);
        const bool known = knownSsids.contains(ssid);
        const QString bssid = props.value(QStringLiteral("HwAddress")).toString();
        const int frequency = props.value(QStringLiteral("Frequency")).toInt();

        auto it = bySsid.find(ssid);
        if (it == bySsid.end()) {
            bySsid.insert(ssid, ApEntry{ssid, signal, security, secure, owe, active, known, bssid, frequency, apPath});
        } else {
            ApEntry &existing = it.value();
            const bool promote = (active && !existing.active)
                || (active == existing.active && signal > existing.signal);
            if (promote) {
                existing.bssid = bssid;
                existing.frequency = frequency;
                existing.apPath = apPath;
                existing.security = security;
            }
            existing.signal = qMax(existing.signal, signal);
            existing.secure = existing.secure || secure;
            existing.owe = !existing.secure && (existing.owe || owe);
            existing.active = existing.active || active;
            existing.known = existing.known || known;
        }
    }

    QList<ApEntry> entries = bySsid.values();
    std::sort(entries.begin(), entries.end(), [](const ApEntry &a, const ApEntry &b) {
        if (a.active != b.active)
            return a.active;
        if (a.signal != b.signal)
            return a.signal > b.signal;
        return a.ssid.compare(b.ssid, Qt::CaseInsensitive) < 0;
    });

    QVariantList out;
    out.reserve(entries.size());
    for (const ApEntry &e : entries) {
        out.append(QVariantMap{
            {QStringLiteral("ssid"), e.ssid},
            {QStringLiteral("signal"), e.signal},
            {QStringLiteral("security"), e.security},
            {QStringLiteral("secure"), e.secure},
            {QStringLiteral("owe"), e.owe},
            {QStringLiteral("active"), e.active},
            {QStringLiteral("known"), e.known},
            {QStringLiteral("bssid"), e.bssid},
            {QStringLiteral("frequency"), e.frequency},
            {QStringLiteral("apPath"), e.apPath},
        });
    }
    return out;
}

QVariantList queryServicesOnBus(const QDBusConnection &conn, const QString &service)
{
    ensureMetaTypesRegistered();

    bool nmOk = false;
    const QVariantMap nmProps = dbusGetAll(conn, service, QString::fromLatin1(kNmPath),
                                           QString::fromLatin1(kNmInterface), &nmOk);
    if (!nmOk)
        return {};

    static const QSet<QString> kServiceTypes = {
        QStringLiteral("802-3-ethernet"),
        QStringLiteral("802-11-wireless"),
        QStringLiteral("bridge"),
        QStringLiteral("bond"),
        QStringLiteral("vlan"),
        QStringLiteral("tun"),
        QStringLiteral("dummy"),
        QStringLiteral("bluetooth"),
    };
    static const QSet<QString> kVirtualTypes = {
        QStringLiteral("bridge"),
        QStringLiteral("bond"),
        QStringLiteral("vlan"),
        QStringLiteral("dummy"),
    };

    QHash<QString, ActiveConInfo> activeByConPath;
    QHash<QString, ActiveConInfo> activeByUuid;
    for (const ActiveConInfo &ac : listActiveConnections(conn, service, nmProps)) {
        if (!ac.conPath.isEmpty())
            activeByConPath.insert(ac.conPath, ac);
        if (!ac.uuid.isEmpty())
            activeByUuid.insert(ac.uuid, ac);
    }

    QHash<QString, QVariantMap> devPropsCache;
    auto deviceProps = [&](const QString &devPath) -> QVariantMap {
        if (!isValidObjectPath(devPath))
            return {};
        if (!devPropsCache.contains(devPath)) {
            devPropsCache.insert(devPath, dbusGetAll(conn, service, devPath,
                                                     QString::fromLatin1(kNmDeviceInterface)));
        }
        return devPropsCache.value(devPath);
    };

    QVariantList out;
    QSet<QString> seenKeys;
    for (const QDBusObjectPath &cp : listConnectionPaths(conn, service)) {
        bool ok = false;
        const NMSettingsMap settings = getConnectionSettings(conn, service, cp.path(), &ok);
        if (!ok)
            continue;
        const QVariantMap con = settings.value(QStringLiteral("connection"));
        const QString type = con.value(QStringLiteral("type")).toString();
        if (!kServiceTypes.contains(type))
            continue;

        const QString name = con.value(QStringLiteral("id")).toString();
        const QString rawUuid = con.value(QStringLiteral("uuid")).toString();
        QString uuid = rawUuid;
        if (uuid.isEmpty() || seenKeys.contains(uuid))
            uuid = (!name.isEmpty() && !seenKeys.contains(name)) ? name : cp.path();
        seenKeys.insert(uuid);
        const QVariantMap ipv4 = settings.value(QStringLiteral("ipv4"));
        const qint64 metric = ipv4.contains(QStringLiteral("route-metric"))
            ? ipv4.value(QStringLiteral("route-metric")).toLongLong()
            : -1;
        const int priority = con.value(QStringLiteral("autoconnect-priority")).toInt();

        QString device = con.value(QStringLiteral("interface-name")).toString();
        QString state = QStringLiteral("disconnected");
        bool active = false;
        QString ip;
        QString mac;

        ActiveConInfo ac;
        bool hasActive = false;
        if (activeByConPath.contains(cp.path())) {
            ac = activeByConPath.value(cp.path());
            hasActive = true;
        } else if (!rawUuid.isEmpty() && activeByUuid.contains(rawUuid)) {
            ac = activeByUuid.value(rawUuid);
            hasActive = true;
        }

        if (hasActive) {
            state = activeStateString(ac.state);
            active = (ac.state == kNmActiveStateActivated);
            if (!ac.devicePaths.isEmpty()) {
                const QVariantMap dProps = deviceProps(ac.devicePaths.first());
                const QString iface = dProps.value(QStringLiteral("Interface")).toString();
                if (!iface.isEmpty())
                    device = iface;
                mac = dProps.value(QStringLiteral("HwAddress")).toString();
                if (active) {
                    Ip4Details ip4 = readIp4Config(conn, service, ac.ip4ConfigPath);
                    if (ip4.firstIp.isEmpty()) {
                        const QString devIp4 = dProps.value(QStringLiteral("Ip4Config")).value<QDBusObjectPath>().path();
                        ip4 = readIp4Config(conn, service, devIp4);
                    }
                    ip = ip4.firstIp;
                }
            } else if (active) {
                ip = readIp4Config(conn, service, ac.ip4ConfigPath).firstIp;
            }
        }

        out.append(QVariantMap{
            {QStringLiteral("name"), name},
            {QStringLiteral("con"), name},
            {QStringLiteral("uuid"), uuid},
            {QStringLiteral("type"), type},
            {QStringLiteral("device"), device},
            {QStringLiteral("state"), state},
            {QStringLiteral("active"), active},
            {QStringLiteral("ip"), ip},
            {QStringLiteral("mac"), mac},
            {QStringLiteral("metric"), metric},
            {QStringLiteral("priority"), priority},
            {QStringLiteral("autoconnect"), settingAutoconnect(settings)},
            {QStringLiteral("virtual"), kVirtualTypes.contains(type)},
        });
    }

    return out;
}

QVariantList queryVpnListOnBus(const QDBusConnection &conn, const QString &service)
{
    ensureMetaTypesRegistered();

    bool nmOk = false;
    const QVariantMap nmProps = dbusGetAll(conn, service, QString::fromLatin1(kNmPath),
                                           QString::fromLatin1(kNmInterface), &nmOk);
    if (!nmOk)
        return {};

    static const QSet<QString> kVpnTypes = {
        QStringLiteral("vpn"),
        QStringLiteral("wireguard"),
        QStringLiteral("tun"),
    };

    QHash<QString, ActiveConInfo> activeByConPath;
    QHash<QString, ActiveConInfo> activeByUuid;
    for (const ActiveConInfo &ac : listActiveConnections(conn, service, nmProps)) {
        if (!ac.conPath.isEmpty())
            activeByConPath.insert(ac.conPath, ac);
        if (!ac.uuid.isEmpty())
            activeByUuid.insert(ac.uuid, ac);
    }

    QVariantList out;
    QSet<QString> seenKeys;
    for (const QDBusObjectPath &cp : listConnectionPaths(conn, service)) {
        bool ok = false;
        const NMSettingsMap settings = getConnectionSettings(conn, service, cp.path(), &ok);
        if (!ok)
            continue;
        const QVariantMap con = settings.value(QStringLiteral("connection"));
        const QString type = con.value(QStringLiteral("type")).toString();
        if (!kVpnTypes.contains(type))
            continue;

        const QString name = con.value(QStringLiteral("id")).toString();
        const QString rawUuid = con.value(QStringLiteral("uuid")).toString();
        QString uuid = rawUuid;
        if (uuid.isEmpty() || seenKeys.contains(uuid))
            uuid = (!name.isEmpty() && !seenKeys.contains(name)) ? name : cp.path();
        seenKeys.insert(uuid);
        const QString serviceType = settings.value(QStringLiteral("vpn"))
                                        .value(QStringLiteral("service-type")).toString();

        bool active = false;
        QString device = con.value(QStringLiteral("interface-name")).toString();
        QString ip;

        ActiveConInfo ac;
        bool hasActive = false;
        if (activeByConPath.contains(cp.path())) {
            ac = activeByConPath.value(cp.path());
            hasActive = true;
        } else if (!rawUuid.isEmpty() && activeByUuid.contains(rawUuid)) {
            ac = activeByUuid.value(rawUuid);
            hasActive = true;
        }

        if (hasActive && ac.state == kNmActiveStateActivated) {
            active = true;
            Ip4Details ip4 = readIp4Config(conn, service, ac.ip4ConfigPath);
            if (!ac.devicePaths.isEmpty()) {
                const QVariantMap dProps = dbusGetAll(conn, service, ac.devicePaths.first(),
                                                      QString::fromLatin1(kNmDeviceInterface));
                const QString iface = dProps.value(QStringLiteral("Interface")).toString();
                if (!iface.isEmpty())
                    device = iface;
                if (ip4.firstIp.isEmpty()) {
                    const QString devIp4 = dProps.value(QStringLiteral("Ip4Config")).value<QDBusObjectPath>().path();
                    ip4 = readIp4Config(conn, service, devIp4);
                }
            }
            ip = ip4.firstIp;
        }

        out.append(QVariantMap{
            {QStringLiteral("name"), name},
            {QStringLiteral("uuid"), uuid},
            {QStringLiteral("type"), type},
            {QStringLiteral("serviceType"), serviceType},
            {QStringLiteral("active"), active},
            {QStringLiteral("autoconnect"), settingAutoconnect(settings)},
            {QStringLiteral("device"), device},
            {QStringLiteral("ip"), ip},
        });
    }

    return out;
}

QVariantMap queryWifiAdvancedOnBus(const QDBusConnection &conn, const QString &service)
{
    ensureMetaTypesRegistered();

    bool nmOk = false;
    const QVariantMap nmProps = dbusGetAll(conn, service, QString::fromLatin1(kNmPath),
                                           QString::fromLatin1(kNmInterface), &nmOk);
    if (!nmOk) {
        return {
            {QStringLiteral("available"), false},
            {QStringLiteral("hostname"), QHostInfo::localHostName()},
            {QStringLiteral("device"), QString()},
            {QStringLiteral("mac"), QString()},
            {QStringLiteral("permMac"), QString()},
            {QStringLiteral("autoconnect"), true},
            {QStringLiteral("known"), QVariantList{}},
        };
    }

    const WifiDeviceInfo wdev = findPrimaryWifiDevice(conn, service);
    QString hostname = dbusGetProp(conn, service, QString::fromLatin1(kNmSettingsPath),
                                   QString::fromLatin1(kNmSettingsInterface),
                                   QStringLiteral("Hostname")).toString();
    if (hostname.isEmpty())
        hostname = QHostInfo::localHostName();

    QSet<QString> activeUuids;
    QSet<QString> activePaths;
    for (const ActiveConInfo &ac : listActiveConnections(conn, service, nmProps)) {
        if (ac.state == kNmActiveStateActivated) {
            if (!ac.uuid.isEmpty())
                activeUuids.insert(ac.uuid);
            if (!ac.conPath.isEmpty())
                activePaths.insert(ac.conPath);
        }
    }

    QVariantList known;
    for (const QDBusObjectPath &cp : listConnectionPaths(conn, service)) {
        bool ok = false;
        const NMSettingsMap settings = getConnectionSettings(conn, service, cp.path(), &ok);
        if (!ok)
            continue;
        const QVariantMap con = settings.value(QStringLiteral("connection"));
        if (con.value(QStringLiteral("type")).toString() != QLatin1String("802-11-wireless"))
            continue;

        const QString name = con.value(QStringLiteral("id")).toString();
        const QString uuid = con.value(QStringLiteral("uuid")).toString();
        const QString ssid = decodedSsid(settings);
        const QVariantMap sec = settings.value(QStringLiteral("802-11-wireless-security"));
        const QString keyMgmt = sec.value(QStringLiteral("key-mgmt")).toString();
        const bool active = activeUuids.contains(uuid) || activePaths.contains(cp.path());

        known.append(QVariantMap{
            {QStringLiteral("name"), name},
            {QStringLiteral("ssid"), ssid},
            {QStringLiteral("uuid"), uuid},
            {QStringLiteral("security"), NetworkBridge::securityLabel(keyMgmt)},
            {QStringLiteral("keyMgmt"), keyMgmt},
            {QStringLiteral("autoconnect"), settingAutoconnect(settings)},
            {QStringLiteral("active"), active},
            {QStringLiteral("secure"), !keyMgmt.isEmpty()},
            {QStringLiteral("metered"), con.value(QStringLiteral("metered")).toInt()},
            {QStringLiteral("lastused"), con.value(QStringLiteral("timestamp")).toLongLong()},
        });
    }

    std::sort(known.begin(), known.end(), [](const QVariant &a, const QVariant &b) {
        return a.toMap().value(QStringLiteral("name")).toString().compare(
                   b.toMap().value(QStringLiteral("name")).toString(), Qt::CaseInsensitive) < 0;
    });

    return {
        {QStringLiteral("available"), true},
        {QStringLiteral("hostname"), hostname},
        {QStringLiteral("device"), wdev.interface},
        {QStringLiteral("mac"), wdev.hwMac},
        {QStringLiteral("permMac"), wdev.permMac},
        {QStringLiteral("autoconnect"), wdev.autoconnect},
        {QStringLiteral("known"), known},
    };
}

QVariantMap queryWifiDetailsOnBus(const QDBusConnection &conn, const QString &service,
                                  const QString &ssidQuery)
{
    ensureMetaTypesRegistered();

    bool nmOk = false;
    const QVariantMap nmProps = dbusGetAll(conn, service, QString::fromLatin1(kNmPath),
                                           QString::fromLatin1(kNmInterface), &nmOk);
    if (!nmOk) {
        return {
            {QStringLiteral("available"), false},
            {QStringLiteral("found"), false},
        };
    }

    if (ssidQuery.trimmed().isEmpty()) {
        return {
            {QStringLiteral("available"), true},
            {QStringLiteral("found"), false},
        };
    }

    const MatchedConnection matched = findConnection(conn, service, ssidQuery,
                                                     QStringLiteral("802-11-wireless"));
    if (matched.path.isEmpty()) {
        return {
            {QStringLiteral("available"), true},
            {QStringLiteral("found"), false},
        };
    }

    const QVariantMap con = matched.settings.value(QStringLiteral("connection"));
    const QVariantMap wireless = matched.settings.value(QStringLiteral("802-11-wireless"));
    const QVariantMap sec = matched.settings.value(QStringLiteral("802-11-wireless-security"));
    const QVariantMap ipv4 = matched.settings.value(QStringLiteral("ipv4"));
    const QVariantMap ipv6 = matched.settings.value(QStringLiteral("ipv6"));
    const QVariantMap proxy = matched.settings.value(QStringLiteral("proxy"));

    const QString name = con.value(QStringLiteral("id")).toString();
    const QString uuid = con.value(QStringLiteral("uuid")).toString();
    const QString ssid = decodedSsid(matched.settings);
    const QString keyMgmt = sec.value(QStringLiteral("key-mgmt")).toString();
    const int metered = con.value(QStringLiteral("metered")).toInt();

    QString clonedMac = wireless.value(QStringLiteral("assigned-mac-address")).toString();
    if (clonedMac.isEmpty() && wireless.contains(QStringLiteral("cloned-mac-address"))) {
        const QVariant rawMac = wireless.value(QStringLiteral("cloned-mac-address"));
        if (rawMac.typeId() == QMetaType::QString)
            clonedMac = rawMac.toString();
        else
            clonedMac = formatMacBytes(extractByteArray(rawMac));
    }

    const int proxyMethodCode = proxy.value(QStringLiteral("method")).toInt();
    const QString proxyMethod = proxyMethodCode == 1 ? QStringLiteral("auto") : QStringLiteral("none");

    const WifiDeviceInfo wdev = findPrimaryWifiDevice(conn, service);
    QString hwMac = !wdev.permMac.isEmpty() ? wdev.permMac : wdev.hwMac;
    QString activeMac = wdev.hwMac;
    if (NetworkBridge::isValidIfname(wdev.interface)) {
        const QString sysMac = readTrimmedFile(
            QStringLiteral("/sys/class/net/%1/address").arg(wdev.interface));
        if (activeMac.isEmpty())
            activeMac = sysMac;
        if (hwMac.isEmpty())
            hwMac = sysMac;
    }

    bool active = false;
    QString activeDevice;
    Ip4Details ip4;
    Ip6Details ip6;
    quint32 speed = 0;
    int signal = 0;

    for (const ActiveConInfo &ac : listActiveConnections(conn, service, nmProps)) {
        if (ac.state != kNmActiveStateActivated)
            continue;
        if (ac.conPath != matched.path && (uuid.isEmpty() || ac.uuid != uuid))
            continue;
        active = true;
        ip4 = readIp4Config(conn, service, ac.ip4ConfigPath);
        ip6 = readIp6Config(conn, service, ac.ip6ConfigPath);
        if (!ac.devicePaths.isEmpty()) {
            const QString devPath = ac.devicePaths.first();
            const QVariantMap devProps = dbusGetAll(conn, service, devPath,
                                                    QString::fromLatin1(kNmDeviceInterface));
            activeDevice = devProps.value(QStringLiteral("Interface")).toString();
            const QString devHw = devProps.value(QStringLiteral("HwAddress")).toString();
            if (!devHw.isEmpty())
                activeMac = devHw;
            const QVariantMap wlProps = dbusGetAll(conn, service, devPath,
                                                   QString::fromLatin1(kNmWirelessInterface));
            const QString devPerm = wlProps.value(QStringLiteral("PermHwAddress")).toString();
            if (!devPerm.isEmpty())
                hwMac = devPerm;
            speed = wlProps.value(QStringLiteral("Bitrate")).toUInt();
            const QString apPath = wlProps.value(QStringLiteral("ActiveAccessPoint")).value<QDBusObjectPath>().path();
            if (isValidObjectPath(apPath)) {
                signal = dbusGetProp(conn, service, apPath,
                                     QString::fromLatin1(kNmAccessPointInterface),
                                     QStringLiteral("Strength")).toInt();
            }
            if (ip4.addresses.isEmpty()) {
                const QString devIp4Path = devProps.value(QStringLiteral("Ip4Config")).value<QDBusObjectPath>().path();
                ip4 = readIp4Config(conn, service, devIp4Path);
            }
            if (ip6.addresses.isEmpty()) {
                const QString devIp6Path = devProps.value(QStringLiteral("Ip6Config")).value<QDBusObjectPath>().path();
                ip6 = readIp6Config(conn, service, devIp6Path);
            }
        }
        break;
    }

    const QStringList cfgIpv4Addrs = configuredIpv4Addresses(ipv4);
    QString ipv4MaskCfg;
    if (!cfgIpv4Addrs.isEmpty()) {
        const QString first = cfgIpv4Addrs.first();
        const int slash = first.indexOf(QLatin1Char('/'));
        if (slash > 0) {
            bool pOk = false;
            const int prefix = first.mid(slash + 1).toInt(&pOk);
            if (pOk && prefix >= 0 && prefix <= 32)
                ipv4MaskCfg = NetworkBridge::prefixToMask(prefix);
        }
    }

    return {
        {QStringLiteral("available"), true},
        {QStringLiteral("found"), true},
        {QStringLiteral("name"), name},
        {QStringLiteral("uuid"), uuid},
        {QStringLiteral("ssid"), ssid},
        {QStringLiteral("active"), active},
        {QStringLiteral("device"), activeDevice},
        {QStringLiteral("autoconnect"), settingAutoconnect(matched.settings)},
        {QStringLiteral("lastused"), con.value(QStringLiteral("timestamp")).toLongLong()},
        {QStringLiteral("security"), keyMgmt},
        {QStringLiteral("securityLabel"), NetworkBridge::securityLabel(keyMgmt)},
        {QStringLiteral("metered"), metered},
        {QStringLiteral("lowDataMode"), metered == 1},
        {QStringLiteral("clonedMac"), clonedMac},
        {QStringLiteral("mtu"), wireless.value(QStringLiteral("mtu")).toInt()},
        {QStringLiteral("ipv4Method"), ipv4.contains(QStringLiteral("method"))
                                           ? ipv4.value(QStringLiteral("method")).toString()
                                           : QStringLiteral("auto")},
        {QStringLiteral("ipv4Addresses"), cfgIpv4Addrs},
        {QStringLiteral("ipv4MaskCfg"), ipv4MaskCfg},
        {QStringLiteral("ipv4GatewayCfg"), ipv4.value(QStringLiteral("gateway")).toString()},
        {QStringLiteral("ipv4DhcpClientId"), ipv4.value(QStringLiteral("dhcp-client-id")).toString()},
        {QStringLiteral("ipv4DnsCfg"), configuredIpv4Dns(ipv4)},
        {QStringLiteral("ipv4DnsSearchCfg"), ipv4.value(QStringLiteral("dns-search")).toStringList()},
        {QStringLiteral("ipv4IgnoreAutoDns"), ipv4.value(QStringLiteral("ignore-auto-dns")).toBool()},
        {QStringLiteral("ipv6Method"), ipv6.contains(QStringLiteral("method"))
                                           ? ipv6.value(QStringLiteral("method")).toString()
                                           : QStringLiteral("auto")},
        {QStringLiteral("proxyMethod"), proxyMethod},
        {QStringLiteral("proxyPacUrl"), proxy.value(QStringLiteral("pac-url")).toString()},
        {QStringLiteral("hwMac"), hwMac},
        {QStringLiteral("activeMac"), activeMac},
        {QStringLiteral("liveIpv4"), ip4.firstIp},
        {QStringLiteral("livePrefix"), ip4.firstPrefix},
        {QStringLiteral("liveMask"), ip4.firstIp.isEmpty() ? QString() : NetworkBridge::prefixToMask(ip4.firstPrefix)},
        {QStringLiteral("ip4Addresses"), ip4.addresses},
        {QStringLiteral("ip4Gateway"), ip4.gateway},
        {QStringLiteral("ip4Dns"), ip4.dns},
        {QStringLiteral("ip4Domains"), ip4.domains},
        {QStringLiteral("ip6Addresses"), ip6.addresses},
        {QStringLiteral("ip6Gateway"), ip6.gateway},
        {QStringLiteral("speed"), static_cast<int>(speed)},
        {QStringLiteral("signal"), signal},
    };
}

QVariantMap queryVpnDetailsOnBus(const QDBusConnection &conn, const QString &service,
                                 const QString &nameOrUuid)
{
    ensureMetaTypesRegistered();

    bool nmOk = false;
    const QVariantMap nmProps = dbusGetAll(conn, service, QString::fromLatin1(kNmPath),
                                           QString::fromLatin1(kNmInterface), &nmOk);
    if (!nmOk) {
        return {
            {QStringLiteral("available"), false},
            {QStringLiteral("found"), false},
        };
    }

    if (nameOrUuid.trimmed().isEmpty()) {
        return {
            {QStringLiteral("available"), true},
            {QStringLiteral("found"), false},
        };
    }

    const MatchedConnection matched = findConnection(conn, service, nameOrUuid);
    if (matched.path.isEmpty()) {
        return {
            {QStringLiteral("available"), true},
            {QStringLiteral("found"), false},
        };
    }

    const QVariantMap con = matched.settings.value(QStringLiteral("connection"));
    const QVariantMap vpn = matched.settings.value(QStringLiteral("vpn"));
    const QVariantMap wg = matched.settings.value(QStringLiteral("wireguard"));
    const QVariantMap ipv4 = matched.settings.value(QStringLiteral("ipv4"));
    const QVariantMap ipv6 = matched.settings.value(QStringLiteral("ipv6"));

    const QString name = con.value(QStringLiteral("id")).toString();
    const QString uuid = con.value(QStringLiteral("uuid")).toString();
    const QString type = con.value(QStringLiteral("type")).toString();
    const QString serviceType = vpn.value(QStringLiteral("service-type")).toString();

    QVariantMap vpnDataMap;
    QString remote;
    QStringList endpoints;

    if (type == QLatin1String("vpn")) {
        const NMStringMap data = extractStringMap(vpn.value(QStringLiteral("data")));
        for (auto it = data.cbegin(); it != data.cend(); ++it)
            vpnDataMap.insert(it.key(), it.value());
        remote = data.value(QStringLiteral("remote")).trimmed();
        if (remote.isEmpty())
            remote = data.value(QStringLiteral("gateway")).trimmed();
        if (remote.isEmpty())
            remote = data.value(QStringLiteral("address")).trimmed();
        if (!remote.isEmpty())
            endpoints.append(remote);
    } else if (type == QLatin1String("wireguard")) {
        const NMVariantMapList peers = extractVariantMapList(wg.value(QStringLiteral("peers")));
        for (const QVariantMap &peer : peers) {
            const QString ep = peer.value(QStringLiteral("endpoint")).toString();
            if (!ep.isEmpty() && !endpoints.contains(ep))
                endpoints.append(ep);
        }
        if (!endpoints.isEmpty())
            remote = endpoints.first();
    }

    bool active = false;
    QString device = con.value(QStringLiteral("interface-name")).toString();
    QString ip;
    QStringList addresses = configuredIpv4Addresses(ipv4);
    for (const QString &addr6 : configuredIpv6Addresses(ipv6)) {
        if (!addresses.contains(addr6))
            addresses.append(addr6);
    }
    QStringList dns = configuredIpv4Dns(ipv4);
    for (const QString &dns6 : configuredIpv6Dns(ipv6)) {
        if (!dns.contains(dns6))
            dns.append(dns6);
    }

    for (const ActiveConInfo &ac : listActiveConnections(conn, service, nmProps)) {
        if (ac.state != kNmActiveStateActivated)
            continue;
        if (ac.conPath != matched.path && (uuid.isEmpty() || ac.uuid != uuid))
            continue;
        active = true;
        Ip4Details ip4 = readIp4Config(conn, service, ac.ip4ConfigPath);
        Ip6Details ip6 = readIp6Config(conn, service, ac.ip6ConfigPath);
        if (!ac.devicePaths.isEmpty()) {
            const QVariantMap dProps = dbusGetAll(conn, service, ac.devicePaths.first(),
                                                  QString::fromLatin1(kNmDeviceInterface));
            const QString iface = dProps.value(QStringLiteral("Interface")).toString();
            if (!iface.isEmpty())
                device = iface;
            if (ip4.addresses.isEmpty() && ip4.dns.isEmpty()) {
                const QString devIp4 = dProps.value(QStringLiteral("Ip4Config")).value<QDBusObjectPath>().path();
                ip4 = readIp4Config(conn, service, devIp4);
            }
            if (ip6.addresses.isEmpty() && ip6.dns.isEmpty()) {
                const QString devIp6 = dProps.value(QStringLiteral("Ip6Config")).value<QDBusObjectPath>().path();
                ip6 = readIp6Config(conn, service, devIp6);
            }
        }
        ip = ip4.firstIp;
        if (!ip4.addresses.isEmpty() || !ip6.addresses.isEmpty()) {
            addresses = ip4.addresses;
            for (const QString &addr6 : ip6.addresses) {
                if (!addresses.contains(addr6))
                    addresses.append(addr6);
            }
        }
        QStringList liveDns = ip4.dns;
        for (const QString &dns6 : ip6.dns) {
            if (!liveDns.contains(dns6))
                liveDns.append(dns6);
        }
        if (!liveDns.isEmpty())
            dns = liveDns;
        break;
    }

    return {
        {QStringLiteral("available"), true},
        {QStringLiteral("found"), true},
        {QStringLiteral("name"), name},
        {QStringLiteral("uuid"), uuid},
        {QStringLiteral("type"), type},
        {QStringLiteral("serviceType"), serviceType},
        {QStringLiteral("autoconnect"), settingAutoconnect(matched.settings)},
        {QStringLiteral("lastused"), con.value(QStringLiteral("timestamp")).toLongLong()},
        {QStringLiteral("active"), active},
        {QStringLiteral("remote"), remote},
        {QStringLiteral("endpoints"), endpoints},
        {QStringLiteral("device"), device},
        {QStringLiteral("ip"), ip},
        {QStringLiteral("addresses"), addresses},
        {QStringLiteral("dns"), dns},
        {QStringLiteral("vpnData"), vpnDataMap},
    };
}

QVariantMap queryBtInfoOnBus(const QDBusConnection &conn, const QString &service,
                             const QString &wantedMac)
{
    ensureMetaTypesRegistered();

    if (!conn.isConnected()) {
        return {
            {QStringLiteral("available"), false},
            {QStringLiteral("found"), false},
        };
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, QStringLiteral("/"), QString::fromLatin1(kObjectManagerInterface),
        QStringLiteral("GetManagedObjects"));
    const QDBusMessage reply = conn.call(msg, QDBus::Block, kQueryTimeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        return {
            {QStringLiteral("available"), false},
            {QStringLiteral("found"), false},
        };
    }

    const NMManagedObjectsMap objects = demarshalManagedObjects(reply.arguments().at(0));
    for (auto it = objects.cbegin(); it != objects.cend(); ++it) {
        const NMSettingsMap &ifaces = it.value();
        if (!ifaces.contains(QString::fromLatin1(kBluezDeviceInterface)))
            continue;
        const QVariantMap dev = demarshalMap(ifaces.value(QString::fromLatin1(kBluezDeviceInterface)));
        const QString addr = dev.value(QStringLiteral("Address")).toString().toUpper();
        if (addr != wantedMac)
            continue;

        int battery = -1;
        if (ifaces.contains(QString::fromLatin1(kBluezBatteryInterface))) {
            const QVariantMap bat = demarshalMap(ifaces.value(QString::fromLatin1(kBluezBatteryInterface)));
            if (bat.contains(QStringLiteral("Percentage")))
                battery = bat.value(QStringLiteral("Percentage")).toInt();
        }
        const bool hasRssi = dev.contains(QStringLiteral("RSSI"));
        const int rssi = hasRssi ? dev.value(QStringLiteral("RSSI")).toInt() : 0;

        return {
            {QStringLiteral("available"), true},
            {QStringLiteral("found"), true},
            {QStringLiteral("mac"), dev.value(QStringLiteral("Address")).toString()},
            {QStringLiteral("name"), dev.value(QStringLiteral("Name")).toString()},
            {QStringLiteral("alias"), dev.value(QStringLiteral("Alias")).toString()},
            {QStringLiteral("paired"), dev.value(QStringLiteral("Paired")).toBool()},
            {QStringLiteral("trusted"), dev.value(QStringLiteral("Trusted")).toBool()},
            {QStringLiteral("connected"), dev.value(QStringLiteral("Connected")).toBool()},
            {QStringLiteral("blocked"), dev.value(QStringLiteral("Blocked")).toBool()},
            {QStringLiteral("icon"), dev.value(QStringLiteral("Icon")).toString()},
            {QStringLiteral("modalias"), dev.value(QStringLiteral("Modalias")).toString()},
            {QStringLiteral("battery"), battery},
            {QStringLiteral("rssi"), rssi},
            {QStringLiteral("hasRssi"), hasRssi},
            {QStringLiteral("path"), it.key().path()},
        };
    }

    return {
        {QStringLiteral("available"), true},
        {QStringLiteral("found"), false},
    };
}

} // namespace

NetworkBridge::NetworkBridge(QObject *parent)
    : QObject(parent)
{
    m_apDebounceTimer = new QTimer(this);
    m_apDebounceTimer->setSingleShot(true);
    m_apDebounceTimer->setInterval(kApDebounceMs);
    connect(m_apDebounceTimer, &QTimer::timeout, this, &NetworkBridge::wifiAccessPointsChanged);
}

bool NetworkBridge::available() const
{
    if (!m_availableChecked) {
        m_availableChecked = true;
        QDBusConnection conn = networkBus();
        if (conn.isConnected()) {
            QDBusMessage msg = QDBusMessage::createMethodCall(
                QString::fromLatin1(kDBusService), QString::fromLatin1(kDBusPath),
                QString::fromLatin1(kDBusInterface), QStringLiteral("NameHasOwner"));
            msg << nmServiceName();
            const QDBusMessage reply = conn.call(msg, QDBus::Block, 1000);
            if (reply.type() == QDBusMessage::ReplyMessage)
                m_available = reply.arguments().value(0).toBool();
        }
    }
    return m_available;
}

void NetworkBridge::ensureNmSubscribed()
{
    ensureMetaTypesRegistered();
    if (m_nmSubscribed)
        return;

    QDBusConnection conn = networkBus();
    if (!conn.isConnected())
        return;

    const QString service = nmServiceName();
    conn.connect(service, QString::fromLatin1(kNmPath),
                 QString::fromLatin1(kNmInterface), QStringLiteral("StateChanged"),
                 this, SLOT(onNmStateChanged(uint)));
    conn.connect(service, QString::fromLatin1(kNmPath),
                 QString::fromLatin1(kNmInterface), QStringLiteral("DeviceAdded"),
                 this, SLOT(onNmDeviceChanged(QDBusObjectPath)));
    conn.connect(service, QString::fromLatin1(kNmPath),
                 QString::fromLatin1(kNmInterface), QStringLiteral("DeviceRemoved"),
                 this, SLOT(onNmDeviceChanged(QDBusObjectPath)));
    conn.connect(service, QString::fromLatin1(kNmPath),
                 QString::fromLatin1(kPropsInterface), QStringLiteral("PropertiesChanged"),
                 this, SLOT(onNmPropertiesChanged(QString, QVariantMap, QStringList)));
    conn.connect(service, QString::fromLatin1(kNmSettingsPath),
                 QString::fromLatin1(kNmSettingsInterface), QStringLiteral("NewConnection"),
                 this, SLOT(onNmConnectionChanged(QDBusObjectPath)));
    conn.connect(service, QString::fromLatin1(kNmSettingsPath),
                 QString::fromLatin1(kNmSettingsInterface), QStringLiteral("ConnectionRemoved"),
                 this, SLOT(onNmConnectionChanged(QDBusObjectPath)));
    conn.connect(service, QString(),
                 QString::fromLatin1(kNmConnectionInterface), QStringLiteral("Updated"),
                 this, SLOT(onNmConnectionUpdated()));
    conn.connect(service, QString(),
                 QString::fromLatin1(kNmWirelessInterface), QStringLiteral("AccessPointAdded"),
                 this, SLOT(onNmAccessPointChanged(QDBusObjectPath)));
    conn.connect(service, QString(),
                 QString::fromLatin1(kNmWirelessInterface), QStringLiteral("AccessPointRemoved"),
                 this, SLOT(onNmAccessPointChanged(QDBusObjectPath)));
    m_nmSubscribed = true;
}

void NetworkBridge::ensureBluezSubscribed()
{
    ensureMetaTypesRegistered();
    if (m_bluezSubscribed)
        return;

    QDBusConnection conn = networkBus();
    if (!conn.isConnected())
        return;

    const QString service = bluezServiceName();
    conn.connect(service, QString(), QString::fromLatin1(kPropsInterface),
                 QStringLiteral("PropertiesChanged"),
                 this, SLOT(onBluezPropertiesChanged(QString, QVariantMap, QStringList)));
    conn.connect(service, QStringLiteral("/"), QString::fromLatin1(kObjectManagerInterface),
                 QStringLiteral("InterfacesAdded"),
                 this, SLOT(onBluezObjectManagerSignal(QDBusMessage)));
    conn.connect(service, QStringLiteral("/"), QString::fromLatin1(kObjectManagerInterface),
                 QStringLiteral("InterfacesRemoved"),
                 this, SLOT(onBluezObjectManagerSignal(QDBusMessage)));
    m_bluezSubscribed = true;
}

void NetworkBridge::onNmStateChanged(uint) { emit networkChanged(); }
void NetworkBridge::onNmDeviceChanged(const QDBusObjectPath &) { emit networkChanged(); }
void NetworkBridge::onNmConnectionChanged(const QDBusObjectPath &) { emit networkChanged(); }
void NetworkBridge::onNmConnectionUpdated() { emit networkChanged(); }
void NetworkBridge::onNmAccessPointChanged(const QDBusObjectPath &) { scheduleWifiAccessPointsChanged(); }

void NetworkBridge::scheduleWifiAccessPointsChanged()
{
    if (m_apDebounceTimer && !m_apDebounceTimer->isActive())
        m_apDebounceTimer->start();
}

void NetworkBridge::onNmPropertiesChanged(const QString &interface,
                                          const QVariantMap &changed,
                                          const QStringList &invalidated)
{
    Q_UNUSED(interface);
    if (!changed.isEmpty() || !invalidated.isEmpty())
        emit networkChanged();
}

void NetworkBridge::onBluezPropertiesChanged(const QString &interface,
                                             const QVariantMap &changed,
                                             const QStringList &invalidated)
{
    if (interface != QLatin1String(kBluezDeviceInterface)
        && interface != QLatin1String(kBluezBatteryInterface)) {
        return;
    }
    if (changed.size() == 1 && changed.contains(QStringLiteral("RSSI")) && invalidated.isEmpty())
        return;
    if (!changed.isEmpty() || !invalidated.isEmpty())
        emit bluetoothChanged();
}

void NetworkBridge::onBluezObjectManagerSignal(const QDBusMessage &)
{
    emit bluetoothChanged();
}

QString NetworkBridge::prefixToMask(int prefix)
{
    if (prefix < 0 || prefix > 32)
        return {};
    const quint32 mask = prefix == 0 ? 0u : (~0u << (32 - prefix));
    return QHostAddress(mask).toString();
}

int NetworkBridge::maskToPrefix(const QString &mask, bool *ok)
{
    QHostAddress addr;
    if (!addr.setAddress(mask.trimmed()) || addr.protocol() != QAbstractSocket::IPv4Protocol) {
        if (ok)
            *ok = false;
        return 24;
    }
    const quint32 val = addr.toIPv4Address();
    // Verify contiguous leading 1-bits followed by 0-bits.
    const quint32 inv = ~val;
    if ((inv & (inv + 1u)) != 0u) {
        if (ok)
            *ok = false;
        return 24;
    }
    int bits = 0;
    for (int i = 31; i >= 0; --i) {
        if ((val & (1u << i)) != 0u)
            ++bits;
        else
            break;
    }
    if (ok)
        *ok = true;
    return bits;
}

QString NetworkBridge::securityLabel(const QString &keyMgmt)
{
    if (keyMgmt.isEmpty())
        return QStringLiteral("Open");
    if (keyMgmt == QLatin1String("sae"))
        return QStringLiteral("WPA3 Personal");
    if (keyMgmt == QLatin1String("wpa-psk"))
        return QStringLiteral("WPA2 Personal");
    if (keyMgmt == QLatin1String("wpa-eap") || keyMgmt == QLatin1String("wpa-eap-suite-b-192"))
        return QStringLiteral("WPA Enterprise");
    if (keyMgmt == QLatin1String("owe"))
        return QStringLiteral("Enhanced Open (OWE)");
    if (keyMgmt == QLatin1String("none"))
        return QStringLiteral("WEP");
    return keyMgmt;
}

QString NetworkBridge::apSecurityLabel(quint32 flags, quint32 wpaFlags, quint32 rsnFlags)
{
    if ((rsnFlags & kNmApSecKeyMgmtSae) != 0u)
        return QStringLiteral("WPA3 Personal");
    if ((rsnFlags & (kNmApSecKeyMgmt8021x | kNmApSecKeyMgmtEapSuiteB192)) != 0u
        || (wpaFlags & kNmApSecKeyMgmt8021x) != 0u) {
        return QStringLiteral("WPA Enterprise");
    }
    if ((rsnFlags & kNmApSecKeyMgmtPsk) != 0u)
        return QStringLiteral("WPA2 Personal");
    if ((wpaFlags & kNmApSecKeyMgmtPsk) != 0u)
        return QStringLiteral("WPA Personal");
    if ((rsnFlags & (kNmApSecKeyMgmtOwe | kNmApSecKeyMgmtOweTm)) != 0u)
        return QStringLiteral("OWE");
    if (rsnFlags != 0u)
        return QStringLiteral("WPA2 Personal");
    if (wpaFlags != 0u)
        return QStringLiteral("WPA Personal");
    if ((flags & kNmApFlagsPrivacy) != 0u)
        return QStringLiteral("WEP");
    return QStringLiteral("Open");
}

QString NetworkBridge::ipv4FromNetworkOrder(quint32 addr)
{
    if (addr == 0)
        return {};
    return QHostAddress(ntohl(addr)).toString();
}

quint32 NetworkBridge::ipv4ToNetworkOrder(const QString &addr, bool *ok)
{
    QHostAddress host;
    if (!host.setAddress(addr.trimmed()) || host.protocol() != QAbstractSocket::IPv4Protocol) {
        if (ok)
            *ok = false;
        return 0;
    }
    if (ok)
        *ok = true;
    return htonl(host.toIPv4Address());
}

bool NetworkBridge::isValidMac(const QString &mac)
{
    if (mac.size() != 17)
        return false;
    for (int i = 0; i < 17; ++i) {
        const char16_t ch = mac.at(i).unicode();
        if ((i + 1) % 3 == 0) {
            if (ch != ':')
                return false;
        } else {
            const bool isHex = (ch >= '0' && ch <= '9')
                || (ch >= 'A' && ch <= 'F')
                || (ch >= 'a' && ch <= 'f');
            if (!isHex)
                return false;
        }
    }
    return true;
}

bool NetworkBridge::isValidIfname(const QString &ifname)
{
    if (ifname.isEmpty() || ifname.size() > 15)
        return false;
    if (ifname == QLatin1String(".") || ifname == QLatin1String(".."))
        return false;
    for (const QChar c : ifname) {
        const char16_t ch = c.unicode();
        const bool ok = (ch >= 'A' && ch <= 'Z')
            || (ch >= 'a' && ch <= 'z')
            || (ch >= '0' && ch <= '9')
            || ch == '_' || ch == '.' || ch == ':' || ch == '-';
        if (!ok)
            return false;
    }
    return true;
}

bool NetworkBridge::isValidPacUrl(const QString &url)
{
    if (url.isEmpty() || url.size() > 2048 || LerpDBus::hasControlChars(url))
        return false;
    const QUrl parsed(url, QUrl::StrictMode);
    if (!parsed.isValid())
        return false;
    const QString scheme = parsed.scheme().toLower();
    if (scheme != QLatin1String("http") && scheme != QLatin1String("https"))
        return false;
    if (parsed.host().isEmpty())
        return false;
    return true;
}

bool NetworkBridge::isValidWifiSsid(const QString &ssid)
{
    if (ssid.isEmpty() || LerpDBus::hasControlChars(ssid))
        return false;
    const QByteArray utf8 = ssid.toUtf8();
    return utf8.size() >= 1 && utf8.size() <= 32;
}

bool NetworkBridge::isValidWifiPassphrase(const QString &password)
{
    if (password.isEmpty() || LerpDBus::hasControlChars(password))
        return false;
    const qsizetype len = password.size();
    if (len == 64) {
        for (const QChar c : password) {
            const char16_t u = c.unicode();
            const bool isHex = (u >= '0' && u <= '9')
                || (u >= 'a' && u <= 'f')
                || (u >= 'A' && u <= 'F');
            if (!isHex)
                return false;
        }
        return true;
    }
    if (len < 8 || len > 63)
        return false;
    for (const QChar c : password) {
        const char16_t u = c.unicode();
        if (u < 0x20 || u > 0x7e)
            return false;
    }
    return true;
}

bool NetworkBridge::isValidSaePassphrase(const QString &password)
{
    if (password.isEmpty() || LerpDBus::hasControlChars(password))
        return false;
    const QByteArray utf8 = password.toUtf8();
    return !utf8.isEmpty() && utf8.size() <= 256;
}

QVariantMap NetworkBridge::wifiState()
{
    ensureNmSubscribed();
    return queryWifiStateOnBus(networkBus(), nmServiceName());
}

void NetworkBridge::refreshWifiState()
{
    ensureNmSubscribed();
    const QDBusConnection::BusType busType = networkBusType();
    const QString service = nmServiceName();
    m_async.run(
        QStringLiteral("wifiState"),
        [busType, service]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-nm-wifistate");
            return queryWifiStateOnBus(scoped.connection(), service);
        },
        [this](QVariantMap state) {
            emit wifiStateReady(state);
        });
}

QVariantMap NetworkBridge::wifiAdvanced()
{
    ensureNmSubscribed();
    return queryWifiAdvancedOnBus(networkBus(), nmServiceName());
}

void NetworkBridge::refreshWifiAdvanced()
{
    ensureNmSubscribed();
    const QDBusConnection::BusType busType = networkBusType();
    const QString service = nmServiceName();
    m_async.run(
        QStringLiteral("wifiAdvanced"),
        [busType, service]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-nm-wifiadv");
            return queryWifiAdvancedOnBus(scoped.connection(), service);
        },
        [this](QVariantMap info) {
            emit wifiAdvancedReady(info);
        });
}

QVariantMap NetworkBridge::wifiDetails(const QString &ssidQuery)
{
    ensureNmSubscribed();
    return queryWifiDetailsOnBus(networkBus(), nmServiceName(), ssidQuery);
}

void NetworkBridge::refreshWifiDetails(const QString &ssid)
{
    ensureNmSubscribed();
    const QDBusConnection::BusType busType = networkBusType();
    const QString service = nmServiceName();
    m_async.run(
        QStringLiteral("wifiDetails"),
        [busType, service, ssid]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-nm-wifidetails");
            return queryWifiDetailsOnBus(scoped.connection(), service, ssid);
        },
        [this, ssid](QVariantMap info) {
            emit wifiDetailsReady(ssid, info);
        });
}

QVariantList NetworkBridge::wifiAccessPoints()
{
    ensureNmSubscribed();
    const QVariantList out = queryWifiAccessPointsOnBus(networkBus(), nmServiceName());
    m_wifiModel->update(out);
    return out;
}

void NetworkBridge::refreshWifiAccessPoints()
{
    ensureNmSubscribed();
    const QDBusConnection::BusType busType = networkBusType();
    const QString service = nmServiceName();
    m_async.run(
        QStringLiteral("wifiAccessPoints"),
        [busType, service]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-nm-aps");
            return queryWifiAccessPointsOnBus(scoped.connection(), service);
        },
        [this](QVariantList aps) {
            m_wifiModel->update(aps);
            emit wifiAccessPointsReady(aps);
        });
}

QVariantList NetworkBridge::services()
{
    ensureNmSubscribed();
    const QVariantList out = queryServicesOnBus(networkBus(), nmServiceName());
    m_servicesModel->update(out);
    return out;
}

void NetworkBridge::refreshServices()
{
    ensureNmSubscribed();
    const QDBusConnection::BusType busType = networkBusType();
    const QString service = nmServiceName();
    m_async.run(
        QStringLiteral("services"),
        [busType, service]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-nm-services");
            return queryServicesOnBus(scoped.connection(), service);
        },
        [this](QVariantList result) {
            m_servicesModel->update(result);
            emit servicesReady(result);
        });
}

QVariantList NetworkBridge::vpnList()
{
    ensureNmSubscribed();
    const QVariantList out = queryVpnListOnBus(networkBus(), nmServiceName());
    m_vpnModel->update(out);
    return out;
}

void NetworkBridge::refreshVpnList()
{
    ensureNmSubscribed();
    const QDBusConnection::BusType busType = networkBusType();
    const QString service = nmServiceName();
    m_async.run(
        QStringLiteral("vpnList"),
        [busType, service]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-nm-vpns");
            return queryVpnListOnBus(scoped.connection(), service);
        },
        [this](QVariantList vpns) {
            m_vpnModel->update(vpns);
            emit vpnListReady(vpns);
        });
}

void NetworkBridge::cancelPending()
{
    m_async.cancelAll();
}

QVariantMap NetworkBridge::vpnDetails(const QString &nameOrUuid)
{
    ensureNmSubscribed();
    return queryVpnDetailsOnBus(networkBus(), nmServiceName(), nameOrUuid);
}

void NetworkBridge::refreshVpnDetails(const QString &nameOrUuid)
{
    ensureNmSubscribed();
    const QDBusConnection::BusType busType = networkBusType();
    const QString service = nmServiceName();
    m_async.run(
        QStringLiteral("vpnDetails"),
        [busType, service, nameOrUuid]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-nm-vpndetails");
            return queryVpnDetailsOnBus(scoped.connection(), service, nameOrUuid);
        },
        [this, nameOrUuid](QVariantMap info) {
            emit vpnDetailsReady(nameOrUuid, info);
        });
}

QVariantMap NetworkBridge::btInfo(const QString &mac)
{
    const QString wanted = mac.trimmed().toUpper();
    if (!isValidMac(wanted)) {
        return {
            {QStringLiteral("available"), false},
            {QStringLiteral("found"), false},
        };
    }

    ensureBluezSubscribed();
    return queryBtInfoOnBus(networkBus(), bluezServiceName(), wanted);
}

void NetworkBridge::refreshBtInfo(const QString &mac)
{
    const QString wanted = mac.trimmed().toUpper();
    const bool validMac = isValidMac(wanted);
    if (validMac)
        ensureBluezSubscribed();
    const QDBusConnection::BusType busType = networkBusType();
    const QString service = bluezServiceName();
    m_async.run(
        QStringLiteral("btInfo"),
        [busType, service, wanted, validMac]() -> QVariantMap {
            if (!validMac) {
                return {
                    {QStringLiteral("available"), false},
                    {QStringLiteral("found"), false},
                };
            }
            LerpDBus::ScopedConnection scoped(busType, "lerp-bluez-info");
            return queryBtInfoOnBus(scoped.connection(), service, wanted);
        },
        [this, mac](QVariantMap info) {
            emit btInfoReady(mac, info);
        });
}

void NetworkBridge::setWifiEnabled(bool enabled)
{
    ensureNmSubscribed();
    const QString op = QStringLiteral("setWifiEnabled");
    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        nmServiceName(), QString::fromLatin1(kNmPath),
        QString::fromLatin1(kPropsInterface), QStringLiteral("Set"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << QString::fromLatin1(kNmInterface) << QStringLiteral("WirelessEnabled")
        << QVariant::fromValue(QDBusVariant(enabled));

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    emit operationFinished(op, true, QString());
                    emit networkChanged();
                } else {
                    emit operationFinished(
                        op, false,
                        LerpDBus::formatError(QDBusError(reply), QStringLiteral("Failed to toggle Wi-Fi.")));
                }
            });
}

void NetworkBridge::requestWifiScan()
{
    ensureNmSubscribed();
    const QString op = QStringLiteral("requestWifiScan");
    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    const QString service = nmServiceName();
    const WifiDeviceInfo wdev = findPrimaryWifiDevice(conn, service);
    if (!isValidObjectPath(wdev.path)) {
        emit operationFinished(op, false, QStringLiteral("No Wi-Fi device found."));
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, wdev.path,
        QString::fromLatin1(kNmWirelessInterface), QStringLiteral("RequestScan"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << QVariantMap{};

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    emit operationFinished(op, true, QString());
                    scheduleWifiAccessPointsChanged();
                    return;
                }
                const QDBusError err(reply);
                const QString errMsg = err.message();
                const bool scanCooldown =
                    err.name() == QLatin1String("org.freedesktop.NetworkManager.Device.NotAllowed")
                    && (errMsg.contains(QLatin1String("immediately following previous scan"), Qt::CaseInsensitive)
                        || errMsg.contains(QLatin1String("already scanning"), Qt::CaseInsensitive));
                if (scanCooldown) {
                    emit operationFinished(op, true, QString());
                    scheduleWifiAccessPointsChanged();
                } else {
                    emit operationFinished(
                        op, false,
                        LerpDBus::formatError(err, QStringLiteral("Failed to scan for Wi-Fi networks.")));
                }
            });
}

void NetworkBridge::connectWifi(const QString &ssid, const QString &password)
{
    const QString op = QStringLiteral("connectWifi");
    if (!isValidWifiSsid(ssid)) {
        emit operationFinished(op, false, QStringLiteral("Invalid Wi-Fi network name."));
        return;
    }
    if (!password.isEmpty() && LerpDBus::hasControlChars(password)) {
        emit operationFinished(op, false, QStringLiteral("Invalid Wi-Fi passphrase."));
        return;
    }

    ensureNmSubscribed();
    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    const QString service = nmServiceName();
    const WifiDeviceInfo wdev = findPrimaryWifiDevice(conn, service);
    if (!isValidObjectPath(wdev.path)) {
        emit operationFinished(op, false, QStringLiteral("No Wi-Fi device found."));
        return;
    }

    MatchedConnection matched = findConnection(conn, service, ssid,
                                               QStringLiteral("802-11-wireless"));
    if (password.isEmpty() && !matched.path.isEmpty()) {
        QDBusMessage msg = QDBusMessage::createMethodCall(
            service, QString::fromLatin1(kNmPath),
            QString::fromLatin1(kNmInterface), QStringLiteral("ActivateConnection"));
        msg.setInteractiveAuthorizationAllowed(true);
        msg << QVariant::fromValue(QDBusObjectPath(matched.path))
            << QVariant::fromValue(QDBusObjectPath(wdev.path))
            << QVariant::fromValue(QDBusObjectPath(QStringLiteral("/")));

        auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this,
                [this, op](QDBusPendingCallWatcher *w) {
                    w->deleteLater();
                    const QDBusMessage reply = w->reply();
                    if (reply.type() == QDBusMessage::ReplyMessage) {
                        emit operationFinished(op, true, QString());
                        emit networkChanged();
                        scheduleWifiAccessPointsChanged();
                    } else {
                        emit operationFinished(
                            op, false,
                            LerpDBus::formatError(QDBusError(reply), QStringLiteral("Failed to connect to Wi-Fi network.")));
                    }
                });
        return;
    }

    QString bestApPath = QStringLiteral("/");
    int bestSignal = -1;
    quint32 bestFlags = 0u;
    quint32 bestWpaFlags = 0u;
    quint32 bestRsnFlags = 0u;
    bool foundAp = false;
    const QByteArray wantedSsidBytes = ssid.toUtf8();
    for (const QDBusObjectPath &apObj : listAccessPointPaths(conn, service, wdev.path)) {
        const QString apPath = apObj.path();
        if (!isValidObjectPath(apPath))
            continue;
        const QVariantMap props = dbusGetAll(conn, service, apPath,
                                             QString::fromLatin1(kNmAccessPointInterface));
        if (extractByteArray(props.value(QStringLiteral("Ssid"))) != wantedSsidBytes)
            continue;
        const int sig = qBound(0, props.value(QStringLiteral("Strength")).toInt(), 100);
        if (sig > bestSignal) {
            bestSignal = sig;
            bestApPath = apPath;
            bestFlags = props.value(QStringLiteral("Flags")).toUInt();
            bestWpaFlags = props.value(QStringLiteral("WpaFlags")).toUInt();
            bestRsnFlags = props.value(QStringLiteral("RsnFlags")).toUInt();
            foundAp = true;
        }
    }

    if (foundAp && isApEnterpriseOnly(bestWpaFlags, bestRsnFlags)) {
        emit operationFinished(
            op, false,
            QStringLiteral("Enterprise (802.1X) networks must be configured with an identity/certificate profile."));
        return;
    }
    if (foundAp && isApWepOnly(bestFlags, bestWpaFlags, bestRsnFlags)) {
        emit operationFinished(op, false, QStringLiteral("WEP networks are unsupported."));
        return;
    }

    const bool apOweOnly = foundAp && isApOweOnly(bestFlags, bestWpaFlags, bestRsnFlags);
    const bool apPureOwe = foundAp && isApPureOwe(bestWpaFlags, bestRsnFlags);
    const bool apRequiresPassword = foundAp && !apOweOnly
        && (isApPskOrSae(bestWpaFlags, bestRsnFlags)
            || (bestFlags & kNmApFlagsPrivacy) != 0u
            || bestWpaFlags != 0u
            || bestRsnFlags != 0u);

    if (password.isEmpty() && apRequiresPassword) {
        emit operationFinished(op, false, QStringLiteral("A password is required for this network."));
        return;
    }

    const QString existingKeyMgmt = !matched.path.isEmpty()
        ? matched.settings.value(QStringLiteral("802-11-wireless-security"))
              .value(QStringLiteral("key-mgmt")).toString()
        : QString();
    const bool saeOnly = foundAp
        ? isApSaeOnly(bestWpaFlags, bestRsnFlags)
        : (existingKeyMgmt == QLatin1String("sae"));

    if (!password.isEmpty()) {
        if (saeOnly) {
            if (!isValidSaePassphrase(password)) {
                emit operationFinished(
                    op, false,
                    QStringLiteral("WPA3 passphrase must be 1-256 bytes without control characters."));
                return;
            }
        } else if (!isValidWifiPassphrase(password)) {
            emit operationFinished(
                op, false,
                QStringLiteral("Wi-Fi passphrase must be 8-63 ASCII characters or 64 hex digits."));
            return;
        }
    }

    if (!password.isEmpty() && !matched.path.isEmpty()) {
        if (matched.hadUnsupported) {
            emit operationFinished(op, false, QString::fromLatin1(kUnsupportedSettingsError));
            return;
        }
        QVariantMap sec = matched.settings.value(QStringLiteral("802-11-wireless-security"));
        sec.insert(QStringLiteral("key-mgmt"), saeOnly ? QStringLiteral("sae") : QStringLiteral("wpa-psk"));
        sec.insert(QStringLiteral("psk"), password);
        sec.remove(QStringLiteral("psk-flags"));
        matched.settings.insert(QStringLiteral("802-11-wireless-security"), sec);

        const QString conPath = matched.path;
        const QString devPath = wdev.path;
        updateConnectionAsync(
            this, conn, service, conPath, matched.settings,
            QStringLiteral("Failed to update Wi-Fi credentials."),
            [this, op, service, conPath, devPath, bestApPath](bool ok, const QString &error) {
                if (!ok) {
                    emit operationFinished(op, false, error);
                    return;
                }
                QDBusConnection bus = networkBus();
                QDBusMessage act = QDBusMessage::createMethodCall(
                    service, QString::fromLatin1(kNmPath),
                    QString::fromLatin1(kNmInterface), QStringLiteral("ActivateConnection"));
                act.setInteractiveAuthorizationAllowed(true);
                act << QVariant::fromValue(QDBusObjectPath(conPath))
                    << QVariant::fromValue(QDBusObjectPath(devPath))
                    << QVariant::fromValue(QDBusObjectPath(bestApPath));
                auto *w2 = new QDBusPendingCallWatcher(bus.asyncCall(act, kInteractiveTimeoutMs), this);
                connect(w2, &QDBusPendingCallWatcher::finished, this,
                        [this, op](QDBusPendingCallWatcher *watcher2) {
                            watcher2->deleteLater();
                            const QDBusMessage reply2 = watcher2->reply();
                            if (reply2.type() == QDBusMessage::ReplyMessage) {
                                emit operationFinished(op, true, QString());
                                emit networkChanged();
                                scheduleWifiAccessPointsChanged();
                            } else {
                                emit operationFinished(
                                    op, false,
                                    LerpDBus::formatError(
                                        QDBusError(reply2),
                                        QStringLiteral("Failed to connect to Wi-Fi network.")));
                            }
                        });
            });
        return;
    }

    NMSettingsMap settings;
    settings.insert(QStringLiteral("connection"), QVariantMap{
        {QStringLiteral("id"), ssid},
        {QStringLiteral("type"), QStringLiteral("802-11-wireless")},
        {QStringLiteral("uuid"), QUuid::createUuid().toString(QUuid::WithoutBraces)},
        {QStringLiteral("autoconnect"), true},
    });
    settings.insert(QStringLiteral("802-11-wireless"), QVariantMap{
        {QStringLiteral("ssid"), wantedSsidBytes},
        {QStringLiteral("mode"), QStringLiteral("infrastructure")},
    });
    if (!password.isEmpty()) {
        settings.insert(QStringLiteral("802-11-wireless-security"), QVariantMap{
            {QStringLiteral("key-mgmt"), saeOnly ? QStringLiteral("sae") : QStringLiteral("wpa-psk")},
            {QStringLiteral("psk"), password},
        });
    } else if (apPureOwe) {
        settings.insert(QStringLiteral("802-11-wireless-security"), QVariantMap{
            {QStringLiteral("key-mgmt"), QStringLiteral("owe")},
        });
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, QString::fromLatin1(kNmPath),
        QString::fromLatin1(kNmInterface), QStringLiteral("AddAndActivateConnection"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << QVariant::fromValue(settings)
        << QVariant::fromValue(QDBusObjectPath(wdev.path))
        << QVariant::fromValue(QDBusObjectPath(bestApPath));

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    emit operationFinished(op, true, QString());
                    emit networkChanged();
                    scheduleWifiAccessPointsChanged();
                } else {
                    emit operationFinished(
                        op, false,
                        LerpDBus::formatError(QDBusError(reply), QStringLiteral("Failed to connect to Wi-Fi network.")));
                }
            });
}

void NetworkBridge::setWifiDeviceAutoconnect(bool autoconnect)
{
    ensureNmSubscribed();
    const QString op = QStringLiteral("setWifiDeviceAutoconnect");
    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    const QString service = nmServiceName();
    const WifiDeviceInfo wdev = findPrimaryWifiDevice(conn, service);
    if (!isValidObjectPath(wdev.path)) {
        emit operationFinished(op, false, QStringLiteral("No Wi-Fi device found."));
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, wdev.path, QString::fromLatin1(kPropsInterface), QStringLiteral("Set"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << QString::fromLatin1(kNmDeviceInterface) << QStringLiteral("Autoconnect")
        << QVariant::fromValue(QDBusVariant(autoconnect));

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    emit operationFinished(op, true, QString());
                    emit networkChanged();
                } else {
                    emit operationFinished(
                        op, false,
                        LerpDBus::formatError(QDBusError(reply), QStringLiteral("Failed to update Wi-Fi autoconnect.")));
                }
            });
}

void NetworkBridge::setHotspotAutoconnect(bool autoconnect)
{
    ensureNmSubscribed();
    const QString op = QStringLiteral("setHotspotAutoconnect");
    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    const QString service = nmServiceName();
    struct PendingUpdate
    {
        QString path;
        NMSettingsMap settings;
    };
    QList<PendingUpdate> updates;
    QString unsupportedError;

    for (const QDBusObjectPath &cp : listConnectionPaths(conn, service)) {
        bool ok = false;
        bool hadUnsupported = false;
        NMSettingsMap settings = getConnectionSettings(conn, service, cp.path(), &ok, &hadUnsupported);
        if (!ok)
            continue;
        QVariantMap con = settings.value(QStringLiteral("connection"));
        if (con.value(QStringLiteral("type")).toString() != QLatin1String("802-11-wireless"))
            continue;
        if (con.value(QStringLiteral("metered")).toInt() != 1)
            continue;
        if (hadUnsupported) {
            if (unsupportedError.isEmpty())
                unsupportedError = QString::fromLatin1(kUnsupportedSettingsError);
            continue;
        }
        con.insert(QStringLiteral("autoconnect"), autoconnect);
        settings.insert(QStringLiteral("connection"), con);
        updates.append(PendingUpdate{cp.path(), std::move(settings)});
    }

    if (updates.isEmpty()) {
        if (!unsupportedError.isEmpty())
            emit operationFinished(op, false, unsupportedError);
        else
            emit operationFinished(op, true, QString());
        return;
    }

    struct BatchState
    {
        int remaining = 0;
        bool ok = true;
        bool anySucceeded = false;
        QString error;
    };
    auto state = std::make_shared<BatchState>();
    state->remaining = updates.size();
    if (!unsupportedError.isEmpty()) {
        state->ok = false;
        state->error = unsupportedError;
    }

    for (const PendingUpdate &u : updates) {
        updateConnectionAsync(
            this, conn, service, u.path, u.settings,
            QStringLiteral("Failed to update hotspot autoconnect."),
            [this, op, state](bool ok, const QString &error) {
                if (ok) {
                    state->anySucceeded = true;
                } else {
                    state->ok = false;
                    if (state->error.isEmpty())
                        state->error = error;
                }
                if (--state->remaining == 0) {
                    emit operationFinished(op, state->ok, state->error);
                    if (state->anySucceeded)
                        emit networkChanged();
                }
            });
    }
}

void NetworkBridge::activateConnection(const QString &uuidOrName, bool up)
{
    const QString op = QStringLiteral("activateConnection");
    if (uuidOrName.trimmed().isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("Connection identifier is required."));
        return;
    }
    ensureNmSubscribed();
    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }
    const QString service = nmServiceName();

    if (up) {
        const MatchedConnection matched = findConnection(conn, service, uuidOrName);
        if (matched.path.isEmpty()) {
            emit operationFinished(op, false,
                                   QStringLiteral("Connection not found: %1").arg(uuidOrName));
            return;
        }
        QDBusMessage msg = QDBusMessage::createMethodCall(
            service, QString::fromLatin1(kNmPath),
            QString::fromLatin1(kNmInterface), QStringLiteral("ActivateConnection"));
        msg.setInteractiveAuthorizationAllowed(true);
        msg << QVariant::fromValue(QDBusObjectPath(matched.path))
            << QVariant::fromValue(QDBusObjectPath(QStringLiteral("/")))
            << QVariant::fromValue(QDBusObjectPath(QStringLiteral("/")));

        auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this,
                [this, op](QDBusPendingCallWatcher *w) {
                    w->deleteLater();
                    const QDBusMessage reply = w->reply();
                    if (reply.type() == QDBusMessage::ReplyMessage) {
                        emit operationFinished(op, true, QString());
                        emit networkChanged();
                    } else {
                        emit operationFinished(
                            op, false,
                            LerpDBus::formatError(QDBusError(reply), QStringLiteral("Failed to activate connection.")));
                    }
                });
        return;
    }

    const QVariantMap nmProps = dbusGetAll(conn, service, QString::fromLatin1(kNmPath),
                                           QString::fromLatin1(kNmInterface));
    const MatchedConnection matched = findConnection(conn, service, uuidOrName);
    QString activePath;
    for (const ActiveConInfo &ac : listActiveConnections(conn, service, nmProps)) {
        if ((!matched.path.isEmpty() && ac.conPath == matched.path)
            || ac.uuid == uuidOrName || ac.id == uuidOrName) {
            activePath = ac.path;
            break;
        }
    }
    if (!isValidObjectPath(activePath)) {
        emit operationFinished(op, true, QString());
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, QString::fromLatin1(kNmPath),
        QString::fromLatin1(kNmInterface), QStringLiteral("DeactivateConnection"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << QVariant::fromValue(QDBusObjectPath(activePath));

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    emit operationFinished(op, true, QString());
                    emit networkChanged();
                } else {
                    emit operationFinished(
                        op, false,
                        LerpDBus::formatError(QDBusError(reply), QStringLiteral("Failed to deactivate connection.")));
                }
            });
}

void NetworkBridge::deleteConnection(const QString &uuidOrName)
{
    const QString op = QStringLiteral("deleteConnection");
    if (uuidOrName.trimmed().isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("Connection identifier is required."));
        return;
    }
    ensureNmSubscribed();
    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    const QString service = nmServiceName();
    const MatchedConnection matched = findConnection(conn, service, uuidOrName);
    if (matched.path.isEmpty()) {
        emit operationFinished(op, false,
                               QStringLiteral("Connection not found: %1").arg(uuidOrName));
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, matched.path, QString::fromLatin1(kNmConnectionInterface), QStringLiteral("Delete"));
    msg.setInteractiveAuthorizationAllowed(true);

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    emit operationFinished(op, true, QString());
                    emit networkChanged();
                } else {
                    emit operationFinished(
                        op, false,
                        LerpDBus::formatError(QDBusError(reply), QStringLiteral("Failed to delete connection.")));
                }
            });
}

void NetworkBridge::setConnectionAutoconnect(const QString &uuidOrName, bool autoconnect)
{
    const QString op = QStringLiteral("setConnectionAutoconnect");
    if (uuidOrName.trimmed().isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("Connection identifier is required."));
        return;
    }
    ensureNmSubscribed();
    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    const QString service = nmServiceName();
    MatchedConnection matched = findConnection(conn, service, uuidOrName);
    if (matched.path.isEmpty()) {
        emit operationFinished(op, false,
                               QStringLiteral("Connection not found: %1").arg(uuidOrName));
        return;
    }
    if (matched.hadUnsupported) {
        emit operationFinished(op, false, QString::fromLatin1(kUnsupportedSettingsError));
        return;
    }

    QVariantMap con = matched.settings.value(QStringLiteral("connection"));
    con.insert(QStringLiteral("autoconnect"), autoconnect);
    matched.settings.insert(QStringLiteral("connection"), con);

    updateConnectionAsync(
        this, conn, service, matched.path, matched.settings,
        QStringLiteral("Failed to update autoconnect."),
        [this, op](bool ok, const QString &error) {
            emit operationFinished(op, ok, error);
            if (ok)
                emit networkChanged();
        });
}

void NetworkBridge::setConnectionPriority(const QString &uuidOrName, int priority)
{
    const QString op = QStringLiteral("setConnectionPriority");
    if (uuidOrName.trimmed().isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("Connection identifier is required."));
        return;
    }
    if (priority < -999 || priority > 999) {
        emit operationFinished(op, false,
                               QStringLiteral("Connection priority must be between -999 and 999."));
        return;
    }
    ensureNmSubscribed();
    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    const QString service = nmServiceName();
    MatchedConnection matched = findConnection(conn, service, uuidOrName);
    if (matched.path.isEmpty()) {
        emit operationFinished(op, false,
                               QStringLiteral("Connection not found: %1").arg(uuidOrName));
        return;
    }
    if (matched.hadUnsupported) {
        emit operationFinished(op, false, QString::fromLatin1(kUnsupportedSettingsError));
        return;
    }

    QVariantMap con = matched.settings.value(QStringLiteral("connection"));
    con.insert(QStringLiteral("autoconnect-priority"), static_cast<qint32>(priority));
    matched.settings.insert(QStringLiteral("connection"), con);

    updateConnectionAsync(
        this, conn, service, matched.path, matched.settings,
        QStringLiteral("Failed to update connection priority."),
        [this, op](bool ok, const QString &error) {
            emit operationFinished(op, ok, error);
            if (ok)
                emit networkChanged();
        });
}

void NetworkBridge::setServiceOrder(const QStringList &conNames)
{
    const QString op = QStringLiteral("setServiceOrder");
    if (conNames.isEmpty()) {
        emit operationFinished(op, true, QString());
        return;
    }
    ensureNmSubscribed();

    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    const QString service = nmServiceName();
    struct PendingUpdate
    {
        QString path;
        NMSettingsMap settings;
    };
    QList<PendingUpdate> updates;
    QString firstError;

    qint64 metric = 100;
    for (const QString &name : conNames) {
        if (name.trimmed().isEmpty()) {
            if (firstError.isEmpty())
                firstError = QStringLiteral("Connection identifier is required.");
            metric += 100;
            continue;
        }
        MatchedConnection matched = findConnection(conn, service, name);
        if (matched.path.isEmpty()) {
            if (firstError.isEmpty())
                firstError = QStringLiteral("Connection not found: %1").arg(name);
            metric += 100;
            continue;
        }
        if (matched.hadUnsupported) {
            if (firstError.isEmpty())
                firstError = QString::fromLatin1(kUnsupportedSettingsError);
            metric += 100;
            continue;
        }
        QVariantMap ipv4 = matched.settings.value(QStringLiteral("ipv4"));
        ipv4.insert(QStringLiteral("route-metric"), metric);
        matched.settings.insert(QStringLiteral("ipv4"), ipv4);
        updates.append(PendingUpdate{matched.path, std::move(matched.settings)});
        metric += 100;
    }

    if (updates.isEmpty()) {
        emit operationFinished(op, false,
                               firstError.isEmpty() ? QStringLiteral("No matching connections found.") : firstError);
        return;
    }

    struct BatchState
    {
        int remaining = 0;
        bool ok = true;
        bool anySucceeded = false;
        QString error;
    };
    auto state = std::make_shared<BatchState>();
    state->remaining = updates.size();
    if (!firstError.isEmpty()) {
        state->ok = false;
        state->error = firstError;
    }

    for (const PendingUpdate &u : updates) {
        updateConnectionAsync(
            this, conn, service, u.path, u.settings,
            QStringLiteral("Failed to update route metric."),
            [this, op, state](bool ok, const QString &error) {
                if (ok) {
                    state->anySucceeded = true;
                } else {
                    state->ok = false;
                    if (state->error.isEmpty())
                        state->error = error;
                }
                if (--state->remaining == 0) {
                    emit operationFinished(op, state->ok, state->error);
                    if (state->anySucceeded)
                        emit networkChanged();
                }
            });
    }
}

void NetworkBridge::addService(const QString &type, const QString &name, const QString &ifname)
{
    const QString op = QStringLiteral("addService");
    const QString trimmedName = name.trimmed();
    const QString trimmedType = type.trimmed().toLower();
    const QString trimmedIfname = ifname.trimmed();

    if (trimmedName.isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("Service name is required."));
        return;
    }
    if (trimmedName.size() > 128 || LerpDBus::hasControlChars(name)) {
        emit operationFinished(op, false, QStringLiteral("Invalid service name."));
        return;
    }
    if (LerpDBus::hasControlChars(ifname)) {
        emit operationFinished(op, false, QStringLiteral("Invalid network interface name."));
        return;
    }

    NMSettingsMap settings;
    QVariantMap con = {
        {QStringLiteral("id"), trimmedName},
        {QStringLiteral("uuid"), QUuid::createUuid().toString(QUuid::WithoutBraces)},
    };

    if (trimmedType == QLatin1String("ethernet") || trimmedType == QLatin1String("802-3-ethernet")) {
        con.insert(QStringLiteral("type"), QStringLiteral("802-3-ethernet"));
        if (!trimmedIfname.isEmpty() && trimmedIfname != QLatin1String("*")) {
            if (!isValidIfname(trimmedIfname)) {
                emit operationFinished(op, false, QStringLiteral("Invalid network interface name."));
                return;
            }
            con.insert(QStringLiteral("interface-name"), trimmedIfname);
        }
        settings.insert(QStringLiteral("802-3-ethernet"), QVariantMap{});
    } else if (trimmedType == QLatin1String("bridge")) {
        if (!trimmedIfname.isEmpty() && !isValidIfname(trimmedIfname)) {
            emit operationFinished(op, false, QStringLiteral("Invalid network interface name."));
            return;
        }
        con.insert(QStringLiteral("type"), QStringLiteral("bridge"));
        con.insert(QStringLiteral("interface-name"),
                   trimmedIfname.isEmpty() ? QStringLiteral("br0") : trimmedIfname);
        settings.insert(QStringLiteral("bridge"), QVariantMap{});
    } else if (trimmedType == QLatin1String("bond")) {
        if (!trimmedIfname.isEmpty() && !isValidIfname(trimmedIfname)) {
            emit operationFinished(op, false, QStringLiteral("Invalid network interface name."));
            return;
        }
        con.insert(QStringLiteral("type"), QStringLiteral("bond"));
        con.insert(QStringLiteral("interface-name"),
                   trimmedIfname.isEmpty() ? QStringLiteral("bond0") : trimmedIfname);
        settings.insert(QStringLiteral("bond"), QVariantMap{});
    } else if (trimmedType == QLatin1String("vlan")) {
        if (trimmedIfname.isEmpty()) {
            emit operationFinished(op, false, QStringLiteral("Parent interface is required for VLAN."));
            return;
        }
        if (!isValidIfname(trimmedIfname)) {
            emit operationFinished(op, false, QStringLiteral("Invalid parent interface name for VLAN."));
            return;
        }
        con.insert(QStringLiteral("type"), QStringLiteral("vlan"));
        settings.insert(QStringLiteral("vlan"), QVariantMap{
            {QStringLiteral("parent"), trimmedIfname},
            {QStringLiteral("id"), static_cast<quint32>(10)},
        });
    } else {
        emit operationFinished(op, false, QStringLiteral("Unsupported service type: %1").arg(type));
        return;
    }

    ensureNmSubscribed();
    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    settings.insert(QStringLiteral("connection"), con);
    settings.insert(QStringLiteral("ipv4"), QVariantMap{{QStringLiteral("method"), QStringLiteral("auto")}});
    settings.insert(QStringLiteral("ipv6"), QVariantMap{{QStringLiteral("method"), QStringLiteral("auto")}});

    QDBusMessage msg = QDBusMessage::createMethodCall(
        nmServiceName(), QString::fromLatin1(kNmSettingsPath),
        QString::fromLatin1(kNmSettingsInterface), QStringLiteral("AddConnection"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << QVariant::fromValue(settings);

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    emit operationFinished(op, true, QString());
                    emit networkChanged();
                } else {
                    emit operationFinished(
                        op, false,
                        LerpDBus::formatError(QDBusError(reply), QStringLiteral("Failed to create network service.")));
                }
            });
}

void NetworkBridge::renewWifiLease(const QString &ssid)
{
    const QString op = QStringLiteral("renewWifiLease");
    if (ssid.trimmed().isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("Connection identifier is required."));
        return;
    }
    ensureNmSubscribed();
    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    const QString service = nmServiceName();
    const MatchedConnection matched = findConnection(conn, service, ssid,
                                                     QStringLiteral("802-11-wireless"));
    if (matched.path.isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("Wi-Fi connection not found: %1").arg(ssid));
        return;
    }

    const QString uuid = matched.settings.value(QStringLiteral("connection"))
                             .value(QStringLiteral("uuid")).toString();
    const QVariantMap nmProps = dbusGetAll(conn, service, QString::fromLatin1(kNmPath),
                                           QString::fromLatin1(kNmInterface));
    QString activeDevPath;
    for (const ActiveConInfo &ac : listActiveConnections(conn, service, nmProps)) {
        if (ac.conPath == matched.path || (!uuid.isEmpty() && ac.uuid == uuid)) {
            if (!ac.devicePaths.isEmpty())
                activeDevPath = ac.devicePaths.first();
            break;
        }
    }

    auto activateFallback = [this, op, service, conPath = matched.path, devPath = activeDevPath]() {
        QDBusConnection bus = networkBus();
        QDBusMessage msg = QDBusMessage::createMethodCall(
            service, QString::fromLatin1(kNmPath),
            QString::fromLatin1(kNmInterface), QStringLiteral("ActivateConnection"));
        msg.setInteractiveAuthorizationAllowed(true);
        msg << QVariant::fromValue(QDBusObjectPath(conPath))
            << QVariant::fromValue(QDBusObjectPath(devPath.isEmpty() ? QStringLiteral("/") : devPath))
            << QVariant::fromValue(QDBusObjectPath(QStringLiteral("/")));
        auto *w2 = new QDBusPendingCallWatcher(bus.asyncCall(msg, kInteractiveTimeoutMs), this);
        connect(w2, &QDBusPendingCallWatcher::finished, this,
                [this, op](QDBusPendingCallWatcher *watcher) {
                    watcher->deleteLater();
                    const QDBusMessage reply = watcher->reply();
                    if (reply.type() == QDBusMessage::ReplyMessage) {
                        emit operationFinished(op, true, QString());
                        emit networkChanged();
                    } else {
                        emit operationFinished(
                            op, false,
                            LerpDBus::formatError(QDBusError(reply), QStringLiteral("Failed to renew DHCP lease.")));
                    }
                });
    };

    if (!isValidObjectPath(activeDevPath)) {
        activateFallback();
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        service, activeDevPath, QString::fromLatin1(kNmDeviceInterface), QStringLiteral("Reapply"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << QVariant::fromValue(NMSettingsMap{})
        << static_cast<quint64>(0)
        << static_cast<quint32>(0);

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op, activateFallback](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    emit operationFinished(op, true, QString());
                    emit networkChanged();
                } else if (LerpDBus::isAuthCancelled(QDBusError(reply))) {
                    emit operationFinished(
                        op, false,
                        LerpDBus::formatError(QDBusError(reply), QStringLiteral("Failed to renew DHCP lease.")));
                } else {
                    activateFallback();
                }
            });
}

void NetworkBridge::applyWifiDetails(const QString &uuidOrName, const QVariantMap &changes)
{
    const QString op = QStringLiteral("applyWifiDetails");
    if (uuidOrName.trimmed().isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("Connection identifier is required."));
        return;
    }

    static const QSet<QString> kValidClonedMacModes = {
        QStringLiteral("permanent"),
        QStringLiteral("preserve"),
        QStringLiteral("random"),
        QStringLiteral("stable"),
        QStringLiteral("stable-ssid"),
    };
    static const QSet<QString> kValidIpv4Methods = {
        QStringLiteral("auto"),
        QStringLiteral("manual"),
        QStringLiteral("link-local"),
        QStringLiteral("disabled"),
        QStringLiteral("shared"),
    };
    static const QSet<QString> kValidIpv6Methods = {
        QStringLiteral("auto"),
        QStringLiteral("dhcp"),
        QStringLiteral("manual"),
        QStringLiteral("link-local"),
        QStringLiteral("ignore"),
        QStringLiteral("disabled"),
        QStringLiteral("shared"),
    };

    bool hasAutoconnect = false;
    const QVariant acVal = lookupChange(changes, "autoconnect", nullptr, &hasAutoconnect);

    bool hasMetered = false;
    qint32 meteredCode = 0;
    const QVariant meteredVal = lookupChange(changes, "lowDataMode", "metered", &hasMetered);
    if (hasMetered && !parseMetered(meteredVal, &meteredCode)) {
        emit operationFinished(op, false, QStringLiteral("Invalid metered setting."));
        return;
    }

    bool hasMac = false;
    QString normalizedMac;
    const QVariant macVal = lookupChange(changes, "clonedMac", "cloned_mac", &hasMac);
    if (hasMac) {
        const QString rawMac = macVal.toString();
        if (LerpDBus::hasControlChars(rawMac)) {
            emit operationFinished(op, false, QStringLiteral("Invalid cloned MAC address or mode."));
            return;
        }
        const QString mode = rawMac.trimmed();
        if (!mode.isEmpty()) {
            const QString lower = mode.toLower();
            if (kValidClonedMacModes.contains(lower)) {
                normalizedMac = lower;
            } else if (isValidMac(mode)) {
                normalizedMac = mode.toUpper();
            } else {
                emit operationFinished(op, false, QStringLiteral("Invalid cloned MAC address or mode."));
                return;
            }
        }
    }

    bool hasMtu = false;
    quint32 parsedMtu = 0;
    const QVariant mtuVal = lookupChange(changes, "mtu", nullptr, &hasMtu);
    if (hasMtu && !parseMtu(mtuVal, &parsedMtu)) {
        emit operationFinished(op, false, QStringLiteral("MTU must be 0 (automatic) or between 68 and 9000."));
        return;
    }

    bool hasM4 = false;
    QString ipv4Method;
    QString manualIp;
    int manualPrefix = 24;
    QString manualGw;
    const QVariant m4Val = lookupChange(changes, "ipv4Method", "ipv4_method", &hasM4);
    if (hasM4) {
        ipv4Method = m4Val.toString().trimmed().toLower();
        if (!kValidIpv4Methods.contains(ipv4Method)) {
            emit operationFinished(op, false, QStringLiteral("Unsupported IPv4 method."));
            return;
        }
        if (ipv4Method == QLatin1String("manual")) {
            manualIp = lookupChange(changes, "ipv4Address", "ipv4_ip").toString().trimmed();
            const QString mask = lookupChange(changes, "ipv4Mask", "ipv4_mask").toString().trimmed();
            manualGw = lookupChange(changes, "ipv4Gateway", "ipv4_gw").toString().trimmed();
            if (manualIp.contains(QLatin1Char('/'))) {
                const QStringList parts = manualIp.split(QLatin1Char('/'));
                if (parts.size() != 2) {
                    emit operationFinished(op, false, QStringLiteral("Enter a valid IPv4 CIDR prefix (1-32)."));
                    return;
                }
                manualIp = parts.at(0).trimmed();
                bool pOk = false;
                const int parsed = parts.at(1).trimmed().toInt(&pOk, 10);
                if (!pOk || parsed < 1 || parsed > 32) {
                    emit operationFinished(op, false, QStringLiteral("Enter a valid IPv4 CIDR prefix (1-32)."));
                    return;
                }
                manualPrefix = parsed;
            } else if (!mask.isEmpty()) {
                bool maskOk = false;
                const int parsed = maskToPrefix(mask, &maskOk);
                if (!maskOk || parsed < 1 || parsed > 32) {
                    emit operationFinished(op, false, QStringLiteral("Enter a valid IPv4 subnet mask."));
                    return;
                }
                manualPrefix = parsed;
            }
            bool ipOk = false;
            ipv4ToNetworkOrder(manualIp, &ipOk);
            if (!ipOk) {
                emit operationFinished(op, false,
                                       QStringLiteral("Enter a valid IPv4 address for manual configuration."));
                return;
            }
            if (!manualGw.isEmpty()) {
                QHostAddress gwAddr;
                if (!gwAddr.setAddress(manualGw) || gwAddr.protocol() != QAbstractSocket::IPv4Protocol) {
                    emit operationFinished(op, false, QStringLiteral("Enter a valid IPv4 gateway address."));
                    return;
                }
            }
        }
    }

    bool hasDhcpId = false;
    QString dhcpClientId;
    const QVariant dhcpIdVal = lookupChange(changes, "dhcpClientId", "dhcp_id", &hasDhcpId);
    if (hasDhcpId) {
        const QString rawId = dhcpIdVal.toString();
        dhcpClientId = rawId.trimmed();
        if (LerpDBus::hasControlChars(rawId) || dhcpClientId.size() > 255) {
            emit operationFinished(op, false, QStringLiteral("Invalid DHCP client ID."));
            return;
        }
    }

    bool hasM6 = false;
    QString ipv6Method;
    const QVariant m6Val = lookupChange(changes, "ipv6Method", "ipv6_method", &hasM6);
    if (hasM6) {
        ipv6Method = m6Val.toString().trimmed().toLower();
        if (!kValidIpv6Methods.contains(ipv6Method)) {
            emit operationFinished(op, false, QStringLiteral("Unsupported IPv6 method."));
            return;
        }
    }

    bool hasDnsCustom = false;
    const QVariant dnsCustomVal = lookupChange(changes, "dnsCustom", "dns_custom", &hasDnsCustom);
    bool hasDnsList = false;
    const QVariant dnsListVal = lookupChange(changes, "dnsList", "dns_list", &hasDnsList);
    bool dnsCustom = false;
    NMUIntList dnsEncoded;
    if (hasDnsCustom || hasDnsList) {
        dnsCustom = hasDnsCustom ? dnsCustomVal.toBool() : true;
        const QStringList servers = splitListInput(dnsListVal);
        if (dnsCustom && !servers.isEmpty()) {
            for (const QString &srv : servers) {
                bool ipOk = false;
                const quint32 n = ipv4ToNetworkOrder(srv, &ipOk);
                if (!ipOk) {
                    emit operationFinished(op, false,
                                           QStringLiteral("Invalid IPv4 DNS server address: %1").arg(srv));
                    return;
                }
                dnsEncoded.append(n);
            }
        }
    }

    bool hasSearch = false;
    QStringList searchDomains;
    const QVariant searchVal = lookupChange(changes, "dnsSearch", "dns_search", &hasSearch);
    if (hasSearch) {
        if (searchVal.typeId() == QMetaType::QStringList) {
            for (const QString &s : searchVal.toStringList()) {
                if (LerpDBus::hasControlChars(s)) {
                    emit operationFinished(op, false, QStringLiteral("Invalid DNS search domain."));
                    return;
                }
            }
        } else if (searchVal.typeId() == QMetaType::QVariantList) {
            for (const QVariant &item : searchVal.toList()) {
                if (LerpDBus::hasControlChars(item.toString())) {
                    emit operationFinished(op, false, QStringLiteral("Invalid DNS search domain."));
                    return;
                }
            }
        } else if (LerpDBus::hasControlChars(searchVal.toString())) {
            emit operationFinished(op, false, QStringLiteral("Invalid DNS search domain."));
            return;
        }
        searchDomains = splitListInput(searchVal);
        if (searchDomains.size() > 32) {
            emit operationFinished(op, false, QStringLiteral("Too many DNS search domains."));
            return;
        }
        for (const QString &d : searchDomains) {
            if (d.size() > 253) {
                emit operationFinished(op, false, QStringLiteral("DNS search domain is too long."));
                return;
            }
        }
    }

    bool hasProxyAuto = false;
    const QVariant proxyAutoVal = lookupChange(changes, "proxyAuto", "proxy_auto", &hasProxyAuto);
    bool hasProxyPac = false;
    const QVariant proxyPacVal = lookupChange(changes, "proxyPac", "proxy_pac", &hasProxyPac);
    bool hasProxyUrl = false;
    const QVariant proxyUrlVal = lookupChange(changes, "proxyPacUrl", "proxy_pac_url", &hasProxyUrl);
    bool proxyPacOn = false;
    bool proxyAutoOn = false;
    QString proxyPacUrl;
    if (hasProxyAuto || hasProxyPac || hasProxyUrl) {
        proxyPacOn = proxyPacVal.toBool();
        proxyAutoOn = proxyAutoVal.toBool();
        const QString rawPacUrl = proxyUrlVal.toString();
        proxyPacUrl = rawPacUrl.trimmed();
        if (proxyPacOn) {
            if (LerpDBus::hasControlChars(rawPacUrl) || !isValidPacUrl(proxyPacUrl)) {
                emit operationFinished(op, false, QStringLiteral("Enter a valid http:// or https:// PAC URL."));
                return;
            }
        } else if (hasProxyUrl && !hasProxyPac && !proxyPacUrl.isEmpty()) {
            if (LerpDBus::hasControlChars(rawPacUrl) || !isValidPacUrl(proxyPacUrl)) {
                emit operationFinished(op, false, QStringLiteral("Enter a valid http:// or https:// PAC URL."));
                return;
            }
        }
    }

    ensureNmSubscribed();
    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    const QString service = nmServiceName();
    MatchedConnection matched = findConnection(conn, service, uuidOrName,
                                               QStringLiteral("802-11-wireless"));
    if (matched.path.isEmpty()) {
        emit operationFinished(op, false,
                               QStringLiteral("Wi-Fi connection not found: %1").arg(uuidOrName));
        return;
    }
    if (matched.hadUnsupported) {
        emit operationFinished(op, false, QString::fromLatin1(kUnsupportedSettingsError));
        return;
    }

    QVariantMap con = matched.settings.value(QStringLiteral("connection"));
    QVariantMap wireless = matched.settings.value(QStringLiteral("802-11-wireless"));
    QVariantMap ipv4 = matched.settings.value(QStringLiteral("ipv4"));
    QVariantMap ipv6 = matched.settings.value(QStringLiteral("ipv6"));
    QVariantMap proxy = matched.settings.value(QStringLiteral("proxy"));

    if (hasAutoconnect)
        con.insert(QStringLiteral("autoconnect"), acVal.toBool());

    if (hasMetered)
        con.insert(QStringLiteral("metered"), meteredCode);

    if (hasMac) {
        wireless.remove(QStringLiteral("cloned-mac-address"));
        if (normalizedMac.isEmpty())
            wireless.remove(QStringLiteral("assigned-mac-address"));
        else
            wireless.insert(QStringLiteral("assigned-mac-address"), normalizedMac);
    }

    if (hasMtu) {
        if (parsedMtu == 0u)
            wireless.remove(QStringLiteral("mtu"));
        else
            wireless.insert(QStringLiteral("mtu"), parsedMtu);
    }

    if (hasM4) {
        ipv4.insert(QStringLiteral("method"), ipv4Method);
        ipv4.remove(QStringLiteral("addresses"));
        if (ipv4Method == QLatin1String("manual")) {
            NMVariantMapList addrData;
            addrData.append(QVariantMap{
                {QStringLiteral("address"), manualIp},
                {QStringLiteral("prefix"), static_cast<quint32>(manualPrefix)},
            });
            ipv4.insert(QStringLiteral("address-data"), QVariant::fromValue(addrData));
            if (manualGw.isEmpty())
                ipv4.remove(QStringLiteral("gateway"));
            else
                ipv4.insert(QStringLiteral("gateway"), manualGw);
        } else {
            ipv4.remove(QStringLiteral("address-data"));
            ipv4.remove(QStringLiteral("gateway"));
        }
    }

    if (hasDhcpId) {
        if (dhcpClientId.isEmpty())
            ipv4.remove(QStringLiteral("dhcp-client-id"));
        else
            ipv4.insert(QStringLiteral("dhcp-client-id"), dhcpClientId);
    }

    if (hasM6) {
        ipv6.insert(QStringLiteral("method"), ipv6Method);
        if (ipv6Method != QLatin1String("manual")) {
            ipv6.remove(QStringLiteral("address-data"));
            ipv6.remove(QStringLiteral("addresses"));
            ipv6.remove(QStringLiteral("gateway"));
        }
        if (ipv6Method == QLatin1String("disabled")
            || ipv6Method == QLatin1String("ignore")
            || ipv6Method == QLatin1String("link-local")) {
            ipv6.remove(QStringLiteral("dns"));
            ipv6.remove(QStringLiteral("dns-data"));
            ipv6.remove(QStringLiteral("dns-search"));
            ipv6.remove(QStringLiteral("ignore-auto-dns"));
        }
    }

    if (hasDnsCustom || hasDnsList) {
        ipv4.remove(QStringLiteral("dns-data"));
        if (dnsCustom && !dnsEncoded.isEmpty()) {
            ipv4.insert(QStringLiteral("dns"), QVariant::fromValue(dnsEncoded));
            ipv4.insert(QStringLiteral("ignore-auto-dns"), true);
        } else {
            ipv4.remove(QStringLiteral("dns"));
            ipv4.insert(QStringLiteral("ignore-auto-dns"), false);
        }
    }

    if (hasSearch) {
        if (searchDomains.isEmpty())
            ipv4.remove(QStringLiteral("dns-search"));
        else
            ipv4.insert(QStringLiteral("dns-search"), searchDomains);
    }

    const QString finalIpv4Method = ipv4.contains(QStringLiteral("method"))
        ? ipv4.value(QStringLiteral("method")).toString().trimmed().toLower()
        : QStringLiteral("auto");
    if (finalIpv4Method == QLatin1String("disabled")
        || finalIpv4Method == QLatin1String("link-local")) {
        ipv4.remove(QStringLiteral("address-data"));
        ipv4.remove(QStringLiteral("addresses"));
        ipv4.remove(QStringLiteral("gateway"));
        ipv4.remove(QStringLiteral("dns"));
        ipv4.remove(QStringLiteral("dns-data"));
        ipv4.remove(QStringLiteral("dns-search"));
        ipv4.remove(QStringLiteral("ignore-auto-dns"));
        ipv4.remove(QStringLiteral("dhcp-client-id"));
    }

    if (hasProxyAuto || hasProxyPac || hasProxyUrl) {
        if (proxyPacOn && !proxyPacUrl.isEmpty()) {
            proxy.insert(QStringLiteral("method"), static_cast<qint32>(1));
            proxy.insert(QStringLiteral("pac-url"), proxyPacUrl);
        } else if (proxyAutoOn) {
            proxy.insert(QStringLiteral("method"), static_cast<qint32>(1));
            proxy.remove(QStringLiteral("pac-url"));
        } else {
            proxy.insert(QStringLiteral("method"), static_cast<qint32>(0));
            proxy.remove(QStringLiteral("pac-url"));
        }
    }

    matched.settings.insert(QStringLiteral("connection"), con);
    matched.settings.insert(QStringLiteral("802-11-wireless"), wireless);
    matched.settings.insert(QStringLiteral("ipv4"), ipv4);
    matched.settings.insert(QStringLiteral("ipv6"), ipv6);
    if (!proxy.isEmpty())
        matched.settings.insert(QStringLiteral("proxy"), proxy);

    const bool reapply = changes.value(QStringLiteral("reapply")).toBool();
    const QString conPath = matched.path;

    updateConnectionAsync(
        this, conn, service, conPath, matched.settings,
        QStringLiteral("Could not save network settings."),
        [this, op, service, conPath, reapply](bool ok, const QString &error) {
            if (!ok) {
                emit operationFinished(op, false, error);
                return;
            }
            if (!reapply) {
                emit operationFinished(op, true, QString());
                emit networkChanged();
                return;
            }
            QDBusConnection bus = networkBus();
            QDBusMessage act = QDBusMessage::createMethodCall(
                service, QString::fromLatin1(kNmPath),
                QString::fromLatin1(kNmInterface), QStringLiteral("ActivateConnection"));
            act.setInteractiveAuthorizationAllowed(true);
            act << QVariant::fromValue(QDBusObjectPath(conPath))
                << QVariant::fromValue(QDBusObjectPath(QStringLiteral("/")))
                << QVariant::fromValue(QDBusObjectPath(QStringLiteral("/")));
            auto *w2 = new QDBusPendingCallWatcher(bus.asyncCall(act, kInteractiveTimeoutMs), this);
            connect(w2, &QDBusPendingCallWatcher::finished, this,
                    [this, op](QDBusPendingCallWatcher *watcher2) {
                        watcher2->deleteLater();
                        // Re-activation is best-effort after a successful update.
                        emit operationFinished(op, true, QString());
                        emit networkChanged();
                    });
        });
}

void NetworkBridge::btSetTrusted(const QString &mac, bool trusted)
{
    const QString op = QStringLiteral("btSetTrusted");
    const QString wanted = mac.trimmed().toUpper();
    if (!isValidMac(wanted)) {
        emit operationFinished(op, false, QStringLiteral("Invalid Bluetooth MAC address."));
        return;
    }
    ensureBluezSubscribed();
    QDBusConnection conn = networkBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    const QVariantMap info = btInfo(wanted);
    if (!info.value(QStringLiteral("available")).toBool()) {
        emit operationFinished(op, false, QStringLiteral("BlueZ service is not available."));
        return;
    }
    const QString devPath = info.value(QStringLiteral("path")).toString();
    if (!info.value(QStringLiteral("found")).toBool() || !isValidObjectPath(devPath)) {
        emit operationFinished(op, false, QStringLiteral("Bluetooth device not found: %1").arg(mac));
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        bluezServiceName(), devPath, QString::fromLatin1(kPropsInterface), QStringLiteral("Set"));
    msg << QString::fromLatin1(kBluezDeviceInterface) << QStringLiteral("Trusted")
        << QVariant::fromValue(QDBusVariant(trusted));

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kMutateTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    emit operationFinished(op, true, QString());
                    emit bluetoothChanged();
                } else {
                    emit operationFinished(
                        op, false,
                        LerpDBus::formatError(QDBusError(reply), QStringLiteral("Could not update device trust state.")));
                }
            });
}
