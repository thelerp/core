#include "SecurityBridge.h"
#include "DBusHelpers.h"
#include "PosixHelpers.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QMap>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <optional>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

Q_LOGGING_CATEGORY(lcSecurityBridge, "lerp.system.security", QtInfoMsg)

using SecurityInterfaceMap = QMap<QString, QVariantMap>;
using SecurityManagedObjectsMap = QMap<QDBusObjectPath, SecurityInterfaceMap>;
using SecurityPermissionMap = QMap<QString, QStringList>;

namespace {

constexpr int kBusCheckTimeoutMs = 1000;
constexpr int kQueryTimeoutMs = 1500;
constexpr int kInteractiveTimeoutMs = 120000;
constexpr int kSystemdJobTimeoutMs = 15000;
constexpr qsizetype kMaxRecentCompletedJobs = 32;
constexpr int kMaxPamScanDepth = 2;
constexpr qsizetype kMaxPamFileBytes = 1024 * 1024;
constexpr qsizetype kMaxConfigFileBytes = 256 * 1024;
constexpr qsizetype kMaxDocumentPortalLookups = 100;

constexpr auto kDBusService = "org.freedesktop.DBus";
constexpr auto kDBusPath = "/org/freedesktop/DBus";
constexpr auto kDBusInterface = "org.freedesktop.DBus";
constexpr auto kObjectManagerInterface = "org.freedesktop.DBus.ObjectManager";

constexpr auto kPermissionStoreService = "org.freedesktop.impl.portal.PermissionStore";
constexpr auto kPermissionStorePath = "/org/freedesktop/impl/portal/PermissionStore";
constexpr auto kPermissionStoreInterface = "org.freedesktop.impl.portal.PermissionStore";

constexpr auto kUDisksService = "org.freedesktop.UDisks2";
constexpr auto kUDisksPath = "/org/freedesktop/UDisks2";
constexpr auto kUDisksBlockInterface = "org.freedesktop.UDisks2.Block";

constexpr auto kAccountsService = "org.freedesktop.Accounts";
constexpr auto kAccountsPath = "/org/freedesktop/Accounts";
constexpr auto kAccountsInterface = "org.freedesktop.Accounts";
constexpr auto kAccountsUserInterface = "org.freedesktop.Accounts.User";

constexpr auto kFprintService = "net.reactivated.Fprint";
constexpr auto kFprintManagerPath = "/net/reactivated/Fprint/Manager";
constexpr auto kFprintManagerInterface = "net.reactivated.Fprint.Manager";
constexpr auto kFprintDeviceInterface = "net.reactivated.Fprint.Device";

constexpr auto kSystemdService = "org.freedesktop.systemd1";
constexpr auto kSystemdPath = "/org/freedesktop/systemd1";
constexpr auto kSystemdManagerInterface = "org.freedesktop.systemd1.Manager";
constexpr auto kSystemdUnitInterface = "org.freedesktop.systemd1.Unit";

constexpr auto kFirewallDService = "org.fedoraproject.FirewallD1";
constexpr auto kFirewallDPath = "/org/fedoraproject/FirewallD1";
constexpr auto kFirewallDInterface = "org.fedoraproject.FirewallD1";
constexpr auto kFirewallDZoneInterface = "org.fedoraproject.FirewallD1.zone";
constexpr auto kFirewallDConfigPath = "/org/fedoraproject/FirewallD1/config";
constexpr auto kFirewallDConfigInterface = "org.fedoraproject.FirewallD1.config";
constexpr auto kFirewallDConfigZoneInterface = "org.fedoraproject.FirewallD1.config.zone";

constexpr auto kSysHelperService = "org.lerp.SysHelper";
constexpr auto kSysHelperPath = "/org/lerp/SysHelper";
constexpr auto kSysHelperInterface = "org.lerp.SysHelper";

void ensureMetaTypesRegistered()
{
    static std::once_flag once;
    std::call_once(once, []() {
        qDBusRegisterMetaType<SecurityInterfaceMap>();
        qDBusRegisterMetaType<SecurityManagedObjectsMap>();
        qDBusRegisterMetaType<SecurityPermissionMap>();
    });
}

QDBusConnection::BusType securitySystemBusType()
{
    if (qEnvironmentVariable("LERP_SECURITY_BUS") == QLatin1String("session"))
        return QDBusConnection::SessionBus;
    return QDBusConnection::SystemBus;
}

QDBusConnection securitySystemBus()
{
    if (securitySystemBusType() == QDBusConnection::SessionBus)
        return QDBusConnection::sessionBus();
    return QDBusConnection::systemBus();
}

QString envPathOr(const char *envVar, QLatin1String fallback)
{
    const QString override = qEnvironmentVariable(envVar);
    return override.isEmpty() ? QString(fallback) : override;
}

QString currentUserName()
{
    if (const struct passwd *pw = ::getpwuid(::geteuid())) {
        if (pw->pw_name && pw->pw_name[0] != '\0')
            return QString::fromLocal8Bit(pw->pw_name);
    }
    return qEnvironmentVariable("USER");
}

QString stripInlineComment(const QString &value)
{
    const qsizetype hash = value.indexOf(QLatin1Char('#'));
    return (hash >= 0 ? value.left(hash) : value).trimmed();
}

QString stripQuotes(const QString &value)
{
    QString s = value.trimmed();
    if (s.size() >= 2
        && ((s.startsWith(QLatin1Char('"')) && s.endsWith(QLatin1Char('"')))
            || (s.startsWith(QLatin1Char('\'')) && s.endsWith(QLatin1Char('\''))))) {
        return s.mid(1, s.size() - 2).trimmed();
    }
    return s;
}

QStringList extractObjectPathList(const QVariant &raw)
{
    QStringList out;
    const QVariant unwrapped = LerpDBus::unwrapVariant(raw);
    if (unwrapped.userType() == qMetaTypeId<QList<QDBusObjectPath>>()) {
        for (const QDBusObjectPath &p : unwrapped.value<QList<QDBusObjectPath>>()) {
            if (!p.path().isEmpty())
                out.append(p.path());
        }
        return out;
    }
    if (unwrapped.userType() == qMetaTypeId<QDBusArgument>()) {
        const QDBusArgument arg = unwrapped.value<QDBusArgument>();
        if (arg.currentType() == QDBusArgument::ArrayType) {
            arg.beginArray();
            while (!arg.atEnd()) {
                QDBusObjectPath p;
                arg >> p;
                if (!p.path().isEmpty())
                    out.append(p.path());
            }
            arg.endArray();
        }
        return out;
    }
    if (unwrapped.typeId() == QMetaType::QStringList)
        return unwrapped.toStringList();
    return out;
}

QString extractObjectPath(const QVariant &raw)
{
    const QVariant unwrapped = LerpDBus::unwrapVariant(raw);
    QString path;
    if (unwrapped.userType() == qMetaTypeId<QDBusObjectPath>())
        path = unwrapped.value<QDBusObjectPath>().path();
    else if (unwrapped.typeId() == QMetaType::QString)
        path = unwrapped.toString();
    if (path.isEmpty() || path == QLatin1String("/"))
        return {};
    return path;
}

QByteArray extractByteArray(const QVariant &value)
{
    const QVariant unwrapped = LerpDBus::unwrapVariant(value);
    if (unwrapped.typeId() == QMetaType::QByteArray)
        return unwrapped.toByteArray();
    if (unwrapped.userType() == qMetaTypeId<QDBusArgument>()) {
        const QDBusArgument arg = unwrapped.value<QDBusArgument>();
        if (arg.currentSignature() == QLatin1String("ay")) {
            QByteArray bytes;
            arg >> bytes;
            return bytes;
        }
    }
    if (unwrapped.typeId() == QMetaType::QString)
        return unwrapped.toString().toUtf8();
    return {};
}

QString decodeCStringBytes(const QByteArray &raw)
{
    if (raw.isEmpty())
        return {};
    const qsizetype nulIdx = raw.indexOf('\0');
    const QByteArray trimmed = nulIdx >= 0 ? raw.left(nulIdx) : raw;
    return QString::fromUtf8(trimmed);
}

SecurityPermissionMap demarshalPermissionMap(const QVariant &raw)
{
    SecurityPermissionMap out;
    const QVariant unwrapped = LerpDBus::unwrapVariant(raw);
    if (unwrapped.userType() == qMetaTypeId<SecurityPermissionMap>())
        return unwrapped.value<SecurityPermissionMap>();
    if (unwrapped.userType() == qMetaTypeId<QDBusArgument>()) {
        const QDBusArgument arg = unwrapped.value<QDBusArgument>();
        if (arg.currentType() == QDBusArgument::MapType) {
            arg.beginMap();
            while (!arg.atEnd()) {
                QString appId;
                QStringList perms;
                arg.beginMapEntry();
                arg >> appId >> perms;
                arg.endMapEntry();
                if (!appId.isEmpty())
                    out.insert(appId, perms);
            }
            arg.endMap();
        }
        return out;
    }
    if (unwrapped.canConvert<QVariantMap>()) {
        const QVariantMap map = unwrapped.toMap();
        for (auto it = map.cbegin(); it != map.cend(); ++it) {
            if (!it.key().isEmpty())
                out.insert(it.key(), LerpDBus::variantToStringList(it.value()));
        }
    }
    return out;
}

SecurityManagedObjectsMap demarshalManagedObjects(const QVariant &raw)
{
    ensureMetaTypesRegistered();
    SecurityManagedObjectsMap out;
    const QVariant unwrapped = LerpDBus::unwrapVariant(raw);
    if (unwrapped.userType() == qMetaTypeId<SecurityManagedObjectsMap>()) {
        out = unwrapped.value<SecurityManagedObjectsMap>();
    } else if (unwrapped.userType() == qMetaTypeId<QDBusArgument>()) {
        unwrapped.value<QDBusArgument>() >> out;
    }
    for (auto objIt = out.begin(); objIt != out.end(); ++objIt) {
        for (auto ifaceIt = objIt.value().begin(); ifaceIt != objIt.value().end(); ++ifaceIt) {
            ifaceIt.value() = LerpDBus::unpackVariantMap(QVariant::fromValue(ifaceIt.value()));
        }
    }
    return out;
}

std::optional<QVariant> callBlocking(const QDBusConnection &bus,
                                     const QString &service,
                                     const QString &path,
                                     const QString &interface,
                                     const QString &method,
                                     const QVariantList &args = {},
                                     int timeoutMs = kQueryTimeoutMs)
{
    if (!bus.isConnected())
        return std::nullopt;
    QDBusMessage msg = QDBusMessage::createMethodCall(service, path, interface, method);
    if (!args.isEmpty())
        msg.setArguments(args);
    const QDBusMessage reply = bus.call(msg, QDBus::Block, timeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty())
        return std::nullopt;
    return reply.arguments().constFirst();
}

// Checks live bus ownership only (not activatable names) so stopped services aren't reported active.
bool isBusNameOwned(const QDBusConnection &bus, const QString &service)
{
    const auto reply = callBlocking(
        bus, QString::fromLatin1(kDBusService), QString::fromLatin1(kDBusPath),
        QString::fromLatin1(kDBusInterface), QStringLiteral("NameHasOwner"),
        {service}, kBusCheckTimeoutMs);
    return reply && reply->toBool();
}

bool isSystemdUnitActive(const QDBusConnection &bus, const QString &unit)
{
    const auto loaded = callBlocking(
        bus, QString::fromLatin1(kSystemdService), QString::fromLatin1(kSystemdPath),
        QString::fromLatin1(kSystemdManagerInterface), QStringLiteral("LoadUnit"), {unit});
    if (!loaded)
        return false;

    const QString unitPath = extractObjectPath(*loaded);
    if (unitPath.isEmpty())
        return false;

    const auto stateProp = LerpDBus::getProperty(
        bus, QString::fromLatin1(kSystemdService), unitPath,
        QString::fromLatin1(kSystemdUnitInterface), QStringLiteral("ActiveState"),
        kQueryTimeoutMs);
    if (!stateProp)
        return false;
    const QString state = stateProp->toString();
    return state == QLatin1String("active") || state == QLatin1String("reloading");
}

QByteArray readFdBounded(int fd, qsizetype maxBytes)
{
    QByteArray content;
    char chunk[4096];
    while (content.size() < maxBytes) {
        const std::size_t toRead = static_cast<std::size_t>(
            std::min<qsizetype>(maxBytes - content.size(), static_cast<qsizetype>(sizeof(chunk))));
        const ssize_t n = ::read(fd, chunk, toRead);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        content.append(chunk, static_cast<qsizetype>(n));
    }
    return content;
}

QString readSecureBootState(const QString &efiVarsRoot)
{
    const QByteArray rootNative = QFile::encodeName(efiVarsRoot);
    int dirFd = -1;
    do {
        dirFd = ::open(rootNative.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } while (dirFd < 0 && errno == EINTR);
    if (dirFd < 0)
        return QStringLiteral("unknown");

    DIR *dir = ::fdopendir(dirFd);
    if (!dir) {
        ::close(dirFd);
        return QStringLiteral("unknown");
    }

    QList<QByteArray> candidates;
    while (struct dirent *ent = ::readdir(dir)) {
        if (std::strncmp(ent->d_name, "SecureBoot-", 11) == 0)
            candidates.append(QByteArray(ent->d_name));
    }
    std::sort(candidates.begin(), candidates.end());

    const int fd = ::dirfd(dir);
    QString state = QStringLiteral("unknown");
    for (const QByteArray &name : candidates) {
        int varFd = -1;
        do {
            varFd = ::openat(fd, name.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        } while (varFd < 0 && errno == EINTR);
        if (varFd < 0)
            continue;

        struct stat st{};
        const bool isReg = (::fstat(varFd, &st) == 0 && S_ISREG(st.st_mode));
        const QByteArray data = isReg ? readFdBounded(varFd, 5) : QByteArray();
        ::close(varFd);

        if (data.size() >= 5) {
            state = SecurityBridge::parseSecureBootBytes(data);
            break;
        }
    }

    ::closedir(dir);
    return state;
}

bool scanPamDirFd(int dirFd, int depth)
{
    DIR *dir = ::fdopendir(dirFd);
    if (!dir) {
        ::close(dirFd);
        return false;
    }

    const int fd = ::dirfd(dir);
    bool found = false;

    while (!found) {
        struct dirent *ent = ::readdir(dir);
        if (!ent)
            break;
        const char *name = ent->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
            continue;

        struct stat st{};
        if (::fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            continue;

        if (S_ISDIR(st.st_mode)) {
            if (depth < kMaxPamScanDepth) {
                const int subFd = LerpPosix::openDirNoFollow(fd, name);
                if (subFd >= 0 && scanPamDirFd(subFd, depth + 1)) {
                    found = true;
                    break;
                }
            }
            continue;
        }

        if (!S_ISREG(st.st_mode))
            continue;

        int fileFd = -1;
        do {
            fileFd = ::openat(fd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        } while (fileFd < 0 && errno == EINTR);
        if (fileFd < 0)
            continue;

        struct stat fst{};
        const bool isReg = (::fstat(fileFd, &fst) == 0 && S_ISREG(fst.st_mode));
        const QByteArray content = isReg ? readFdBounded(fileFd, kMaxPamFileBytes) : QByteArray();
        ::close(fileFd);
        if (!isReg)
            continue;

        for (const QByteArray &rawLine : content.split('\n')) {
            const QByteArray trimmed = rawLine.trimmed();
            if (trimmed.isEmpty() || trimmed.startsWith('#'))
                continue;
            const qsizetype hashPos = trimmed.indexOf('#');
            const QByteArray codePart = hashPos >= 0 ? trimmed.left(hashPos) : trimmed;
            if (codePart.contains("pam_fprintd.so")) {
                found = true;
                break;
            }
        }
    }

    ::closedir(dir);
    return found;
}

bool dbusErrorContains(const QDBusError &err, QLatin1String token)
{
    return err.name().contains(token, Qt::CaseInsensitive)
        || err.message().contains(token, Qt::CaseInsensitive);
}

QStringList capturePathDirs()
{
    return qEnvironmentVariable("PATH").split(QDir::listSeparator(), Qt::SkipEmptyParts);
}

QVariantMap queryFirewallStatus(const QDBusConnection &bus,
                                const QString &etcRoot,
                                const QStringList &pathDirs)
{
    const QString ufwConfPath = etcRoot + QStringLiteral("/ufw/ufw.conf");
    const QString defaultUfwPath = etcRoot + QStringLiteral("/default/ufw");
    const QString beforeRulesPath = etcRoot + QStringLiteral("/ufw/before.rules");

    const QString fwdSvc = QString::fromLatin1(kFirewallDService);
    const bool hasFirewalld = LerpDBus::isServiceKnown(bus, fwdSvc, kBusCheckTimeoutMs)
        || !QStandardPaths::findExecutable(QStringLiteral("firewall-cmd"), pathDirs).isEmpty();
    const bool hasUfw = QFileInfo::exists(ufwConfPath)
        || !QStandardPaths::findExecutable(QStringLiteral("ufw"), pathDirs).isEmpty();

    const bool fwdActive = hasFirewalld
        && (isSystemdUnitActive(bus, QStringLiteral("firewalld.service"))
            || isBusNameOwned(bus, fwdSvc));

    QString backend = QStringLiteral("none");
    if (hasFirewalld && (!hasUfw || fwdActive))
        backend = QStringLiteral("firewalld");
    else if (hasUfw)
        backend = QStringLiteral("ufw");

    bool active = false;
    bool blockAll = false;
    bool stealth = false;
    QString loggingLevel = QStringLiteral("off");
    bool logging = false;
    QString zone;

    if (backend == QLatin1String("firewalld")) {
        active = fwdActive;
        if (active && bus.isConnected()) {
            const QString fwdPath = QString::fromLatin1(kFirewallDPath);
            const QString fwdIface = QString::fromLatin1(kFirewallDInterface);

            if (const auto r = callBlocking(bus, fwdSvc, fwdPath, fwdIface,
                                            QStringLiteral("getDefaultZone"))) {
                zone = r->toString().trimmed();
            }
            if (const auto r = callBlocking(bus, fwdSvc, fwdPath, fwdIface,
                                            QStringLiteral("getLogDenied"))) {
                const QString lv = r->toString().trimmed();
                if (!lv.isEmpty())
                    loggingLevel = lv;
            }
            if (const auto r = callBlocking(bus, fwdSvc, fwdPath,
                                            QString::fromLatin1(kFirewallDZoneInterface),
                                            QStringLiteral("queryIcmpBlock"),
                                            {zone, QStringLiteral("echo-request")})) {
                stealth = r->toBool();
            }

            blockAll = (zone == QLatin1String("drop") || zone == QLatin1String("block"));
            logging = !loggingLevel.isEmpty()
                && loggingLevel.compare(QLatin1String("off"), Qt::CaseInsensitive) != 0;
        }
    } else if (backend == QLatin1String("ufw")) {
        if (const auto confBytes = LerpPosix::readFileBoundedNoFollow(ufwConfPath, kMaxConfigFileBytes)) {
            const QVariantMap parsed = SecurityBridge::parseUfwConf(QString::fromUtf8(*confBytes));
            active = parsed.value(QStringLiteral("enabled")).toBool();
            loggingLevel = parsed.value(QStringLiteral("logLevel")).toString();
            logging = parsed.value(QStringLiteral("logging")).toBool();
        } else {
            active = isSystemdUnitActive(bus, QStringLiteral("ufw.service"));
        }

        const auto defaultBytes = LerpPosix::readFileBoundedNoFollow(defaultUfwPath, kMaxConfigFileBytes);
        blockAll = defaultBytes ? SecurityBridge::parseDefaultUfw(QString::fromUtf8(*defaultBytes)) : true;

        const auto rulesBytes = LerpPosix::readFileBoundedNoFollow(beforeRulesPath, kMaxConfigFileBytes);
        stealth = rulesBytes ? SecurityBridge::parseUfwBeforeRules(QString::fromUtf8(*rulesBytes)) : false;
    }

    return QVariantMap{
        {QStringLiteral("backend"), backend},
        {QStringLiteral("active"), active},
        {QStringLiteral("blockAll"), blockAll},
        {QStringLiteral("stealth"), stealth},
        {QStringLiteral("logging"), logging},
        {QStringLiteral("loggingLevel"), loggingLevel},
        {QStringLiteral("zone"), zone},
    };
}

QVariantMap queryPrivacyInfo(const QDBusConnection &sessionBus,
                             const QDBusConnection &sysBus,
                             const QString &etcRoot,
                             const QString &efiVarsRoot,
                             const QStringList &pathDirs)
{
    ensureMetaTypesRegistered();

    bool portalAvailable = false;
    QVariantList permissions;
    {
        const QString svc = QString::fromLatin1(kPermissionStoreService);
        const QString path = QString::fromLatin1(kPermissionStorePath);
        const QString iface = QString::fromLatin1(kPermissionStoreInterface);
        portalAvailable = LerpDBus::isServiceKnown(sessionBus, svc, kBusCheckTimeoutMs);
        if (portalAvailable) {
            static const QStringList kTables = {
                QStringLiteral("location"),
                QStringLiteral("devices"),
                QStringLiteral("screencast"),
                QStringLiteral("documents"),
                QStringLiteral("background"),
                QStringLiteral("notifications"),
            };

            for (const QString &table : kTables) {
                const auto listReply = callBlocking(
                    sessionBus, svc, path, iface, QStringLiteral("List"), {table});
                if (!listReply)
                    continue;

                const QStringList ids = LerpDBus::variantToStringList(*listReply);
                // The documents table can hold thousands of per-file grants; cap synchronous lookups.
                const qsizetype limit = (table == QLatin1String("documents"))
                    ? std::min<qsizetype>(ids.size(), kMaxDocumentPortalLookups)
                    : ids.size();
                for (qsizetype i = 0; i < limit; ++i) {
                    const QString &permId = ids.at(i);
                    const QString category = SecurityBridge::mapPortalCategory(table, permId);
                    if (category.isEmpty())
                        continue;

                    const auto lookupReply = callBlocking(
                        sessionBus, svc, path, iface, QStringLiteral("Lookup"), {table, permId});
                    if (!lookupReply)
                        continue;

                    const SecurityPermissionMap appPerms = demarshalPermissionMap(*lookupReply);
                    for (auto it = appPerms.cbegin(); it != appPerms.cend(); ++it) {
                        permissions.append(QVariantMap{
                            {QStringLiteral("category"), category},
                            {QStringLiteral("table"), table},
                            {QStringLiteral("permId"), permId},
                            {QStringLiteral("appId"), it.key()},
                            {QStringLiteral("perms"), it.value().join(QStringLiteral(", "))},
                        });
                    }
                }
            }
        }
    }

    bool hasLuks = false;
    QStringList luksDevsList;
    if (const auto managed = callBlocking(
            sysBus, QString::fromLatin1(kUDisksService),
            QString::fromLatin1(kUDisksPath), QString::fromLatin1(kObjectManagerInterface),
            QStringLiteral("GetManagedObjects"))) {
        const SecurityManagedObjectsMap objects = demarshalManagedObjects(*managed);
        QSet<QString> seen;
        const QString blockIface = QString::fromLatin1(kUDisksBlockInterface);
        for (auto it = objects.cbegin(); it != objects.cend(); ++it) {
            if (!it.value().contains(blockIface))
                continue;
            const QVariantMap blockProps = it.value().value(blockIface);
            if (blockProps.value(QStringLiteral("IdType")).toString() != QLatin1String("crypto_LUKS"))
                continue;
            hasLuks = true;
            QString dev = decodeCStringBytes(
                extractByteArray(blockProps.value(QStringLiteral("Device"))));
            if (dev.isEmpty()) {
                dev = decodeCStringBytes(
                    extractByteArray(blockProps.value(QStringLiteral("PreferredDevice"))));
            }
            if (!dev.isEmpty() && !seen.contains(dev)) {
                seen.insert(dev);
                luksDevsList.append(dev);
            }
        }
    }
    std::sort(luksDevsList.begin(), luksDevsList.end());

    const QVariantMap fw = queryFirewallStatus(sysBus, etcRoot, pathDirs);
    QString fwBackend = fw.value(QStringLiteral("backend")).toString();
    bool fwActive = fw.value(QStringLiteral("active")).toBool();
    if (fwBackend == QLatin1String("none")
        && !QStandardPaths::findExecutable(QStringLiteral("nft"), pathDirs).isEmpty()
        && isSystemdUnitActive(sysBus, QStringLiteral("nftables.service"))) {
        fwBackend = QStringLiteral("nftables");
        fwActive = true;
    }

    return QVariantMap{
        {QStringLiteral("portalAvailable"), portalAvailable},
        {QStringLiteral("permissions"), permissions},
        {QStringLiteral("luks"), hasLuks || !luksDevsList.isEmpty()},
        {QStringLiteral("luksDevs"), luksDevsList.join(QLatin1Char(','))},
        {QStringLiteral("fwBackend"), fwBackend},
        {QStringLiteral("fwActive"), fwActive},
        {QStringLiteral("sbState"), readSecureBootState(efiVarsRoot)},
    };
}

QVariantMap queryFingerprintInfo(const QDBusConnection &bus,
                                 const QString &pamDir,
                                 const QString &userName,
                                 const QStringList &pathDirs)
{
    QString passwdStatus = QStringLiteral("set");
    const QString acctSvc = QString::fromLatin1(kAccountsService);
    if (const auto userObj = callBlocking(
            bus, acctSvc, QString::fromLatin1(kAccountsPath),
            QString::fromLatin1(kAccountsInterface), QStringLiteral("FindUserById"),
            {static_cast<qlonglong>(::geteuid())})) {
        const QString userPath = extractObjectPath(*userObj);
        if (!userPath.isEmpty()) {
            const QString userIface = QString::fromLatin1(kAccountsUserInterface);
            auto resolveStatus = [&](bool locked, int pwMode) {
                if (locked)
                    passwdStatus = QStringLiteral("locked");
                else if (pwMode == 2)
                    passwdStatus = QStringLiteral("none");
                else
                    passwdStatus = QStringLiteral("set");
            };

            if (const auto props = LerpDBus::getAllProperties(
                    bus, acctSvc, userPath, userIface, kQueryTimeoutMs)) {
                resolveStatus(props->value(QStringLiteral("Locked")).toBool(),
                              props->value(QStringLiteral("PasswordMode")).toInt());
            } else {
                const auto lockedOpt = LerpDBus::getProperty(
                    bus, acctSvc, userPath, userIface, QStringLiteral("Locked"), kQueryTimeoutMs);
                const auto modeOpt = LerpDBus::getProperty(
                    bus, acctSvc, userPath, userIface, QStringLiteral("PasswordMode"), kQueryTimeoutMs);
                if (lockedOpt || modeOpt)
                    resolveStatus(lockedOpt && lockedOpt->toBool(), modeOpt ? modeOpt->toInt() : 0);
            }
        }
    }

    const bool pamEnabled = SecurityBridge::scanPamForFprintd(pamDir);

    bool installed = false;
    bool hasReader = false;
    QString reader;
    QStringList fingers;

    const QString fprintSvc = QString::fromLatin1(kFprintService);
    if (LerpDBus::isServiceKnown(bus, fprintSvc, kBusCheckTimeoutMs)) {
        installed = true;
        if (const auto devReply = callBlocking(
                bus, fprintSvc, QString::fromLatin1(kFprintManagerPath),
                QString::fromLatin1(kFprintManagerInterface), QStringLiteral("GetDevices"))) {
            const QStringList devices = extractObjectPathList(*devReply);
            if (!devices.isEmpty()) {
                const QString devicePath = devices.first();
                const QString deviceIface = QString::fromLatin1(kFprintDeviceInterface);
                hasReader = true;

                if (const auto nameProp = LerpDBus::getProperty(
                        bus, fprintSvc, devicePath, deviceIface, QStringLiteral("name"),
                        kQueryTimeoutMs)) {
                    reader = nameProp->toString();
                }

                if (const auto listReply = callBlocking(
                        bus, fprintSvc, devicePath, deviceIface,
                        QStringLiteral("ListEnrolledFingers"), {userName})) {
                    for (const QString &f : LerpDBus::variantToStringList(*listReply)) {
                        const QString trimmed = f.trimmed();
                        if (!trimmed.isEmpty())
                            fingers.append(trimmed);
                    }
                }
            }
        }
    } else if (!bus.isConnected()) {
        installed = !QStandardPaths::findExecutable(QStringLiteral("fprintd-list"), pathDirs).isEmpty();
    }

    return QVariantMap{
        {QStringLiteral("passwdStatus"), passwdStatus},
        {QStringLiteral("pamEnabled"), pamEnabled},
        {QStringLiteral("installed"), installed},
        {QStringLiteral("hasReader"), hasReader},
        {QStringLiteral("reader"), reader},
        {QStringLiteral("fingers"), fingers},
    };
}

} // namespace

SecurityBridge::SecurityBridge(QObject *parent)
    : QObject(parent)
{
}

SecurityBridge::~SecurityBridge()
{
    m_async.cancelAll();
    for (auto it = m_pendingFirewallJobs.begin(); it != m_pendingFirewallJobs.end(); ++it) {
        if (it.value().timeout) {
            it.value().timeout->stop();
            delete it.value().timeout;
        }
    }
    m_pendingFirewallJobs.clear();
    m_recentCompletedJobs.clear();

    if (!m_systemdJobSubscribed)
        return;

    QDBusConnection bus = securitySystemBus();
    if (!bus.isConnected())
        return;

    bus.disconnect(
        QString::fromLatin1(kSystemdService), QString::fromLatin1(kSystemdPath),
        QString::fromLatin1(kSystemdManagerInterface), QStringLiteral("JobRemoved"),
        this, SLOT(onSystemdJobRemoved(uint, QDBusObjectPath, QString, QString)));

    QDBusMessage unsub = QDBusMessage::createMethodCall(
        QString::fromLatin1(kSystemdService), QString::fromLatin1(kSystemdPath),
        QString::fromLatin1(kSystemdManagerInterface), QStringLiteral("Unsubscribe"));
    bus.asyncCall(unsub);
}

void SecurityBridge::subscribe()
{
    ensureEventsSubscribed();
}

void SecurityBridge::ensureEventsSubscribed()
{
    if (m_eventsSubscribed)
        return;

    QDBusConnection sbus = QDBusConnection::sessionBus();
    QDBusConnection sysBus = securitySystemBus();
    if (!sbus.isConnected() && !sysBus.isConnected())
        return;

    m_eventsSubscribed = true;

    if (sbus.isConnected()) {
        sbus.connect(
            QString::fromLatin1(kPermissionStoreService),
            QString::fromLatin1(kPermissionStorePath),
            QString::fromLatin1(kPermissionStoreInterface),
            QStringLiteral("Changed"),
            this,
            SLOT(onPermissionStoreChanged(QDBusMessage)));
    }

    if (sysBus.isConnected()) {
        const QString fwdSvc = QString::fromLatin1(kFirewallDService);
        const QString fwdPath = QString::fromLatin1(kFirewallDPath);
        const QString fwdIface = QString::fromLatin1(kFirewallDInterface);

        sysBus.connect(
            fwdSvc, fwdPath, fwdIface, QStringLiteral("Reloaded"),
            this, SLOT(onFirewallDReloaded(QDBusMessage)));
        sysBus.connect(
            fwdSvc, fwdPath, fwdIface, QStringLiteral("DefaultZoneChanged"),
            this, SLOT(onFirewallDDefaultZoneChanged(QDBusMessage)));
    }
}

void SecurityBridge::onPermissionStoreChanged(const QDBusMessage &msg)
{
    const QVariantList args = msg.arguments();
    if (!args.isEmpty() && args.at(0).toString().trimmed().isEmpty())
        return;
    emit privacyChanged();
}

void SecurityBridge::onFirewallDReloaded(const QDBusMessage &msg)
{
    Q_UNUSED(msg)
    emit firewallChanged();
}

void SecurityBridge::onFirewallDDefaultZoneChanged(const QDBusMessage &msg)
{
    const QVariantList args = msg.arguments();
    if (!args.isEmpty() && args.at(0).toString().trimmed().isEmpty())
        return;
    emit firewallChanged();
}

void SecurityBridge::ensureSystemdJobSubscribed()
{
    if (m_systemdJobSubscribed)
        return;

    QDBusConnection bus = securitySystemBus();
    if (!bus.isConnected())
        return;

    m_systemdJobSubscribed = bus.connect(
        QString::fromLatin1(kSystemdService), QString::fromLatin1(kSystemdPath),
        QString::fromLatin1(kSystemdManagerInterface), QStringLiteral("JobRemoved"),
        this, SLOT(onSystemdJobRemoved(uint, QDBusObjectPath, QString, QString)));

    if (m_systemdJobSubscribed) {
        QDBusMessage sub = QDBusMessage::createMethodCall(
            QString::fromLatin1(kSystemdService), QString::fromLatin1(kSystemdPath),
            QString::fromLatin1(kSystemdManagerInterface), QStringLiteral("Subscribe"));
        bus.asyncCall(sub);
    }
}

void SecurityBridge::finishFirewallJob(const QString &op, const QString &result)
{
    emit firewallChanged();
    const bool ok = (result == QLatin1String("done"));
    const QString err = ok
        ? QString()
        : QStringLiteral("Systemd job for firewalld.service ended with result: %1")
              .arg(result.isEmpty() ? QStringLiteral("failed") : result);
    emit operationFinished(op, ok, err);
}

void SecurityBridge::onSystemdJobRemoved(uint id,
                                         const QDBusObjectPath &job,
                                         const QString &unit,
                                         const QString &result)
{
    Q_UNUSED(id)
    Q_UNUSED(unit)
    const QString jobPath = job.path();
    auto it = m_pendingFirewallJobs.find(jobPath);
    if (it != m_pendingFirewallJobs.end()) {
        PendingFirewallJob pending = it.value();
        m_pendingFirewallJobs.erase(it);
        if (pending.timeout) {
            pending.timeout->stop();
            pending.timeout->deleteLater();
        }
        finishFirewallJob(pending.op, result);
        return;
    }

    // Buffer completions in case JobRemoved arrives before the StartUnit/StopUnit reply.
    if (!jobPath.isEmpty()) {
        if (m_recentCompletedJobs.size() >= kMaxRecentCompletedJobs)
            m_recentCompletedJobs.removeFirst();
        m_recentCompletedJobs.append({jobPath, result});
    }
}

QString SecurityBridge::parseSecureBootBytes(const QByteArray &data)
{
    if (data.size() < 5)
        return QStringLiteral("unknown");
    const unsigned char val = static_cast<unsigned char>(data.at(4));
    if (val == 1u)
        return QStringLiteral("enabled");
    if (val == 0u)
        return QStringLiteral("disabled");
    return QStringLiteral("unknown");
}

QVariantMap SecurityBridge::parseUfwConf(const QString &content)
{
    bool enabled = false;
    QString logLevel = QStringLiteral("off");

    const QStringList lines = content.split(QLatin1Char('\n'));
    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        const qsizetype eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0)
            continue;
        const QString key = line.left(eq).trimmed();
        const QString val = stripQuotes(stripInlineComment(line.mid(eq + 1)));
        if (key == QLatin1String("ENABLED")) {
            enabled = (val.compare(QLatin1String("yes"), Qt::CaseInsensitive) == 0);
        } else if (key == QLatin1String("LOGLEVEL")) {
            if (!val.isEmpty())
                logLevel = val;
        }
    }

    const bool logging = !logLevel.isEmpty()
        && logLevel.compare(QLatin1String("off"), Qt::CaseInsensitive) != 0;

    return QVariantMap{
        {QStringLiteral("enabled"), enabled},
        {QStringLiteral("logLevel"), logLevel},
        {QStringLiteral("logging"), logging},
    };
}

bool SecurityBridge::parseDefaultUfw(const QString &content)
{
    bool blockAll = true;
    const QStringList lines = content.split(QLatin1Char('\n'));
    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        const qsizetype eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0)
            continue;
        const QString key = line.left(eq).trimmed();
        if (key != QLatin1String("DEFAULT_INPUT_POLICY"))
            continue;
        const QString val = stripQuotes(stripInlineComment(line.mid(eq + 1)));
        if (val.compare(QLatin1String("ACCEPT"), Qt::CaseInsensitive) == 0) {
            blockAll = false;
        } else if (val.compare(QLatin1String("DROP"), Qt::CaseInsensitive) == 0
                   || val.compare(QLatin1String("REJECT"), Qt::CaseInsensitive) == 0) {
            blockAll = true;
        }
    }
    return blockAll;
}

