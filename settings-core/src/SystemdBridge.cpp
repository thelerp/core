#include "SystemdBridge.h"
#include "DBusHelpers.h"

#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QLoggingCategory>
#include <QNetworkAddressEntry>
#include <QNetworkInterface>
#include <QRegularExpression>
#include <QSet>
#include <QSysInfo>
#include <QTimer>

#include <algorithm>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pwd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

Q_LOGGING_CATEGORY(lcSystemdBridge, "lerp.system.systemd", QtInfoMsg)

namespace {

constexpr int kQueryTimeoutMs = 1500;
constexpr int kInteractiveTimeoutMs = 120000;
constexpr int kJobTimeoutMs = 30000;
constexpr int kMaxRecentCompletedJobs = 16;

constexpr auto kPropsInterface = "org.freedesktop.DBus.Properties";

constexpr auto kTimedatePath = "/org/freedesktop/timedate1";
constexpr auto kTimedateInterface = "org.freedesktop.timedate1";

constexpr auto kHostnamePath = "/org/freedesktop/hostname1";
constexpr auto kHostnameInterface = "org.freedesktop.hostname1";

constexpr auto kLocalePath = "/org/freedesktop/locale1";
constexpr auto kLocaleInterface = "org.freedesktop.locale1";

constexpr auto kSystemdPath = "/org/freedesktop/systemd1";
constexpr auto kSystemdManagerInterface = "org.freedesktop.systemd1.Manager";
constexpr auto kSystemdUnitInterface = "org.freedesktop.systemd1.Unit";

QDBusConnection::BusType systemdBusType()
{
    if (qEnvironmentVariable("LERP_SYSTEMD_BUS") == QLatin1String("session"))
        return QDBusConnection::SessionBus;
    return QDBusConnection::SystemBus;
}

QDBusConnection systemdBus()
{
    return systemdBusType() == QDBusConnection::SessionBus
        ? QDBusConnection::sessionBus()
        : QDBusConnection::systemBus();
}

QString serviceName(const char *envVar, const char *fallback)
{
    const QString override = qEnvironmentVariable(envVar);
    return override.isEmpty() ? QString::fromLatin1(fallback) : override;
}

QString timedateService()
{
    return serviceName("LERP_TIMEDATE_SERVICE", "org.freedesktop.timedate1");
}

QString hostnameService()
{
    return serviceName("LERP_HOSTNAME_SERVICE", "org.freedesktop.hostname1");
}

QString localeService()
{
    return serviceName("LERP_LOCALE_SERVICE", "org.freedesktop.locale1");
}

QString systemdService()
{
    return serviceName("LERP_SYSTEMD_SERVICE", "org.freedesktop.systemd1");
}

QString readTrimmedFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(file.readAll()).trimmed();
}

bool isExcludedTimezone(const QString &zone)
{
    if (zone.isEmpty() || zone.startsWith(QLatin1Char('/'))
        || zone.contains(QLatin1String(".."))) {
        return true;
    }
    if (zone == QLatin1String("Factory") || zone == QLatin1String("localtime")
        || zone == QLatin1String("posixrules")) {
        return true;
    }
    if (zone.startsWith(QLatin1String("posix/"))
        || zone.startsWith(QLatin1String("right/"))) {
        return true;
    }
    return false;
}

QByteArray nextToken(QByteArrayView line, qsizetype &pos)
{
    const qsizetype len = line.size();
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t'))
        ++pos;
    const qsizetype start = pos;
    while (pos < len && line[pos] != ' ' && line[pos] != '\t'
           && line[pos] != '\r' && line[pos] != '\n') {
        ++pos;
    }
    return line.sliced(start, pos - start).toByteArray();
}

bool hasTzifMagic(const QString &filePath)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    char magic[4] = {};
    return file.read(magic, 4) == 4 && magic[0] == 'T' && magic[1] == 'Z'
        && magic[2] == 'i' && magic[3] == 'f';
}

QString stripQuotes(const QString &value)
{
    QString s = value.trimmed();
    if (s.size() >= 2
        && ((s.startsWith(QLatin1Char('"')) && s.endsWith(QLatin1Char('"')))
            || (s.startsWith(QLatin1Char('\'')) && s.endsWith(QLatin1Char('\''))))) {
        return s.mid(1, s.size() - 2);
    }
    return s;
}

QString extractLangFromList(const QStringList &entries)
{
    QString lang;
    for (const QString &entry : entries) {
        if (entry.startsWith(QLatin1String("LANG=")))
            lang = stripQuotes(entry.mid(5));
    }
    return lang;
}

QString readFallbackHostname()
{
    QString host = readTrimmedFile(QStringLiteral("/etc/hostname"));
    if (!host.isEmpty())
        return host.section(QLatin1Char('\n'), 0, 0).trimmed();
    return QSysInfo::machineHostName().trimmed();
}

QString currentUserName()
{
    if (const struct passwd *pw = ::getpwuid(::getuid())) {
        if (pw->pw_name && pw->pw_name[0] != '\0')
            return QString::fromLocal8Bit(pw->pw_name);
    }
    return qEnvironmentVariable("USER");
}

bool isVirtualInterfaceName(const QString &name)
{
    return name.startsWith(QLatin1String("docker"))
        || name.startsWith(QLatin1String("br-"))
        || name.startsWith(QLatin1String("veth"))
        || name.startsWith(QLatin1String("virbr"))
        || name.startsWith(QLatin1String("cni"))
        || name.startsWith(QLatin1String("flannel"))
        || name.startsWith(QLatin1String("podman"))
        || name.startsWith(QLatin1String("tun"))
        || name.startsWith(QLatin1String("tap"))
        || name.startsWith(QLatin1String("wg"))
        || name.startsWith(QLatin1String("tailscale"))
        || name.startsWith(QLatin1String("zt"))
        || name.startsWith(QLatin1String("lxc"))
        || name.startsWith(QLatin1String("incus"))
        || name.startsWith(QLatin1String("kube"))
        || name.startsWith(QLatin1String("dummy"));
}

