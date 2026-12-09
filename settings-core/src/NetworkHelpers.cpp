#include "NetworkHelpers.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QLoggingCategory>
#include <QNetworkAddressEntry>
#include <QNetworkInterface>
#include <QSocketNotifier>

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

enum class RfkillDrain { Ok, Closed };

RfkillDrain drainRfkillEvents(int fd, bool *gotEvent = nullptr)
{
    rfkill_event event{};
    for (;;) {
        const ssize_t n = ::read(fd, &event, sizeof(event));
        if (n == static_cast<ssize_t>(sizeof(event))) {
            if (gotEvent)
                *gotEvent = true;
            continue;
        }
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return RfkillDrain::Ok;
            return RfkillDrain::Closed;
        }
        return n == 0 ? RfkillDrain::Closed : RfkillDrain::Ok;
    }
}

} // namespace

NetworkHelpers::NetworkHelpers(QObject *parent)
    : QObject(parent)
{
    initRfkillWatch();
}

NetworkHelpers::~NetworkHelpers()
{
    if (m_rfkillNotifier) {
        m_rfkillNotifier->setEnabled(false);
        delete m_rfkillNotifier;
        m_rfkillNotifier = nullptr;
    }
    if (m_rfkillFd >= 0) {
        ::close(m_rfkillFd);
        m_rfkillFd = -1;
    }
}

void NetworkHelpers::initRfkillWatch()
{
    const QString override = qEnvironmentVariable("LERP_RFKILL_DEV");
    const QString devPath = override.isEmpty() ? QStringLiteral("/dev/rfkill") : override;
    const QByteArray nativePath = QFile::encodeName(devPath);
    const int fd = ::open(nativePath.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        qCInfo(lcNetworkHelpers) << "cannot watch" << devPath << "errno:" << errno;
        return;
    }

    // Drain initial kernel snapshot so only subsequent changes emit rfkillChanged.
    drainRfkillEvents(fd);

    m_rfkillFd = fd;
    m_rfkillNotifier = new QSocketNotifier(m_rfkillFd, QSocketNotifier::Read, this);
    connect(m_rfkillNotifier, &QSocketNotifier::activated,
            this, &NetworkHelpers::handleRfkillReadable);
}

void NetworkHelpers::handleRfkillReadable()
{
    if (m_rfkillFd < 0)
        return;

    bool gotEvent = false;
    if (drainRfkillEvents(m_rfkillFd, &gotEvent) == RfkillDrain::Closed && m_rfkillNotifier)
        m_rfkillNotifier->setEnabled(false);

    if (gotEvent)
        emit rfkillChanged();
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

QVariantMap NetworkHelpers::ipv4Addresses() const
{
    QVariantMap out;
    const QList<QNetworkInterface> interfaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface &iface : interfaces) {
        const auto flags = iface.flags();
        if (!flags.testFlag(QNetworkInterface::IsUp)
            || !flags.testFlag(QNetworkInterface::IsRunning)
            || flags.testFlag(QNetworkInterface::IsLoopBack)) {
            continue;
        }
        const QString name = iface.name();
        if (name.isEmpty() || out.contains(name))
            continue;
        for (const QNetworkAddressEntry &entry : iface.addressEntries()) {
            const QHostAddress ip = entry.ip();
            if (ip.protocol() != QAbstractSocket::IPv4Protocol
                || ip.isNull()
                || ip.isLoopback()
                || ip.isLinkLocal()
                || ip.isMulticast()
                || ip.isBroadcast()) {
                continue;
            }
            out.insert(name, ip.toString());
            break;
        }
    }
    return out;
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