bool SecurityBridge::parseUfwBeforeRules(const QString &content)
{
    static const QRegularExpression kEchoDropRe(QStringLiteral(
        "^\\s*-A\\s+ufw-before-input\\s+-p\\s+icmp\\s+--icmp-type\\s+echo-request\\s+-j\\s+DROP(?:\\s|$)"));

    const QStringList lines = content.split(QLatin1Char('\n'));
    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        if (kEchoDropRe.match(line).hasMatch())
            return true;
    }
    return false;
}

bool SecurityBridge::scanPamForFprintd(const QString &pamDir)
{
    if (pamDir.isEmpty() || pamDir.contains(QChar::Null))
        return false;
    const QByteArray rootNative = QFile::encodeName(QDir::cleanPath(pamDir));
    int dirFd = -1;
    do {
        dirFd = ::open(rootNative.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } while (dirFd < 0 && errno == EINTR);
    if (dirFd < 0)
        return false;
    return scanPamDirFd(dirFd, 0);
}

QString SecurityBridge::mapPortalCategory(const QString &table, const QString &permId)
{
    if (table == QLatin1String("location"))
        return QStringLiteral("location");
    if (table == QLatin1String("devices")) {
        if (permId == QLatin1String("camera"))
            return QStringLiteral("camera");
        if (permId == QLatin1String("microphone") || permId == QLatin1String("audio"))
            return QStringLiteral("microphone");
        return {};
    }
    if (table == QLatin1String("screencast"))
        return QStringLiteral("screencast");
    if (table == QLatin1String("documents"))
        return QStringLiteral("files");
    if (table == QLatin1String("background"))
        return QStringLiteral("background");
    if (table == QLatin1String("notifications"))
        return QStringLiteral("notifications");
    return {};
}

QVariantMap SecurityBridge::privacyInfo() const
{
    return queryPrivacyInfo(
        QDBusConnection::sessionBus(),
        securitySystemBus(),
        envPathOr("LERP_ETC_ROOT", QLatin1String("/etc")),
        envPathOr("LERP_EFIVARS_ROOT", QLatin1String("/sys/firmware/efi/efivars")),
        capturePathDirs());
}

void SecurityBridge::refreshPrivacy()
{
    ensureEventsSubscribed();
    const QDBusConnection::BusType sysBusType = securitySystemBusType();
    const QString etcRoot = envPathOr("LERP_ETC_ROOT", QLatin1String("/etc"));
    const QString efiVarsRoot = envPathOr("LERP_EFIVARS_ROOT", QLatin1String("/sys/firmware/efi/efivars"));
    const QStringList pathDirs = capturePathDirs();

    m_async.run(
        QStringLiteral("privacy"),
        [sysBusType, etcRoot, efiVarsRoot, pathDirs]() {
            LerpDBus::ScopedConnection scopedSession(QDBusConnection::SessionBus, "lerp-sec-priv-sess");
            if (sysBusType == QDBusConnection::SessionBus) {
                return queryPrivacyInfo(
                    scopedSession.connection(), scopedSession.connection(),
                    etcRoot, efiVarsRoot, pathDirs);
            }
            LerpDBus::ScopedConnection scopedSys(sysBusType, "lerp-sec-priv-sys");
            return queryPrivacyInfo(
                scopedSession.connection(), scopedSys.connection(),
                etcRoot, efiVarsRoot, pathDirs);
        },
        [this](QVariantMap info) { emit privacyReady(info); });
}

void SecurityBridge::revokePortalPermission(const QString &table,
                                            const QString &permId,
                                            const QString &appId)
{
    ensureEventsSubscribed();
    const QString op = QStringLiteral("revokePortalPermission");
    if (table.isEmpty() || permId.isEmpty() || appId.isEmpty()
        || LerpDBus::hasControlChars(table) || LerpDBus::hasControlChars(permId)
        || LerpDBus::hasControlChars(appId)) {
        emit operationFinished(op, false, QStringLiteral("Invalid permission parameters."));
        return;
    }

    QDBusConnection sbus = QDBusConnection::sessionBus();
    if (!sbus.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("Session D-Bus is not available."));
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        QString::fromLatin1(kPermissionStoreService),
        QString::fromLatin1(kPermissionStorePath),
        QString::fromLatin1(kPermissionStoreInterface),
        QStringLiteral("DeletePermission"));
    msg << table << permId << appId;

    auto *watcher = new QDBusPendingCallWatcher(sbus.asyncCall(msg, kQueryTimeoutMs * 4), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() != QDBusMessage::ReplyMessage) {
                    const QString err = LerpDBus::formatError(
                        QDBusError(reply), QStringLiteral("Could not revoke permission."));
                    qCInfo(lcSecurityBridge) << op << "failed:" << err;
                    emit operationFinished(op, false, err);
                    return;
                }
                emit privacyChanged();
                emit operationFinished(op, true, QString());
            });
}

