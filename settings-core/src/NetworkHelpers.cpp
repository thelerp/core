#include "NetworkHelpers.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QLoggingCategory>
#include <QNetworkAddressEntry>
#include <QNetworkInterface>

#include <cerrno>
#include <fcntl.h>
#include <linux/rfkill.h>
#include <optional>
#include <unistd.h>

Q_LOGGING_CATEGORY(lcNetworkHelpers, "lerp.system.network", QtInfoMsg)

namespace {

QString firstNonLoopbackIpv4(const QNetworkInterface &iface)
{
    if (iface.flags().testFlag(QNetworkInterface::IsLoopBack))
        return {};

    QString linkLocalFallback;
    const QList<QNetworkAddressEntry> entries = iface.addressEntries();
    for (const QNetworkAddressEntry &entry : entries) {
        const QHostAddress ip = entry.ip();
        if (ip.protocol() != QAbstractSocket::IPv4Protocol || ip.isNull() || ip.isLoopback())
            continue;
        if (!ip.isLinkLocal())
            return ip.toString();
        if (linkLocalFallback.isEmpty())
            linkLocalFallback = ip.toString();
    }
    return linkLocalFallback;
}

QString normalizeRfkillTypeName(const QString &type)
{
    const QString lower = type.trimmed().toLower();
    if (lower == QLatin1String("wifi"))
        return QStringLiteral("wlan");
    return lower;
}

std::optional<__u8> rfkillTypeCode(const QString &type)
{
    const QString normalized = normalizeRfkillTypeName(type);
    if (normalized.isEmpty() || normalized == QLatin1String("all"))
        return static_cast<__u8>(RFKILL_TYPE_ALL);
    if (normalized == QLatin1String("wlan"))
        return static_cast<__u8>(RFKILL_TYPE_WLAN);
    if (normalized == QLatin1String("bluetooth"))
        return static_cast<__u8>(RFKILL_TYPE_BLUETOOTH);
    if (normalized == QLatin1String("uwb"))
        return static_cast<__u8>(RFKILL_TYPE_UWB);
    if (normalized == QLatin1String("wimax"))
        return static_cast<__u8>(RFKILL_TYPE_WIMAX);
    if (normalized == QLatin1String("wwan"))
        return static_cast<__u8>(RFKILL_TYPE_WWAN);
    if (normalized == QLatin1String("gps"))
        return static_cast<__u8>(RFKILL_TYPE_GPS);
    if (normalized == QLatin1String("fm"))
        return static_cast<__u8>(RFKILL_TYPE_FM);
    if (normalized == QLatin1String("nfc"))
        return static_cast<__u8>(RFKILL_TYPE_NFC);
    return std::nullopt;
}

QString readTrimmedFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(file.readAll()).trimmed();
}

} // namespace

NetworkHelpers::NetworkHelpers(QObject *parent)
    : QObject(parent)
{
}

QString NetworkHelpers::ipv4Address(const QString &interfaceName) const
{
    const QList<QNetworkInterface> interfaces = QNetworkInterface::allInterfaces();
    if (!interfaceName.isEmpty()) {
        for (const QNetworkInterface &iface : interfaces) {
            if (iface.name() == interfaceName)
                return firstNonLoopbackIpv4(iface);
        }
        return {};
    }

    for (const QNetworkInterface &iface : interfaces) {
        const auto flags = iface.flags();
        if (!flags.testFlag(QNetworkInterface::IsUp)
            || !flags.testFlag(QNetworkInterface::IsRunning)
            || flags.testFlag(QNetworkInterface::IsLoopBack)) {
            continue;
        }
        const QString addr = firstNonLoopbackIpv4(iface);
        if (!addr.isEmpty())
            return addr;
    }
    return {};
}

bool NetworkHelpers::rfkillBlockedInRoot(const QString &type, const QString &sysfsRoot)
{
    const QString wanted = normalizeRfkillTypeName(type);
    const bool matchAll = wanted.isEmpty() || wanted == QLatin1String("all");
    if (!matchAll && !rfkillTypeCode(wanted).has_value())
        return false;

    const QDir rootDir(sysfsRoot);
    if (!rootDir.exists())
        return false;

    const QStringList entries =
        rootDir.entryList({QStringLiteral("rfkill*")}, QDir::Dirs | QDir::NoDotAndDotDot,
                          QDir::Name);
    for (const QString &entry : entries) {
        const QString devPath = rootDir.filePath(entry);
        if (!matchAll) {
            const QString devType = readTrimmedFile(devPath + QStringLiteral("/type")).toLower();
            if (devType != wanted)
                continue;
        }
        if (readTrimmedFile(devPath + QStringLiteral("/soft")) == QLatin1String("1")
            || readTrimmedFile(devPath + QStringLiteral("/hard")) == QLatin1String("1")) {
            return true;
        }
    }
    return false;
}

bool NetworkHelpers::rfkillBlocked(const QString &type) const
{
    const QString override = qEnvironmentVariable("LERP_RFKILL_ROOT");
    const QString root = override.isEmpty() ? QStringLiteral("/sys/class/rfkill") : override;
    return rfkillBlockedInRoot(type, root);
}

bool NetworkHelpers::setRfkillDevice(const QString &type, bool blocked, const QString &devicePath)
{
    const auto code = rfkillTypeCode(type);
    if (!code.has_value() || devicePath.isEmpty())
        return false;

    const QByteArray nativePath = QFile::encodeName(devicePath);
    const int fd = ::open(nativePath.constData(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        qCInfo(lcNetworkHelpers) << "cannot open" << devicePath << "errno:" << errno;
        return false;
    }

    rfkill_event event{};
    event.idx = 0;
    event.type = *code;
    event.op = RFKILL_OP_CHANGE_ALL;
    event.soft = blocked ? 1 : 0;
    event.hard = 0;

    const ssize_t written = ::write(fd, &event, sizeof(event));
    const int writeErr = errno;
    ::close(fd);
    if (written != static_cast<ssize_t>(sizeof(event))) {
        qCInfo(lcNetworkHelpers) << "rfkill write failed for" << devicePath << "errno:" << writeErr;
        return false;
    }
    return true;
}

bool NetworkHelpers::setRfkill(const QString &type, bool blocked)
{
    return setRfkillDevice(type, blocked, QStringLiteral("/dev/rfkill"));
}