QString probeDefaultRouteIpv4()
{
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return {};

    struct sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    if (::inet_pton(AF_INET, "1.1.1.1", &dst.sin_addr) != 1) {
        ::close(fd);
        return {};
    }

    if (::connect(fd, reinterpret_cast<const struct sockaddr *>(&dst), sizeof(dst)) != 0) {
        ::close(fd);
        return {};
    }

    struct sockaddr_in local{};
    socklen_t len = sizeof(local);
    if (::getsockname(fd, reinterpret_cast<struct sockaddr *>(&local), &len) != 0) {
        ::close(fd);
        return {};
    }
    ::close(fd);

    char buf[INET_ADDRSTRLEN] = {};
    if (!::inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf)))
        return {};

    const QHostAddress addr(QString::fromLatin1(buf));
    if (addr.isNull() || addr.isLoopback() || addr.isLinkLocal())
        return {};
    return addr.toString();
}

QStringList localIpv4Addresses()
{
    QStringList primary;
    QStringList secondary;
    QStringList linkLocal;

    const QList<QNetworkInterface> interfaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface &iface : interfaces) {
        const auto flags = iface.flags();
        if (!flags.testFlag(QNetworkInterface::IsUp)
            || !flags.testFlag(QNetworkInterface::IsRunning)
            || flags.testFlag(QNetworkInterface::IsLoopBack)) {
            continue;
        }
        const bool isVirtual = isVirtualInterfaceName(iface.name());
        const QList<QNetworkAddressEntry> entries = iface.addressEntries();
        for (const QNetworkAddressEntry &entry : entries) {
            const QHostAddress ip = entry.ip();
            if (ip.protocol() != QAbstractSocket::IPv4Protocol || ip.isNull() || ip.isLoopback())
                continue;
            const QString addr = ip.toString();
            if (ip.isLinkLocal()) {
                if (!linkLocal.contains(addr))
                    linkLocal.append(addr);
            } else if (isVirtual) {
                if (!secondary.contains(addr))
                    secondary.append(addr);
            } else {
                if (!primary.contains(addr))
                    primary.append(addr);
            }
        }
    }

    const QString defaultIp = probeDefaultRouteIpv4();
    QStringList result;
    if (!defaultIp.isEmpty() && (primary.contains(defaultIp) || !secondary.contains(defaultIp)))
        result.append(defaultIp);
    for (const QString &addr : primary) {
        if (!result.contains(addr))
            result.append(addr);
    }
    if (!defaultIp.isEmpty() && !result.contains(defaultIp))
        result.append(defaultIp);
    for (const QString &addr : secondary) {
        if (!result.contains(addr))
            result.append(addr);
    }
    for (const QString &addr : linkLocal) {
        if (!result.contains(addr))
            result.append(addr);
    }
    return result;
}

bool unitFileExistsOnDisk(const QString &unit)
{
    if (!SystemdBridge::isValidUnitName(unit))
        return false;
    static const QStringList kDirs = {
        QStringLiteral("/etc/systemd/system"),
        QStringLiteral("/usr/lib/systemd/system"),
        QStringLiteral("/lib/systemd/system"),
    };
    for (const QString &dir : kDirs) {
        if (QFileInfo::exists(dir + QLatin1Char('/') + unit))
            return true;
    }
    return false;
}

bool isEnabledFileState(const QString &state)
{
    return state == QLatin1String("enabled")
        || state == QLatin1String("enabled-runtime")
        || state == QLatin1String("alias")
        || state == QLatin1String("static")
        || state == QLatin1String("indirect")
        || state == QLatin1String("generated");
}

QVariantMap queryTimedateOnBus(const QDBusConnection &bus, const QString &service)
{
    const auto propsOpt = LerpDBus::getAllProperties(
        bus, service, QString::fromLatin1(kTimedatePath),
        QString::fromLatin1(kTimedateInterface), kQueryTimeoutMs);

    QVariantMap result;
    if (propsOpt) {
        const QVariantMap &props = *propsOpt;
        QString tz = props.value(QStringLiteral("Timezone")).toString();
        if (tz.isEmpty())
            tz = SystemdBridge::readLocalTimezone();
        result.insert(QStringLiteral("available"), true);
        result.insert(QStringLiteral("timezone"), tz);
        result.insert(QStringLiteral("ntp"), props.value(QStringLiteral("NTP")).toBool());
        result.insert(QStringLiteral("ntpSynchronized"),
                      props.value(QStringLiteral("NTPSynchronized")).toBool());
        result.insert(QStringLiteral("canNtp"), props.value(QStringLiteral("CanNTP")).toBool());
        return result;
    }

    result.insert(QStringLiteral("available"), false);
    result.insert(QStringLiteral("timezone"), SystemdBridge::readLocalTimezone());
    result.insert(QStringLiteral("ntp"), false);
    result.insert(QStringLiteral("ntpSynchronized"), false);
    result.insert(QStringLiteral("canNtp"), false);
    return result;
}

QStringList queryTimezones(const QDBusConnection *bus, const QString &service,
                           const QString &zoneDirOverride)
{
    if (zoneDirOverride.isEmpty() && bus && bus->isConnected()) {
        QDBusMessage msg = QDBusMessage::createMethodCall(
            service, QString::fromLatin1(kTimedatePath),
            QString::fromLatin1(kTimedateInterface), QStringLiteral("ListTimezones"));
        const QDBusMessage reply = bus->call(msg, QDBus::Block, kQueryTimeoutMs);
        if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
            const QStringList zones = LerpDBus::variantToStringList(reply.arguments().at(0));
            if (!zones.isEmpty())
                return zones;
        }
    }

    const QString zoneRoot = zoneDirOverride.isEmpty()
        ? QStringLiteral("/usr/share/zoneinfo")
        : zoneDirOverride;

    QStringList zones = SystemdBridge::parseTzDataZi(zoneRoot + QStringLiteral("/tzdata.zi"));
    if (!zones.isEmpty())
        return zones;
    return SystemdBridge::scanZoneinfoDir(zoneRoot);
}