QVariantMap SecurityBridge::fingerprintInfo() const
{
    return queryFingerprintInfo(
        securitySystemBus(),
        envPathOr("LERP_PAM_DIR", QLatin1String("/etc/pam.d")),
        currentUserName(),
        capturePathDirs());
}

void SecurityBridge::refreshFingerprint()
{
    const QDBusConnection::BusType busType = securitySystemBusType();
    const QString pamDir = envPathOr("LERP_PAM_DIR", QLatin1String("/etc/pam.d"));
    const QString userName = currentUserName();
    const QStringList pathDirs = capturePathDirs();

    m_async.run(
        QStringLiteral("fingerprint"),
        [busType, pamDir, userName, pathDirs]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-sec-fp");
            return queryFingerprintInfo(scoped.connection(), pamDir, userName, pathDirs);
        },
        [this](QVariantMap info) { emit fingerprintReady(info); });
}

void SecurityBridge::deleteFingerprints(const QString &user)
{
    const QString op = QStringLiteral("deleteFingerprints");
    const QString targetUser = user.trimmed().isEmpty() ? currentUserName() : user.trimmed();
    if (LerpDBus::hasControlChars(user) || LerpDBus::hasControlChars(targetUser)) {
        emit operationFinished(op, false, QStringLiteral("Invalid user name."));
        return;
    }

    QDBusConnection bus = securitySystemBus();
    if (!bus.isConnected()) {
        emit operationFinished(op, false, QStringLiteral("System D-Bus is not available."));
        return;
    }

    const QString fprintSvc = QString::fromLatin1(kFprintService);
    QDBusMessage devMsg = QDBusMessage::createMethodCall(
        fprintSvc, QString::fromLatin1(kFprintManagerPath),
        QString::fromLatin1(kFprintManagerInterface), QStringLiteral("GetDevices"));

    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(devMsg, kQueryTimeoutMs * 2), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op, fprintSvc, targetUser](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
                    const QString err = LerpDBus::formatError(
                        QDBusError(reply), QStringLiteral("Could not access fingerprint reader."));
                    qCInfo(lcSecurityBridge) << op << "GetDevices failed:" << err;
                    emit operationFinished(op, false, err);
                    return;
                }

                const QStringList devices = extractObjectPathList(reply.arguments().at(0));
                if (devices.isEmpty()) {
                    emit operationFinished(op, false,
                                           QStringLiteral("No fingerprint reader detected."));
                    return;
                }

                const QString devicePath = devices.first();
                const QString deviceIface = QString::fromLatin1(kFprintDeviceInterface);

                // Always release the claimed device regardless of whether deletion succeeded.
                auto releaseAndFinish = [this, op, fprintSvc, devicePath, deviceIface](
                                            bool ok, const QString &err) {
                    auto finish = [this, op, ok, err]() {
                        if (ok)
                            emit fingerprintChanged();
                        emit operationFinished(op, ok, err);
                    };

                    QDBusConnection releaseBus = securitySystemBus();
                    if (!releaseBus.isConnected()) {
                        finish();
                        return;
                    }
                    QDBusMessage releaseMsg = QDBusMessage::createMethodCall(
                        fprintSvc, devicePath, deviceIface, QStringLiteral("Release"));
                    auto *releaseWatcher = new QDBusPendingCallWatcher(
                        releaseBus.asyncCall(releaseMsg, kQueryTimeoutMs * 2), this);
                    connect(releaseWatcher, &QDBusPendingCallWatcher::finished, this,
                            [finish](QDBusPendingCallWatcher *rw) {
                                rw->deleteLater();
                                finish();
                            });
                };

                sendInteractiveSystemCall(
                    fprintSvc, devicePath, deviceIface, QStringLiteral("Claim"), {targetUser}, op,
                    QStringLiteral("Could not claim fingerprint reader."),
                    [this, op, fprintSvc, devicePath, deviceIface,
                     releaseAndFinish](const QDBusMessage &) {
                        sendInteractiveSystemCall(
                            fprintSvc, devicePath, deviceIface,
                            QStringLiteral("DeleteEnrolledFingers2"), {}, op,
                            QStringLiteral("Could not remove enrolled fingerprints."),
                            [releaseAndFinish](const QDBusMessage &) {
                                releaseAndFinish(true, QString());
                            },
                            [releaseAndFinish](const QDBusError &, const QString &formatted) {
                                releaseAndFinish(false, formatted);
                            });
                    });
            });
}

