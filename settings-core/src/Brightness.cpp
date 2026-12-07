#include "Brightness.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QLoggingCategory>
#include <QSocketNotifier>
#include <QStringList>
#include <QTimer>

Q_LOGGING_CATEGORY(lcBrightness, "lerp.system.brightness", QtInfoMsg)

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <linux/netlink.h>
#include <optional>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace {

QString backlightRoot()
{
    const QString override = qEnvironmentVariable("LERP_BACKLIGHT_ROOT");
    return override.isEmpty() ? QStringLiteral("/sys/class/backlight") : override;
}

std::optional<int> parseInt(const QByteArray &contents)
{
    bool ok = false;
    const int value = QString::fromUtf8(contents).trimmed().toInt(&ok, 10);
    return ok ? std::optional<int>(value) : std::nullopt;
}

std::optional<int> readIntFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    return parseInt(file.readAll());
}

// Nearest integer, halves away from zero, clamped to [0, 100].
int percentForLevel(int level, int maximum)
{
    const double rounded = std::floor(double(level) * 100.0 / double(maximum) + 0.5);
    return static_cast<int>(std::clamp(rounded, 0.0, 100.0));
}

} // namespace

Brightness::Brightness(QObject *parent)
    : QObject(parent)
    , m_coalesce(new QTimer(this))
{
    m_coalesce->setSingleShot(true);
    m_coalesce->setInterval(50);
    connect(m_coalesce, &QTimer::timeout, this, &Brightness::readBacklight);

    if (!initNetlink()) {
        qCInfo(lcBrightness) << "netlink uevent bind failed; falling back to QFileSystemWatcher";
        m_fallbackWatcher = new QFileSystemWatcher(this);
        connect(m_fallbackWatcher, &QFileSystemWatcher::directoryChanged,
                this, &Brightness::readBacklight);
        connect(m_fallbackWatcher, &QFileSystemWatcher::fileChanged,
                m_coalesce, qOverload<>(&QTimer::start));
    }

    readBacklight();
}

Brightness::~Brightness()
{
    if (m_netlinkNotifier) {
        m_netlinkNotifier->setEnabled(false);
        delete m_netlinkNotifier;
        m_netlinkNotifier = nullptr;
    }
    if (m_netlinkFd >= 0) {
        ::close(m_netlinkFd);
        m_netlinkFd = -1;
    }
}

bool Brightness::isBacklightUevent(QByteArrayView payload)
{
    constexpr QByteArrayView kTarget("SUBSYSTEM=backlight");
    qsizetype pos = 0;
    const qsizetype size = payload.size();
    while (pos < size) {
        qsizetype end = pos;
        while (end < size && payload[end] != '\0')
            ++end;
        if (payload.sliced(pos, end - pos) == kTarget)
            return true;
        pos = end + 1;
    }
    return false;
}

bool Brightness::initNetlink()
{
    const int fd = ::socket(PF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                            NETLINK_KOBJECT_UEVENT);
    if (fd < 0)
        return false;

    sockaddr_nl addr{};
    addr.nl_family = AF_NETLINK;
    // nl_pid = 0 lets the kernel assign a unique port so multiple instances can coexist.
    addr.nl_pid = 0;
    addr.nl_groups = 1;
    if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return false;
    }

    m_netlinkFd = fd;
    m_netlinkNotifier = new QSocketNotifier(m_netlinkFd, QSocketNotifier::Read, this);
    connect(m_netlinkNotifier, &QSocketNotifier::activated,
            this, &Brightness::handleNetlinkReadable);
    return true;
}

void Brightness::handleNetlinkReadable()
{
    if (m_netlinkFd < 0)
        return;

    bool matched = false;
    char buffer[8192];
    for (;;) {
        const ssize_t n = ::recv(m_netlinkFd, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == ENOBUFS) {
                matched = true;
                continue;
            }
            break;
        }
        if (n == 0)
            break;
        if (isBacklightUevent(QByteArrayView(buffer, static_cast<qsizetype>(n))))
            matched = true;
    }
    if (matched)
        m_coalesce->start();
}