QVariantMap queryHostnameOnBus(const QDBusConnection &bus, const QString &service)
{
    const auto propsOpt = LerpDBus::getAllProperties(
        bus, service, QString::fromLatin1(kHostnamePath),
        QString::fromLatin1(kHostnameInterface), kQueryTimeoutMs);

    QVariantMap result;
    if (propsOpt) {
        const QVariantMap &props = *propsOpt;
        QString hostname = props.value(QStringLiteral("Hostname")).toString();
        QString staticName = props.value(QStringLiteral("StaticHostname")).toString();
        const QString prettyName = props.value(QStringLiteral("PrettyHostname")).toString();
        if (staticName.isEmpty())
            staticName = hostname.isEmpty() ? readFallbackHostname() : hostname;
        if (hostname.isEmpty())
            hostname = staticName;

        result.insert(QStringLiteral("available"), true);
        result.insert(QStringLiteral("hostname"), hostname);
        result.insert(QStringLiteral("staticHostname"), staticName);
        result.insert(QStringLiteral("prettyHostname"), prettyName);
        result.insert(QStringLiteral("chassis"), props.value(QStringLiteral("Chassis")).toString());
        result.insert(QStringLiteral("iconName"), props.value(QStringLiteral("IconName")).toString());
        return result;
    }

    const QString fallback = readFallbackHostname();
    result.insert(QStringLiteral("available"), false);
    result.insert(QStringLiteral("hostname"), fallback);
    result.insert(QStringLiteral("staticHostname"), fallback);
    result.insert(QStringLiteral("prettyHostname"), QString());
    result.insert(QStringLiteral("chassis"), QString());
    result.insert(QStringLiteral("iconName"), QString());
    return result;
}

QVariantMap queryLocaleOnBus(const QDBusConnection &bus, const QString &service,
                             const QString &envLang)
{
    const auto propsOpt = LerpDBus::getAllProperties(
        bus, service, QString::fromLatin1(kLocalePath),
        QString::fromLatin1(kLocaleInterface), kQueryTimeoutMs);

    QVariantMap result;
    if (propsOpt) {
        const QVariantMap &props = *propsOpt;
        const QStringList localeList = LerpDBus::variantToStringList(props.value(QStringLiteral("Locale")));
        QString lang = extractLangFromList(localeList);
        QString source = QStringLiteral("locale1");
        if (lang.isEmpty()) {
            const QVariantMap conf = SystemdBridge::parseLocaleConf();
            lang = conf.value(QStringLiteral("lang")).toString();
            if (!lang.isEmpty())
                source = QStringLiteral("locale.conf");
        }
        if (lang.isEmpty()) {
            lang = envLang;
            source = QStringLiteral("env");
        }

        result.insert(QStringLiteral("available"), true);
        result.insert(QStringLiteral("lang"), lang);
        result.insert(QStringLiteral("localeList"), localeList);
        result.insert(QStringLiteral("vconsoleKeymap"),
                      props.value(QStringLiteral("VConsoleKeymap")).toString());
        result.insert(QStringLiteral("x11Layout"),
                      props.value(QStringLiteral("X11Layout")).toString());
        result.insert(QStringLiteral("source"), source);
        return result;
    }

    const QVariantMap conf = SystemdBridge::parseLocaleConf();
    QString lang = conf.value(QStringLiteral("lang")).toString();
    QStringList localeList = conf.value(QStringLiteral("localeList")).toStringList();
    QString source = QStringLiteral("locale.conf");
    if (lang.isEmpty()) {
        lang = envLang;
        source = QStringLiteral("env");
    }

    result.insert(QStringLiteral("available"), false);
    result.insert(QStringLiteral("lang"), lang);
    result.insert(QStringLiteral("localeList"), localeList);
    result.insert(QStringLiteral("vconsoleKeymap"), QString());
    result.insert(QStringLiteral("x11Layout"), QString());
    result.insert(QStringLiteral("source"), source);
    return result;
}

bool querySystemdAvailableOnBus(const QDBusConnection &bus, const QString &svc)
{
    const auto state = LerpDBus::getProperty(
        bus, svc, QString::fromLatin1(kSystemdPath),
        QString::fromLatin1(kSystemdManagerInterface), QStringLiteral("SystemState"),
        kQueryTimeoutMs);
    if (!state)
        return false;
    const QString s = state->toString();
    return !s.isEmpty() && s != QLatin1String("offline");
}

QVariantMap queryUnitStatusOnBus(const QDBusConnection &bus, const QString &svc, const QString &unit)
{
    QVariantMap result;
    result.insert(QStringLiteral("exists"), false);
    result.insert(QStringLiteral("installed"), false);
    result.insert(QStringLiteral("enabled"), false);
    result.insert(QStringLiteral("active"), false);
    result.insert(QStringLiteral("activeState"), QString());
    result.insert(QStringLiteral("subState"), QString());
    result.insert(QStringLiteral("unitFileState"), QString());
    result.insert(QStringLiteral("loadState"), QString());

    const QString trimmed = unit.trimmed();
    if (!SystemdBridge::isValidUnitName(trimmed))
        return result;

    bool systemdReachable = false;

    if (bus.isConnected()) {
        QString unitFileState;
        {
            QDBusMessage msg = QDBusMessage::createMethodCall(
                svc, QString::fromLatin1(kSystemdPath),
                QString::fromLatin1(kSystemdManagerInterface),
                QStringLiteral("GetUnitFileState"));
            msg << trimmed;
            const QDBusMessage reply = bus.call(msg, QDBus::Block, kQueryTimeoutMs);
            if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
                systemdReachable = true;
                unitFileState = reply.arguments().at(0).toString();
            } else if (reply.errorName() != QLatin1String("org.freedesktop.DBus.Error.ServiceUnknown")
                       && reply.errorName() != QLatin1String("org.freedesktop.DBus.Error.NoReply")
                       && reply.errorName() != QLatin1String("org.freedesktop.DBus.Error.NameHasNoOwner")) {
                systemdReachable = true;
            }
        }

        QString loadState;
        QString activeState;
        QString subState;
        {
            QDBusMessage msg = QDBusMessage::createMethodCall(
                svc, QString::fromLatin1(kSystemdPath),
                QString::fromLatin1(kSystemdManagerInterface), QStringLiteral("LoadUnit"));
            msg << trimmed;
            const QDBusMessage reply = bus.call(msg, QDBus::Block, kQueryTimeoutMs);
            if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
                systemdReachable = true;
                const QString unitPath = reply.arguments().at(0).value<QDBusObjectPath>().path();
                if (!unitPath.isEmpty()) {
                    if (const auto props = LerpDBus::getAllProperties(
                            bus, svc, unitPath, QString::fromLatin1(kSystemdUnitInterface),
                            kQueryTimeoutMs)) {
                        loadState = props->value(QStringLiteral("LoadState")).toString();
                        activeState = props->value(QStringLiteral("ActiveState")).toString();
                        subState = props->value(QStringLiteral("SubState")).toString();
                        if (unitFileState.isEmpty())
                            unitFileState = props->value(QStringLiteral("UnitFileState")).toString();
                    }
                }
            }
        }

        if (systemdReachable) {
            const bool installed = (loadState == QLatin1String("loaded"));
            const bool exists = installed
                || (!loadState.isEmpty() && loadState != QLatin1String("not-found"))
                || !unitFileState.isEmpty();
            const bool enabled = isEnabledFileState(unitFileState);
            const bool active = activeState == QLatin1String("active")
                || activeState == QLatin1String("reloading");

            result.insert(QStringLiteral("exists"), exists);
            result.insert(QStringLiteral("installed"), installed);
            result.insert(QStringLiteral("enabled"), enabled);
            result.insert(QStringLiteral("active"), active);
            result.insert(QStringLiteral("activeState"), activeState);
            result.insert(QStringLiteral("subState"), subState);
            result.insert(QStringLiteral("unitFileState"), unitFileState);
            result.insert(QStringLiteral("loadState"), loadState);
            return result;
        }
    }

    const bool onDisk = unitFileExistsOnDisk(trimmed);
    result.insert(QStringLiteral("exists"), onDisk);
    result.insert(QStringLiteral("installed"), onDisk);
    return result;
}