QVariantMap SecurityBridge::firewallStatus() const
{
    return queryFirewallStatus(
        securitySystemBus(), envPathOr("LERP_ETC_ROOT", QLatin1String("/etc")), capturePathDirs());
}

void SecurityBridge::refreshFirewall()
{
    ensureEventsSubscribed();
    const QDBusConnection::BusType busType = securitySystemBusType();
    const QString etcRoot = envPathOr("LERP_ETC_ROOT", QLatin1String("/etc"));
    const QStringList pathDirs = capturePathDirs();

    m_async.run(
        QStringLiteral("firewall"),
        [busType, etcRoot, pathDirs]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-sec-fw");
            return queryFirewallStatus(scoped.connection(), etcRoot, pathDirs);
        },
        [this](QVariantMap info) { emit firewallReady(info); });
}

void SecurityBridge::cancelPending()
{
    m_async.cancelAll();
}

void SecurityBridge::sendInteractiveSystemCall(
    const QString &service,
    const QString &path,
    const QString &interface,
    const QString &method,
    const QVariantList &args,
    const QString &op,
    const QString &fallbackError,
    const std::function<void(const QDBusMessage &reply)> &onSuccess,
    const std::function<void(const QDBusError &err, const QString &formatted)> &onError)
{
    LerpDBus::callAsyncInteractive(
        this, securitySystemBus(), service, path, interface, method, args,
        [this, op, onSuccess](const QDBusMessage &reply) {
            if (onSuccess)
                onSuccess(reply);
            else
                emit operationFinished(op, true, QString());
        },
        [this, op, fallbackError, onError](const QDBusError &dbusErr) {
            const QString formatted = LerpDBus::formatError(dbusErr, fallbackError);
            qCInfo(lcSecurityBridge) << op << "failed:" << formatted;
            if (onError)
                onError(dbusErr, formatted);
            else
                emit operationFinished(op, false, formatted);
        },
        kInteractiveTimeoutMs);
}