bool Brightness::available() const
{
    return m_available;
}

QString Brightness::device() const
{
    return m_device;
}

int Brightness::percent() const
{
    return m_percent;
}

qreal Brightness::value() const
{
    return static_cast<qreal>(m_percent) / 100.0;
}

void Brightness::refresh()
{
    readBacklight();
}

void Brightness::setBrightness(int percent)
{
    const int clamped = std::clamp(percent, 0, 100);
    if (!m_available || m_device.isEmpty() || m_maxBrightness <= 0) {
        emit setBrightnessFailed(clamped, QStringLiteral("backlight unavailable"));
        return;
    }

    const double scaled = std::floor(double(clamped) * double(m_maxBrightness) / 100.0 + 0.5);
    quint32 rawValue = static_cast<quint32>(std::clamp(scaled, 0.0, double(m_maxBrightness)));
    if (clamped > 0 && rawValue == 0)
        rawValue = 1;

    QDBusConnection bus = qEnvironmentVariable("LERP_LOGIND_BUS") == QLatin1String("session")
        ? QDBusConnection::sessionBus()
        : QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        emit setBrightnessFailed(clamped, QStringLiteral("D-Bus unavailable"));
        return;
    }

    QDBusMessage message = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"),
        QStringLiteral("/org/freedesktop/login1/session/auto"),
        QStringLiteral("org.freedesktop.login1.Session"),
        QStringLiteral("SetBrightness"));
    message << QStringLiteral("backlight") << m_device << rawValue;

    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(message, 2000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, clamped](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() != QDBusMessage::ReplyMessage) {
                    const QString err = reply.errorMessage().isEmpty()
                        ? reply.errorName()
                        : reply.errorMessage();
                    qCInfo(lcBrightness) << "logind SetBrightness failed:" << err;
                    emit setBrightnessFailed(clamped, err);
                    return;
                }
                readBacklight();
            });
}

void Brightness::readBacklight()
{
    bool available = false;
    QString device;
    int percent = 0;
    int maxBrightness = 0;

    const QString root = backlightRoot();
    if (QFileInfo(root).isDir()) {
        const QDir rootDir(root);
        QStringList candidates =
            rootDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::NoSort);
        candidates.sort(Qt::CaseSensitive);

        for (const QString &candidate : std::as_const(candidates)) {
            const QString path = rootDir.filePath(candidate);
            const auto maximum = readIntFile(path + QStringLiteral("/max_brightness"));
            if (!maximum || *maximum <= 0)
                continue;

            QFile actual(path + QStringLiteral("/actual_brightness"));
            // Malformed actual_brightness rejects the device; only fall back if open fails.
            const auto level = actual.open(QIODevice::ReadOnly)
                ? parseInt(actual.readAll())
                : readIntFile(path + QStringLiteral("/brightness"));
            if (!level || *level < 0)
                continue;

            available = true;
            device = candidate;
            percent = percentForLevel(*level, *maximum);
            maxBrightness = *maximum;
            break;
        }
    }

    const bool notify = m_available != available || m_device != device || m_percent != percent;
    m_available = available;
    m_device = device;
    m_percent = percent;
    m_maxBrightness = maxBrightness;

    if (m_fallbackWatcher)
        armFallbackWatch();

    if (notify)
        emit changed();
}

void Brightness::armFallbackWatch()
{
    if (!m_fallbackWatcher)
        return;

    const QStringList watched = m_fallbackWatcher->directories() + m_fallbackWatcher->files();
    if (!watched.isEmpty())
        m_fallbackWatcher->removePaths(watched);

    const QString root = backlightRoot();
    m_fallbackWatcher->addPath(root);
    if (!m_available)
        return;

    const QDir deviceDir(QDir(root).filePath(m_device));
    for (const QString &attr : {QStringLiteral("brightness"),
                                QStringLiteral("actual_brightness"),
                                QStringLiteral("max_brightness")}) {
        const QString path = deviceDir.filePath(attr);
        if (QFileInfo::exists(path))
            m_fallbackWatcher->addPath(path);
    }
}