QVariantMap resolveServiceGroupOnBus(const QDBusConnection &bus, const QString &systemdSvc,
                                     const QStringList &candidates, bool systemdOk)
{
    QVariantMap out;
    out.insert(QStringLiteral("installed"), false);
    out.insert(QStringLiteral("active"), false);
    out.insert(QStringLiteral("enabled"), false);
    out.insert(QStringLiteral("unit"), QString());
    out.insert(QStringLiteral("activeState"), QString());
    out.insert(QStringLiteral("subState"), QString());
    out.insert(QStringLiteral("unitFileState"), QString());

    for (const QString &candidate : candidates) {
        if (systemdOk) {
            const QVariantMap st = queryUnitStatusOnBus(bus, systemdSvc, candidate);
            if (st.value(QStringLiteral("installed")).toBool()) {
                out.insert(QStringLiteral("installed"), true);
                out.insert(QStringLiteral("active"), st.value(QStringLiteral("active")).toBool());
                out.insert(QStringLiteral("enabled"), st.value(QStringLiteral("enabled")).toBool());
                out.insert(QStringLiteral("unit"), candidate);
                out.insert(QStringLiteral("activeState"),
                           st.value(QStringLiteral("activeState")).toString());
                out.insert(QStringLiteral("subState"),
                           st.value(QStringLiteral("subState")).toString());
                out.insert(QStringLiteral("unitFileState"),
                           st.value(QStringLiteral("unitFileState")).toString());
                return out;
            }
        } else if (unitFileExistsOnDisk(candidate)) {
            out.insert(QStringLiteral("installed"), true);
            out.insert(QStringLiteral("unit"), candidate);
            return out;
        }
    }

    return out;
}

QVariantMap querySharingOnBus(const QDBusConnection &bus, const QString &systemdSvc,
                              const QString &hostnameSvc, const QString &user)
{
    const bool systemdOk = querySystemdAvailableOnBus(bus, systemdSvc);
    const QVariantMap host = queryHostnameOnBus(bus, hostnameSvc);
    QString staticHost = host.value(QStringLiteral("staticHostname")).toString();
    if (staticHost.isEmpty())
        staticHost = host.value(QStringLiteral("hostname")).toString();
    if (staticHost.isEmpty())
        staticHost = readFallbackHostname();

    QString prettyHost = host.value(QStringLiteral("prettyHostname")).toString();
    if (prettyHost.isEmpty())
        prettyHost = staticHost;

    const QStringList ips = localIpv4Addresses();
    const QString primaryIp = ips.isEmpty() ? QString() : ips.first();

    const QVariantMap ssh = resolveServiceGroupOnBus(
        bus, systemdSvc, {QStringLiteral("sshd.service"), QStringLiteral("ssh.service")}, systemdOk);
    const QVariantMap rdp = resolveServiceGroupOnBus(
        bus, systemdSvc,
        {QStringLiteral("xrdp.service"), QStringLiteral("gnome-remote-desktop.service"),
         QStringLiteral("wayvnc.service")},
        systemdOk);
    const QVariantMap smb = resolveServiceGroupOnBus(
        bus, systemdSvc, {QStringLiteral("smb.service"), QStringLiteral("smbd.service")}, systemdOk);
    const QVariantMap mdns = resolveServiceGroupOnBus(
        bus, systemdSvc, {QStringLiteral("avahi-daemon.service")}, systemdOk);

    QVariantMap result;
    result.insert(QStringLiteral("systemdOk"), systemdOk);
    result.insert(QStringLiteral("hostname"), staticHost);
    result.insert(QStringLiteral("staticHostname"), staticHost);
    result.insert(QStringLiteral("pretty"), prettyHost);
    result.insert(QStringLiteral("prettyHostname"), prettyHost);
    result.insert(QStringLiteral("user"), user);
    result.insert(QStringLiteral("ip"), primaryIp);
    result.insert(QStringLiteral("localIps"), ips);

    auto insertService = [&result](const QString &prefix, const QVariantMap &svc) {
        result.insert(prefix, svc);
        result.insert(prefix + QStringLiteral("Installed"),
                      svc.value(QStringLiteral("installed")).toBool());
        result.insert(prefix + QStringLiteral("Active"),
                      svc.value(QStringLiteral("active")).toBool());
        result.insert(prefix + QStringLiteral("Enabled"),
                      svc.value(QStringLiteral("enabled")).toBool());
        result.insert(prefix + QStringLiteral("Unit"),
                      svc.value(QStringLiteral("unit")).toString());
    };

    insertService(QStringLiteral("ssh"), ssh);
    insertService(QStringLiteral("rdp"), rdp);
    insertService(QStringLiteral("smb"), smb);
    insertService(QStringLiteral("mdns"), mdns);

    return result;
}

} // namespace

bool SystemdBridge::isValidUnitName(const QString &unit)
{
    if (unit.isEmpty() || unit.size() > 256)
        return false;
    if (unit.contains(QLatin1Char('/')) || unit.contains(QLatin1String("..")))
        return false;
    if (LerpDBus::hasControlChars(unit))
        return false;
    static const QRegularExpression re(
        QStringLiteral("\\A[A-Za-z0-9:_.-]+\\.(service|timer|socket)\\z"));
    return re.match(unit).hasMatch();
}