void SecurityBridge::runPkexec(const QStringList &args,
                               const QString &op,
                               const QString &fallbackError)
{
    const QString pkexecPath = QStandardPaths::findExecutable(QStringLiteral("pkexec"));
    if (pkexecPath.isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("pkexec is not installed."));
        return;
    }

    auto *proc = new QProcess(this);
    auto completed = std::make_shared<bool>(false);

    connect(proc, &QProcess::errorOccurred, this,
            [this, proc, completed, op, fallbackError](QProcess::ProcessError procErr) {
                if (*completed)
                    return;
                if (procErr == QProcess::FailedToStart) {
                    *completed = true;
                    const QString err = proc->errorString().trimmed().isEmpty()
                        ? fallbackError
                        : proc->errorString().trimmed();
                    proc->deleteLater();
                    emit operationFinished(op, false, err);
                }
            });

    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc, completed, op, fallbackError](int exitCode, QProcess::ExitStatus status) {
                if (*completed)
                    return;
                *completed = true;
                const QString stderrText = QString::fromUtf8(proc->readAllStandardError());
                proc->deleteLater();

                if (status == QProcess::NormalExit && exitCode == 0) {
                    emit firewallChanged();
                    emit operationFinished(op, true, QString());
                    return;
                }

                const QString err = LerpDBus::formatPkexecError(exitCode, stderrText, fallbackError);
                qCInfo(lcSecurityBridge) << op << "pkexec failed:" << exitCode << err;
                emit operationFinished(op, false, err);
            });

    proc->start(pkexecPath, args);
}

void SecurityBridge::setFirewallEnabled(const QString &backend, bool enabled)
{
    ensureEventsSubscribed();
    const QString op = QStringLiteral("setFirewallEnabled");
    const QString be = backend.trimmed();
    const QString fallback = QStringLiteral("Could not update firewall state.");

    if (be == QLatin1String("firewalld")) {
        ensureSystemdJobSubscribed();

        const QString unit = QStringLiteral("firewalld.service");
        const QString enableMethod =
            enabled ? QStringLiteral("EnableUnitFiles") : QStringLiteral("DisableUnitFiles");
        const QVariantList enableArgs = enabled
            ? QVariantList{QStringList{unit}, false, true}
            : QVariantList{QStringList{unit}, false};
        const QString runMethod =
            enabled ? QStringLiteral("StartUnit") : QStringLiteral("StopUnit");

        sendInteractiveSystemCall(
            QString::fromLatin1(kSystemdService), QString::fromLatin1(kSystemdPath),
            QString::fromLatin1(kSystemdManagerInterface), enableMethod, enableArgs, op, fallback,
            [this, unit, runMethod, op, fallback](const QDBusMessage &) {
                ensureSystemdJobSubscribed();
                sendInteractiveSystemCall(
                    QString::fromLatin1(kSystemdService), QString::fromLatin1(kSystemdPath),
                    QString::fromLatin1(kSystemdManagerInterface), runMethod,
                    {unit, QStringLiteral("replace")}, op, fallback,
                    [this, op](const QDBusMessage &reply) {
                        const QString jobPath = reply.arguments().isEmpty()
                            ? QString()
                            : extractObjectPath(reply.arguments().at(0));
                        if (jobPath.isEmpty()) {
                            emit firewallChanged();
                            emit operationFinished(op, true, QString());
                            return;
                        }

                        for (qsizetype i = 0; i < m_recentCompletedJobs.size(); ++i) {
                            if (m_recentCompletedJobs.at(i).jobPath == jobPath) {
                                const CompletedFirewallJob completed =
                                    m_recentCompletedJobs.takeAt(i);
                                finishFirewallJob(op, completed.result);
                                return;
                            }
                        }

                        auto existing = m_pendingFirewallJobs.find(jobPath);
                        if (existing != m_pendingFirewallJobs.end()) {
                            if (existing.value().timeout) {
                                existing.value().timeout->stop();
                                existing.value().timeout->deleteLater();
                            }
                            m_pendingFirewallJobs.erase(existing);
                        }

                        auto *timer = new QTimer(this);
                        timer->setSingleShot(true);
                        timer->setInterval(kSystemdJobTimeoutMs);
                        connect(timer, &QTimer::timeout, this, [this, jobPath]() {
                            auto it = m_pendingFirewallJobs.find(jobPath);
                            if (it == m_pendingFirewallJobs.end())
                                return;
                            PendingFirewallJob pending = it.value();
                            m_pendingFirewallJobs.erase(it);
                            if (pending.timeout)
                                pending.timeout->deleteLater();
                            emit firewallChanged();
                            emit operationFinished(
                                pending.op, false,
                                QStringLiteral(
                                    "Timed out waiting for firewalld systemd job to complete."));
                        });

                        m_pendingFirewallJobs.insert(jobPath, PendingFirewallJob{op, timer});
                        timer->start();
                    },
                    [this, op](const QDBusError &, const QString &err) {
                        emit firewallChanged();
                        emit operationFinished(op, false, err);
                    });
            });
        return;
    }

    if (be == QLatin1String("ufw")) {
        sendInteractiveSystemCall(
            QString::fromLatin1(kSysHelperService),
            QString::fromLatin1(kSysHelperPath),
            QString::fromLatin1(kSysHelperInterface),
            QStringLiteral("SetUfwEnabled"),
            {enabled},
            op, fallback,
            [this, op](const QDBusMessage &) {
                emit firewallChanged();
                emit operationFinished(op, true, QString());
            },
            [this, enabled, op, fallback](const QDBusError &err, const QString &formatted) {
                if (LerpDBus::isServiceUnavailable(err)) {
                    if (enabled) {
                        runPkexec({QStringLiteral("/bin/sh"), QStringLiteral("-c"),
                                   QStringLiteral("ufw --force enable && (systemctl enable --now ufw 2>/dev/null || true)")},
                                  op, fallback);
                    } else {
                        runPkexec({QStringLiteral("ufw"), QStringLiteral("disable")}, op, fallback);
                    }
                    return;
                }
                emit operationFinished(op, false, formatted);
            });
        return;
    }

    emit operationFinished(op, false, QStringLiteral("No supported firewall backend."));
}