bool SystemdBridge::isAllowedManagedUnit(const QString &unit)
{
    static const QSet<QString> kAllowedUnits = {
        QStringLiteral("sshd.service"),
        QStringLiteral("ssh.service"),
        QStringLiteral("smb.service"),
        QStringLiteral("smbd.service"),
        QStringLiteral("avahi-daemon.service"),
        QStringLiteral("xrdp.service"),
        QStringLiteral("gnome-remote-desktop.service"),
        QStringLiteral("wayvnc.service"),
        QStringLiteral("pacman-sync.timer"),
        QStringLiteral("pkgfile-update.timer"),
        QStringLiteral("pamac-cleancache.timer"),
        QStringLiteral("archlinux-keyring-wkd-sync.timer"),
        QStringLiteral("dnf5-automatic.timer"),
        QStringLiteral("dnf-makecache.timer"),
        QStringLiteral("apt-daily-upgrade.timer"),
        QStringLiteral("flatpak-update.timer"),
        QStringLiteral("unattended-upgrades.service"),
    };
    return kAllowedUnits.contains(unit);
}

bool SystemdBridge::isValidStaticHostname(const QString &hostname)
{
    if (hostname.isEmpty() || hostname.size() > 63)
        return false;
    static const QRegularExpression re(
        QStringLiteral("\\A[A-Za-z0-9]([A-Za-z0-9-]{0,61}[A-Za-z0-9])?\\z"));
    return re.match(hostname).hasMatch();
}

bool SystemdBridge::isValidPrettyHostname(const QString &hostname)
{
    return hostname.size() <= 64 && !LerpDBus::hasControlChars(hostname);
}

bool SystemdBridge::isValidLocale(const QString &locale)
{
    QString value = locale;
    if (value.startsWith(QLatin1String("LANG=")))
        value = value.mid(5);
    static const QRegularExpression re(QStringLiteral("\\A[A-Za-z0-9_@.-]{1,64}\\z"));
    return re.match(value).hasMatch();
}

bool SystemdBridge::isValidTimezoneName(const QString &tz)
{
    if (tz.isEmpty() || tz.size() > 128)
        return false;
    if (tz.startsWith(QLatin1Char('/')) || tz.contains(QLatin1String("..")))
        return false;
    if (LerpDBus::hasControlChars(tz) || tz.contains(QLatin1Char(' ')))
        return false;
    static const QRegularExpression re(
        QStringLiteral("\\A[A-Za-z0-9_+-]+(/[A-Za-z0-9_+-]+)*\\z"));
    return re.match(tz).hasMatch();
}

SystemdBridge::SystemdBridge(QObject *parent)
    : QObject(parent)
{
}

SystemdBridge::~SystemdBridge()
{
    m_async.cancelAll();
    m_pendingJobs.clear();
    if (!m_systemdManagerSubscribed)
        return;
    QDBusConnection bus = systemdBus();
    if (!bus.isConnected())
        return;
    QDBusMessage msg = QDBusMessage::createMethodCall(
        systemdService(), QString::fromLatin1(kSystemdPath),
        QString::fromLatin1(kSystemdManagerInterface), QStringLiteral("Unsubscribe"));
    bus.asyncCall(msg);
}

void SystemdBridge::subscribe()
{
    ensureSubscribed();
}

void SystemdBridge::ensureSubscribed()
{
    if (m_subscribed)
        return;

    QDBusConnection bus = systemdBus();
    if (!bus.isConnected()) {
        qCInfo(lcSystemdBridge) << "system bus is not available";
        return;
    }

    m_subscribed = true;

    bus.connect(timedateService(), QString::fromLatin1(kTimedatePath),
                QString::fromLatin1(kPropsInterface), QStringLiteral("PropertiesChanged"),
                this, SLOT(onTimedatePropertiesChanged(QString, QVariantMap, QStringList)));

    bus.connect(hostnameService(), QString::fromLatin1(kHostnamePath),
                QString::fromLatin1(kPropsInterface), QStringLiteral("PropertiesChanged"),
                this, SLOT(onHostnamePropertiesChanged(QString, QVariantMap, QStringList)));

    bus.connect(localeService(), QString::fromLatin1(kLocalePath),
                QString::fromLatin1(kPropsInterface), QStringLiteral("PropertiesChanged"),
                this, SLOT(onLocalePropertiesChanged(QString, QVariantMap, QStringList)));

    bus.connect(systemdService(), QString::fromLatin1(kSystemdPath),
                QString::fromLatin1(kSystemdManagerInterface), QStringLiteral("JobRemoved"),
                this, SLOT(onSystemdJobRemoved(uint, QDBusObjectPath, QString, QString)));

    bus.connect(systemdService(), QString::fromLatin1(kSystemdPath),
                QString::fromLatin1(kSystemdManagerInterface), QStringLiteral("UnitFilesChanged"),
                this, SLOT(onSystemdUnitFilesChanged()));

    QDBusMessage sub = QDBusMessage::createMethodCall(
        systemdService(), QString::fromLatin1(kSystemdPath),
        QString::fromLatin1(kSystemdManagerInterface), QStringLiteral("Subscribe"));
    bus.asyncCall(sub);
    m_systemdManagerSubscribed = true;
}

void SystemdBridge::onTimedatePropertiesChanged(const QString &interfaceName,
                                                const QVariantMap &changed,
                                                const QStringList &invalidated)
{
    Q_UNUSED(changed)
    Q_UNUSED(invalidated)
    if (interfaceName == QLatin1String(kTimedateInterface)) {
        ::tzset();
        emit timedateChanged();
    }
}

void SystemdBridge::onHostnamePropertiesChanged(const QString &interfaceName,
                                                const QVariantMap &changed,
                                                const QStringList &invalidated)
{
    Q_UNUSED(changed)
    Q_UNUSED(invalidated)
    if (interfaceName == QLatin1String(kHostnameInterface))
        emit hostnameChanged();
}

void SystemdBridge::onLocalePropertiesChanged(const QString &interfaceName,
                                              const QVariantMap &changed,
                                              const QStringList &invalidated)
{
    Q_UNUSED(changed)
    Q_UNUSED(invalidated)
    if (interfaceName == QLatin1String(kLocaleInterface))
        emit localeChanged();
}

void SystemdBridge::finishTrackedJob(const QString &unit, const QString &op, const QString &result)
{
    if (!unit.isEmpty())
        emit unitChanged(unit);
    const bool ok = (result == QLatin1String("done"));
    const QString err = ok
        ? QString()
        : QStringLiteral("Systemd job for %1 ended with result: %2")
              .arg(unit, result.isEmpty() ? QStringLiteral("failed") : result);
    emit operationFinished(op, ok, err);
}

void SystemdBridge::onSystemdJobRemoved(uint id, const QDBusObjectPath &job,
                                        const QString &unit, const QString &result)
{
    Q_UNUSED(id)
    const QString jobPath = job.path();
    auto it = m_pendingJobs.find(jobPath);
    if (it != m_pendingJobs.end()) {
        PendingUnitJob pending = it.value();
        m_pendingJobs.erase(it);
        if (pending.timeout) {
            pending.timeout->stop();
            pending.timeout->deleteLater();
        }
        const QString targetUnit = !pending.unit.isEmpty() ? pending.unit : unit;
        finishTrackedJob(targetUnit, pending.op, result);
        return;
    }

    if (!jobPath.isEmpty()) {
        if (m_recentCompletedJobs.size() >= kMaxRecentCompletedJobs)
            m_recentCompletedJobs.removeFirst();
        m_recentCompletedJobs.append({jobPath, unit, result});
    }
    if (!unit.isEmpty())
        emit unitChanged(unit);
}

void SystemdBridge::onSystemdUnitFilesChanged()
{
    emit unitChanged(QString());
}

void SystemdBridge::sendInteractiveCall(const QString &service, const QString &path,
                                        const QString &interface, const QString &method,
                                        const QVariantList &args, const QString &op,
                                        const std::function<void(const QDBusMessage &reply)> &onSuccess,
                                        const std::function<void(const QString &error)> &onError)
{
    ensureSubscribed();
    LerpDBus::callAsyncInteractive(
        this, systemdBus(), service, path, interface, method, args,
        [this, op, onSuccess](const QDBusMessage &reply) {
            if (onSuccess)
                onSuccess(reply);
            else
                emit operationFinished(op, true, QString());
        },
        [this, op, onError](const QDBusError &dbusErr) {
            const QString err = LerpDBus::formatError(dbusErr);
            qCInfo(lcSystemdBridge) << op << "failed:" << err;
            if (onError)
                onError(err);
            else
                emit operationFinished(op, false, err);
        },
        kInteractiveTimeoutMs);
}

// Timedate (org.freedesktop.timedate1)

QString SystemdBridge::readLocalTimezone(const QString &localtimePath, const QString &timezoneFile)
{
    const QFileInfo info(localtimePath);
    if (info.isSymLink()) {
        const QString target = info.symLinkTarget();
        const QString marker = QStringLiteral("/zoneinfo/");
        const qsizetype idx = target.indexOf(marker);
        if (idx >= 0) {
            const QString tz = target.mid(idx + marker.size()).trimmed();
            if (!tz.isEmpty())
                return tz;
        }
    }
    const QString fromFile = readTrimmedFile(timezoneFile);
    if (!fromFile.isEmpty())
        return fromFile.section(QLatin1Char('\n'), 0, 0).trimmed();
    return {};
}

QVariantMap SystemdBridge::timedateStatus()
{
    ensureSubscribed();
    return queryTimedateOnBus(systemdBus(), timedateService());
}

void SystemdBridge::refreshTimedate()
{
    ensureSubscribed();
    const QDBusConnection::BusType busType = systemdBusType();
    const QString service = timedateService();
    m_async.run(
        QStringLiteral("timedate"),
        [busType, service]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-systemd-timedate");
            return queryTimedateOnBus(scoped.connection(), service);
        },
        [this](QVariantMap info) {
            emit timedateReady(info);
        });
}

QStringList SystemdBridge::parseTzDataZi(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};

    QStringList zones;
    zones.reserve(600);

    while (!file.atEnd()) {
        const QByteArray line = file.readLine();
        if (line.isEmpty() || line[0] == '#' || line[0] == '\n' || line[0] == '\r')
            continue;

        qsizetype pos = 0;
        const QByteArray kind = nextToken(line, pos);
        QByteArray zoneBytes;
        if (kind == "Z" || kind == "Zone") {
            zoneBytes = nextToken(line, pos);
        } else if (kind == "L" || kind == "Link") {
            nextToken(line, pos); // target
            zoneBytes = nextToken(line, pos); // link name
        } else {
            continue;
        }

        if (zoneBytes.isEmpty())
            continue;
        const QString zone = QString::fromUtf8(zoneBytes);
        if (!isExcludedTimezone(zone))
            zones.append(zone);
    }

    std::sort(zones.begin(), zones.end());
    zones.erase(std::unique(zones.begin(), zones.end()), zones.end());
    return zones;
}

QStringList SystemdBridge::scanZoneinfoDir(const QString &rootDir)
{
    const QDir root(rootDir);
    if (!root.exists())
        return {};

    QStringList zones;
    zones.reserve(600);

    QDirIterator it(rootDir, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString filePath = it.next();
        const QString rel = root.relativeFilePath(filePath);
        if (isExcludedTimezone(rel))
            continue;
        if (rel.startsWith(QLatin1Char('.')) || rel.contains(QLatin1String("/.")))
            continue;
        if (rel.endsWith(QLatin1String(".tab")) || rel.endsWith(QLatin1String(".zi"))
            || rel.endsWith(QLatin1String(".list"))) {
            continue;
        }
        if (hasTzifMagic(filePath))
            zones.append(rel);
    }

    std::sort(zones.begin(), zones.end());
    zones.erase(std::unique(zones.begin(), zones.end()), zones.end());
    return zones;
}

QStringList SystemdBridge::listTimezones() const
{
    const QString override = qEnvironmentVariable("LERP_ZONEINFO_DIR");
    if (override.isEmpty()) {
        const QDBusConnection bus = systemdBus();
        return queryTimezones(&bus, timedateService(), override);
    }
    return queryTimezones(nullptr, QString(), override);
}

void SystemdBridge::refreshTimezones()
{
    const QDBusConnection::BusType busType = systemdBusType();
    const QString service = timedateService();
    const QString override = qEnvironmentVariable("LERP_ZONEINFO_DIR");
    m_async.run(
        QStringLiteral("timezones"),
        [busType, service, override]() {
            if (override.isEmpty()) {
                LerpDBus::ScopedConnection scoped(busType, "lerp-systemd-timezones");
                return queryTimezones(&scoped.connection(), service, override);
            }
            return queryTimezones(nullptr, service, override);
        },
        [this](QStringList timezones) {
            emit timezonesReady(timezones);
        });
}