void SecurityBridge::setFirewallOptions(const QString &backend,
                                        bool blockAll,
                                        bool stealth,
                                        bool logging)
{
    ensureEventsSubscribed();
    const QString op = QStringLiteral("setFirewallOptions");
    const QString be = backend.trimmed();
    const QString fallback = QStringLiteral("Could not update firewall settings.");

    if (be == QLatin1String("firewalld")) {
        const QString svc = QString::fromLatin1(kFirewallDService);
        const QString path = QString::fromLatin1(kFirewallDPath);
        const QString iface = QString::fromLatin1(kFirewallDInterface);
        const QString targetZone = blockAll ? QStringLiteral("drop") : QStringLiteral("public");
        const QString logValue = logging ? QStringLiteral("all") : QStringLiteral("off");
        const QString icmpMethod =
            stealth ? QStringLiteral("addIcmpBlock") : QStringLiteral("removeIcmpBlock");

        auto failAfterPartial = [this, op](const QDBusError &, const QString &err) {
            emit firewallChanged();
            emit operationFinished(op, false, err);
        };

        auto doReload = [this, svc, path, iface, op, fallback, failAfterPartial]() {
            sendInteractiveSystemCall(
                svc, path, iface, QStringLiteral("reload"), {}, op, fallback,
                [this, op](const QDBusMessage &) {
                    emit firewallChanged();
                    emit operationFinished(op, true, QString());
                },
                failAfterPartial);
        };

        auto doZoneIcmp = [this, svc, targetZone, icmpMethod, op, fallback, doReload,
                           failAfterPartial]() {
            sendInteractiveSystemCall(
                svc, QString::fromLatin1(kFirewallDConfigPath),
                QString::fromLatin1(kFirewallDConfigInterface), QStringLiteral("getZoneByName"),
                {targetZone}, op, fallback,
                [this, svc, icmpMethod, op, fallback, doReload,
                 failAfterPartial](const QDBusMessage &zoneReply) {
                    const QString zonePath = zoneReply.arguments().isEmpty()
                        ? QString()
                        : extractObjectPath(zoneReply.arguments().at(0));
                    if (zonePath.isEmpty()) {
                        doReload();
                        return;
                    }
                    sendInteractiveSystemCall(
                        svc, zonePath, QString::fromLatin1(kFirewallDConfigZoneInterface),
                        icmpMethod, {QStringLiteral("echo-request")}, op, fallback,
                        [doReload](const QDBusMessage &) { doReload(); },
                        [doReload, failAfterPartial](const QDBusError &err, const QString &formatted) {
                            if (dbusErrorContains(err, QLatin1String("ALREADY_ENABLED"))
                                || dbusErrorContains(err, QLatin1String("NOT_ENABLED"))) {
                                doReload();
                                return;
                            }
                            failAfterPartial(err, formatted);
                        });
                },
                failAfterPartial);
        };

        auto doLogDenied = [this, svc, path, iface, logValue, op, fallback, doZoneIcmp,
                            failAfterPartial]() {
            sendInteractiveSystemCall(
                svc, path, iface, QStringLiteral("setLogDenied"), {logValue}, op, fallback,
                [doZoneIcmp](const QDBusMessage &) { doZoneIcmp(); },
                [doZoneIcmp, failAfterPartial](const QDBusError &err, const QString &formatted) {
                    if (dbusErrorContains(err, QLatin1String("ALREADY_SET"))) {
                        doZoneIcmp();
                        return;
                    }
                    failAfterPartial(err, formatted);
                });
        };

        sendInteractiveSystemCall(
            svc, path, iface, QStringLiteral("setDefaultZone"), {targetZone}, op, fallback,
            [doLogDenied](const QDBusMessage &) { doLogDenied(); },
            [this, op, doLogDenied](const QDBusError &err, const QString &formatted) {
                if (dbusErrorContains(err, QLatin1String("ZONE_ALREADY_SET"))) {
                    doLogDenied();
                    return;
                }
                emit operationFinished(op, false, formatted);
            });
        return;
    }

    if (be == QLatin1String("ufw")) {
        sendInteractiveSystemCall(
            QString::fromLatin1(kSysHelperService),
            QString::fromLatin1(kSysHelperPath),
            QString::fromLatin1(kSysHelperInterface),
            QStringLiteral("SetUfwOptions"),
            {blockAll, stealth, logging},
            op, fallback,
            [this, op](const QDBusMessage &) {
                emit firewallChanged();
                emit operationFinished(op, true, QString());
            },
            [this, blockAll, stealth, logging, op, fallback](
                const QDBusError &err, const QString &formatted) {
                if (LerpDBus::isServiceUnavailable(err)) {
                    static const QString kUfwOptionsScript = QStringLiteral(
                        "set -e\n"
                        "if [ \"$1\" = \"1\" ]; then ufw default deny incoming; else ufw default allow incoming; fi\n"
                        "if [ \"$3\" = \"1\" ]; then ufw logging low; else ufw logging off; fi\n"
                        "if [ -w /etc/ufw/before.rules ]; then\n"
                        "  if [ \"$2\" = \"1\" ]; then\n"
                        "    sed -i '/-A ufw-before-input -p icmp --icmp-type echo-request -j/s/ACCEPT/DROP/' /etc/ufw/before.rules\n"
                        "  else\n"
                        "    sed -i '/-A ufw-before-input -p icmp --icmp-type echo-request -j/s/DROP/ACCEPT/' /etc/ufw/before.rules\n"
                        "  fi\n"
                        "fi\n"
                        "ufw reload\n");

                    runPkexec({QStringLiteral("/bin/sh"), QStringLiteral("-c"), kUfwOptionsScript,
                               QStringLiteral("ufw-opts"),
                               blockAll ? QStringLiteral("1") : QStringLiteral("0"),
                               stealth ? QStringLiteral("1") : QStringLiteral("0"),
                               logging ? QStringLiteral("1") : QStringLiteral("0")},
                              op, fallback);
                    return;
                }
                emit operationFinished(op, false, formatted);
            });
        return;
    }

    emit operationFinished(op, false, QStringLiteral("No supported firewall backend."));
}