void SystemdBridge::setTimezone(const QString &tz)
{
    const QString trimmed = tz.trimmed();
    const QString op = QStringLiteral("setTimezone");
    if (trimmed.isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("Time zone cannot be empty."));
        return;
    }
    if (!isValidTimezoneName(trimmed)) {
        emit operationFinished(op, false, QStringLiteral("Invalid time zone name."));
        return;
    }

    const QString override = qEnvironmentVariable("LERP_ZONEINFO_DIR");
    const QString zoneRoot = override.isEmpty() ? QStringLiteral("/usr/share/zoneinfo") : override;
    const bool validZone = listTimezones().contains(trimmed)
        || hasTzifMagic(zoneRoot + QLatin1Char('/') + trimmed);
    if (!validZone) {
        emit operationFinished(op, false, QStringLiteral("Unknown time zone: %1").arg(trimmed));
        return;
    }

    sendInteractiveCall(timedateService(), QString::fromLatin1(kTimedatePath),
                        QString::fromLatin1(kTimedateInterface), QStringLiteral("SetTimezone"),
                        {trimmed, true}, op, [this, op](const QDBusMessage &) {
                            ::tzset();
                            emit timedateChanged();
                            emit operationFinished(op, true, QString());
                        });
}

void SystemdBridge::setNtp(bool enabled)
{
    sendInteractiveCall(timedateService(), QString::fromLatin1(kTimedatePath),
                        QString::fromLatin1(kTimedateInterface), QStringLiteral("SetNTP"),
                        {enabled, true}, QStringLiteral("setNtp"), [this](const QDBusMessage &) {
                            emit timedateChanged();
                            emit operationFinished(QStringLiteral("setNtp"), true, QString());
                        });
}

// Hostname (org.freedesktop.hostname1)

QVariantMap SystemdBridge::hostnameInfo()
{
    ensureSubscribed();
    return queryHostnameOnBus(systemdBus(), hostnameService());
}

void SystemdBridge::refreshHostname()
{
    ensureSubscribed();
    const QDBusConnection::BusType busType = systemdBusType();
    const QString service = hostnameService();
    m_async.run(
        QStringLiteral("hostname"),
        [busType, service]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-systemd-hostname");
            return queryHostnameOnBus(scoped.connection(), service);
        },
        [this](QVariantMap info) {
            emit hostnameReady(info);
        });
}

void SystemdBridge::setHostname(const QString &staticName, const QString &prettyName)
{
    const QString st = staticName.trimmed();
    const QString pr = prettyName.trimmed();
    const QString op = QStringLiteral("setHostname");

    if (st.isEmpty() && pr.isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("Hostname cannot be empty."));
        return;
    }
    if (!st.isEmpty() && !isValidStaticHostname(st)) {
        emit operationFinished(
            op, false,
            QStringLiteral("Static hostname must be 1 to 63 ASCII letters, digits, or hyphens and cannot start or end with a hyphen."));
        return;
    }
    if (!isValidPrettyHostname(pr)) {
        emit operationFinished(
            op, false,
            QStringLiteral("Pretty hostname contains invalid characters or exceeds 64 characters."));
        return;
    }

    auto setPretty = [this, pr, op]() {
        sendInteractiveCall(hostnameService(), QString::fromLatin1(kHostnamePath),
                            QString::fromLatin1(kHostnameInterface),
                            QStringLiteral("SetPrettyHostname"), {pr, true}, op,
                            [this, op](const QDBusMessage &) {
                                emit hostnameChanged();
                                emit operationFinished(op, true, QString());
                            });
    };

    if (!st.isEmpty()) {
        sendInteractiveCall(hostnameService(), QString::fromLatin1(kHostnamePath),
                            QString::fromLatin1(kHostnameInterface),
                            QStringLiteral("SetStaticHostname"), {st, true}, op,
                            [this, pr, op, setPretty](const QDBusMessage &) {
                                if (!pr.isEmpty()) {
                                    setPretty();
                                } else {
                                    emit hostnameChanged();
                                    emit operationFinished(op, true, QString());
                                }
                            });
        return;
    }

    setPretty();
}

// Locale (org.freedesktop.locale1)

QVariantMap SystemdBridge::parseLocaleConf(const QString &path)
{
    QVariantMap out;
    QStringList entries;
    QString lang;

    QFile file(path);
    if (file.open(QIODevice::ReadOnly)) {
        while (!file.atEnd()) {
            const QString line = QString::fromUtf8(file.readLine()).trimmed();
            if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
                continue;
            const qsizetype eq = line.indexOf(QLatin1Char('='));
            if (eq <= 0)
                continue;
            const QString key = line.left(eq).trimmed();
            const QString val = stripQuotes(line.mid(eq + 1));
            entries.append(key + QLatin1Char('=') + val);
            if (key == QLatin1String("LANG"))
                lang = val;
        }
    }

    out.insert(QStringLiteral("lang"), lang);
    out.insert(QStringLiteral("localeList"), entries);
    return out;
}

QVariantMap SystemdBridge::localeStatus()
{
    ensureSubscribed();
    return queryLocaleOnBus(systemdBus(), localeService(),
                            qEnvironmentVariable("LANG", QStringLiteral("C")));
}

void SystemdBridge::refreshLocale()
{
    ensureSubscribed();
    const QDBusConnection::BusType busType = systemdBusType();
    const QString service = localeService();
    const QString envLang = qEnvironmentVariable("LANG", QStringLiteral("C"));
    m_async.run(
        QStringLiteral("locale"),
        [busType, service, envLang]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-systemd-locale");
            return queryLocaleOnBus(scoped.connection(), service, envLang);
        },
        [this](QVariantMap info) {
            emit localeReady(info);
        });
}

void SystemdBridge::setLocale(const QString &lang)
{
    const QString trimmed = lang.trimmed();
    const QString op = QStringLiteral("setLocale");
    if (trimmed.isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("Locale cannot be empty."));
        return;
    }
    if (!isValidLocale(trimmed)) {
        emit operationFinished(op, false, QStringLiteral("Invalid locale identifier."));
        return;
    }

    const QString normalized = trimmed.startsWith(QLatin1String("LANG="))
        ? trimmed.mid(5)
        : trimmed;
    const QString entry = QStringLiteral("LANG=") + normalized;

    sendInteractiveCall(localeService(), QString::fromLatin1(kLocalePath),
                        QString::fromLatin1(kLocaleInterface), QStringLiteral("SetLocale"),
                        {QStringList{entry}, true}, op, [this, op](const QDBusMessage &) {
                            emit localeChanged();
                            emit operationFinished(op, true, QString());
                        });
}

// Systemd units and sharing summary (org.freedesktop.systemd1)

QVariantMap SystemdBridge::unitStatus(const QString &unit)
{
    ensureSubscribed();
    return queryUnitStatusOnBus(systemdBus(), systemdService(), unit);
}

void SystemdBridge::refreshUnitStatus(const QString &unit)
{
    ensureSubscribed();
    const QDBusConnection::BusType busType = systemdBusType();
    const QString service = systemdService();
    m_async.run(
        QStringLiteral("unitStatus:") + unit,
        [busType, service, unit]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-systemd-unit");
            return queryUnitStatusOnBus(scoped.connection(), service, unit);
        },
        [this, unit](QVariantMap status) {
            emit unitStatusReady(unit, status);
        });
}

void SystemdBridge::startOrStopUnit(const QString &unit, bool start, const QString &op)
{
    const QString method = start ? QStringLiteral("StartUnit") : QStringLiteral("StopUnit");
    sendInteractiveCall(
        systemdService(), QString::fromLatin1(kSystemdPath),
        QString::fromLatin1(kSystemdManagerInterface), method,
        {unit, QStringLiteral("replace")}, op,
        [this, unit, op](const QDBusMessage &reply) {
            QString jobPath;
            if (!reply.arguments().isEmpty()) {
                const QVariant arg = reply.arguments().at(0);
                if (arg.canConvert<QDBusObjectPath>())
                    jobPath = arg.value<QDBusObjectPath>().path();
                else
                    jobPath = arg.toString();
            }

            if (jobPath.isEmpty()) {
                emit unitChanged(unit);
                emit operationFinished(op, true, QString());
                return;
            }

            for (qsizetype i = 0; i < m_recentCompletedJobs.size(); ++i) {
                if (m_recentCompletedJobs.at(i).jobPath == jobPath) {
                    const CompletedUnitJob completed = m_recentCompletedJobs.takeAt(i);
                    const QString targetUnit = !unit.isEmpty() ? unit : completed.unit;
                    finishTrackedJob(targetUnit, op, completed.result);
                    return;
                }
            }

            auto existing = m_pendingJobs.find(jobPath);
            if (existing != m_pendingJobs.end()) {
                if (existing.value().timeout) {
                    existing.value().timeout->stop();
                    existing.value().timeout->deleteLater();
                }
                m_pendingJobs.erase(existing);
            }

            auto *timer = new QTimer(this);
            timer->setSingleShot(true);
            timer->setInterval(kJobTimeoutMs);
            connect(timer, &QTimer::timeout, this, [this, jobPath]() {
                auto it = m_pendingJobs.find(jobPath);
                if (it == m_pendingJobs.end())
                    return;
                PendingUnitJob pending = it.value();
                m_pendingJobs.erase(it);
                if (pending.timeout)
                    pending.timeout->deleteLater();
                if (!pending.unit.isEmpty())
                    emit unitChanged(pending.unit);
                emit operationFinished(
                    pending.op, false,
                    QStringLiteral("Timed out waiting for systemd job to complete."));
            });

            m_pendingJobs.insert(jobPath, PendingUnitJob{unit, op, timer});
            timer->start();
        },
        [this, unit, op](const QString &error) {
            emit unitChanged(unit);
            emit operationFinished(op, false, error);
        });
}

void SystemdBridge::setUnitEnabled(const QString &unit, bool enabled, bool now)
{
    const QString trimmed = unit.trimmed();
    const QString op = QStringLiteral("setUnitEnabled");
    if (trimmed.isEmpty()) {
        emit operationFinished(op, false, QStringLiteral("Unit name cannot be empty."));
        return;
    }
    if (!isValidUnitName(trimmed)) {
        emit operationFinished(op, false, QStringLiteral("Invalid systemd unit name."));
        return;
    }
    if (!isAllowedManagedUnit(trimmed)) {
        emit operationFinished(
            op, false, QStringLiteral("Unit '%1' is not managed by Lerp Settings.").arg(trimmed));
        return;
    }

    const QString method =
        enabled ? QStringLiteral("EnableUnitFiles") : QStringLiteral("DisableUnitFiles");
    QVariantList args;
    if (enabled)
        args = {QStringList{trimmed}, false, true};
    else
        args = {QStringList{trimmed}, false};

    sendInteractiveCall(
        systemdService(), QString::fromLatin1(kSystemdPath),
        QString::fromLatin1(kSystemdManagerInterface), method, args, op,
        [this, trimmed, enabled, now, op](const QDBusMessage &) {
            emit unitChanged(trimmed);
            sendInteractiveCall(
                systemdService(), QString::fromLatin1(kSystemdPath),
                QString::fromLatin1(kSystemdManagerInterface), QStringLiteral("Reload"), {}, op,
                [this, trimmed, enabled, now, op](const QDBusMessage &) {
                    if (now) {
                        startOrStopUnit(trimmed, enabled, op);
                    } else {
                        emit unitChanged(trimmed);
                        emit operationFinished(op, true, QString());
                    }
                },
                [this, trimmed, op](const QString &error) {
                    emit unitChanged(trimmed);
                    emit operationFinished(op, false, error);
                });
        });
}

QVariantMap SystemdBridge::sharingInfo()
{
    ensureSubscribed();
    return querySharingOnBus(systemdBus(), systemdService(), hostnameService(), currentUserName());
}

void SystemdBridge::refreshSharing()
{
    ensureSubscribed();
    const QDBusConnection::BusType busType = systemdBusType();
    const QString systemdSvc = systemdService();
    const QString hostnameSvc = hostnameService();
    const QString user = currentUserName();
    m_async.run(
        QStringLiteral("sharing"),
        [busType, systemdSvc, hostnameSvc, user]() {
            LerpDBus::ScopedConnection scoped(busType, "lerp-systemd-sharing");
            return querySharingOnBus(scoped.connection(), systemdSvc, hostnameSvc, user);
        },
        [this](QVariantMap info) {
            emit sharingReady(info);
        });
}

void SystemdBridge::cancelPending()
{
    m_async.cancelAll();
}
