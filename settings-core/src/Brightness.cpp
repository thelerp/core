#include "Brightness.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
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

QString ledsRoot()
{
    const QString override = qEnvironmentVariable("LERP_LEDS_ROOT");
    return override.isEmpty() ? QStringLiteral("/sys/class/leds") : override;
}

QDBusConnection logindBus()
{
    return qEnvironmentVariable("LERP_LOGIND_BUS") == QLatin1String("session")
        ? QDBusConnection::sessionBus()
        : QDBusConnection::systemBus();
}

int backlightTypeRank(const QString &devicePath)
{
    QFile file(devicePath + QStringLiteral("/type"));
    if (!file.open(QIODevice::ReadOnly))
        return 3;
    const QString type = QString::fromUtf8(file.readAll()).trimmed().toLower();
    if (type == QLatin1String("raw"))
        return 0;
    if (type == QLatin1String("platform"))
        return 1;
    if (type == QLatin1String("firmware"))
        return 2;
    return 3;
}

QString extractSessionPathForUid(const QVariant &argValue, quint32 targetUid)
{
    if (!argValue.canConvert<QDBusArgument>())
        return {};
    const QDBusArgument listArg = argValue.value<QDBusArgument>();
    if (listArg.currentType() != QDBusArgument::ArrayType)
        return {};

    QString bestPath;
    int bestRank = 3;

    listArg.beginArray();
    while (!listArg.atEnd()) {
        QString sessionId;
        quint32 uid = 0;
        QString userName;
        QString seatId;
        QDBusObjectPath objectPath;
        listArg.beginStructure();
        listArg >> sessionId >> uid >> userName >> seatId >> objectPath;
        listArg.endStructure();

        if (uid != targetUid || objectPath.path().isEmpty())
            continue;
        int rank = 2;
        if (seatId == QLatin1String("seat0"))
            rank = 0;
        else if (!seatId.isEmpty())
            rank = 1;

        if (rank < bestRank) {
            bestRank = rank;
            bestPath = objectPath.path();
        }
    }
    listArg.endArray();
    return bestPath;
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

struct KbdBacklightInfo
{
    bool available = false;
    QString device;
    int percent = 0;
    int maxBrightness = 0;
};

KbdBacklightInfo probeKbdBacklight()
{
    KbdBacklightInfo info;
    const QString root = ledsRoot();
    if (!QFileInfo(root).isDir())
        return info;

    const QDir rootDir(root);
    const QStringList entries =
        rootDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QString &entry : entries) {
        if (!entry.contains(QLatin1String("kbd_backlight"), Qt::CaseInsensitive))
            continue;
        const QString path = rootDir.filePath(entry);
        const auto maximum = readIntFile(path + QStringLiteral("/max_brightness"));
        if (!maximum || *maximum <= 0)
            continue;
        const auto level = readIntFile(path + QStringLiteral("/brightness"));
        if (!level || *level < 0)
            continue;
        info.available = true;
        info.device = entry;
        info.percent = percentForLevel(*level, *maximum);
        info.maxBrightness = *maximum;
        break;
    }
    return info;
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

    QDBusConnection bus = logindBus();
    if (bus.isConnected()) {
        bus.connect(QStringLiteral("org.freedesktop.login1"),
                    QStringLiteral("/org/freedesktop/login1"),
                    QStringLiteral("org.freedesktop.login1.Manager"),
                    QStringLiteral("PrepareForSleep"),
                    this,
                    SLOT(onPrepareForSleep(bool)));
    }

    readBacklight();
}

void Brightness::onPrepareForSleep(bool active)
{
    if (!active)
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

bool Brightness::writeSysfsBrightness(const QString &subsystem, const QString &device,
                                      quint32 rawValue) const
{
    if (device.isEmpty())
        return false;
    const QString root = (subsystem == QLatin1String("leds")) ? ledsRoot() : backlightRoot();
    const QString path = QDir(root).filePath(device + QStringLiteral("/brightness"));
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::ExistingOnly))
        return false;
    const QByteArray payload = QByteArray::number(rawValue) + '\n';
    const bool ok = file.write(payload) == payload.size() && file.flush();
    file.close();
    return ok;
}

void Brightness::finishSetWithFallback(const QString &subsystem, const QString &device,
                                       int clamped, quint32 rawValue, const QString &error,
                                       bool logFailure)
{
    const bool isPanel = (subsystem == QLatin1String("backlight"));
    const bool isLeds = (subsystem == QLatin1String("leds"));
    if (writeSysfsBrightness(subsystem, device, rawValue)) {
        if (isPanel)
            readBacklight();
        else if (isLeds)
            emit kbdBacklightChanged();
        return;
    }
    if (logFailure)
        qCInfo(lcBrightness) << "logind SetBrightness failed for" << subsystem << device << ":"
                             << error;
    if (isPanel)
        emit setBrightnessFailed(clamped, error);
    else if (isLeds)
        emit kbdBacklightFailed(clamped, error);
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

    const QString sessionPath = m_sessionPath.isEmpty()
        ? QStringLiteral("/org/freedesktop/login1/session/auto")
        : m_sessionPath;
    sendLogindSetBrightness(sessionPath, QStringLiteral("backlight"), m_device, clamped, rawValue,
                            true);
}

QVariantMap Brightness::kbdBacklightStatus() const
{
    const KbdBacklightInfo info = probeKbdBacklight();
    return {
        {QStringLiteral("available"), info.available},
        {QStringLiteral("device"), info.device},
        {QStringLiteral("percent"), info.percent},
    };
}

void Brightness::setKbdBacklight(int percent)
{
    const int clamped = std::clamp(percent, 0, 100);
    const KbdBacklightInfo info = probeKbdBacklight();
    if (!info.available || info.device.isEmpty() || info.maxBrightness <= 0) {
        emit kbdBacklightFailed(clamped, QStringLiteral("keyboard backlight unavailable"));
        return;
    }

    const double scaled = std::floor(double(clamped) * double(info.maxBrightness) / 100.0 + 0.5);
    quint32 rawValue = static_cast<quint32>(std::clamp(scaled, 0.0, double(info.maxBrightness)));
    if (clamped > 0 && rawValue == 0)
        rawValue = 1;

    const QString sessionPath = m_sessionPath.isEmpty()
        ? QStringLiteral("/org/freedesktop/login1/session/auto")
        : m_sessionPath;
    sendLogindSetBrightness(sessionPath, QStringLiteral("leds"), info.device, clamped, rawValue,
                            true);
}

void Brightness::sendLogindSetBrightness(const QString &sessionPath, const QString &subsystem,
                                         const QString &device, int clamped, quint32 rawValue,
                                         bool allowResolve)
{
    QDBusConnection bus = logindBus();
    if (!bus.isConnected()) {
        finishSetWithFallback(subsystem, device, clamped, rawValue,
                              QStringLiteral("D-Bus unavailable"), false);
        return;
    }

    QDBusMessage message = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"),
        sessionPath,
        QStringLiteral("org.freedesktop.login1.Session"),
        QStringLiteral("SetBrightness"));
    message << subsystem << device << rawValue;

    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(message, 2000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, sessionPath, subsystem, device, clamped, rawValue,
             allowResolve](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    if (subsystem == QLatin1String("backlight"))
                        readBacklight();
                    else if (subsystem == QLatin1String("leds"))
                        emit kbdBacklightChanged();
                    return;
                }

                const QString err = reply.errorMessage().isEmpty()
                    ? reply.errorName()
                    : reply.errorMessage();
                if (allowResolve) {
                    if (!m_sessionPath.isEmpty() && m_sessionPath == sessionPath)
                        m_sessionPath.clear();
                    resolveSessionAndSet(subsystem, device, clamped, rawValue, sessionPath, err);
                    return;
                }

                finishSetWithFallback(subsystem, device, clamped, rawValue, err);
            });
}

void Brightness::resolveSessionAndSet(const QString &subsystem, const QString &device, int clamped,
                                      quint32 rawValue, const QString &failedSessionPath,
                                      const QString &initialErr)
{
    QDBusConnection bus = logindBus();
    if (!bus.isConnected()) {
        finishSetWithFallback(subsystem, device, clamped, rawValue, initialErr, false);
        return;
    }

    QDBusMessage message = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"),
        QStringLiteral("/org/freedesktop/login1"),
        QStringLiteral("org.freedesktop.login1.Manager"),
        QStringLiteral("ListSessions"));

    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(message, 2000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, subsystem, device, clamped, rawValue, failedSessionPath,
             initialErr](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
                    const QString resolved =
                        extractSessionPathForUid(reply.arguments().constFirst(),
                                                 static_cast<quint32>(::getuid()));
                    if (!resolved.isEmpty() && resolved != failedSessionPath) {
                        m_sessionPath = resolved;
                        sendLogindSetBrightness(resolved, subsystem, device, clamped, rawValue,
                                                false);
                        return;
                    }
                }

                finishSetWithFallback(subsystem, device, clamped, rawValue, initialErr);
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
        const QStringList candidates =
            rootDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::NoSort);
        struct Candidate {
            QString name;
            int rank;
        };
        QList<Candidate> ordered;
        ordered.reserve(candidates.size());
        for (const QString &candidate : candidates)
            ordered.append({candidate, backlightTypeRank(rootDir.filePath(candidate))});
        std::sort(ordered.begin(), ordered.end(), [](const Candidate &a, const Candidate &b) {
            if (a.rank != b.rank)
                return a.rank < b.rank;
            return a.name < b.name;
        });

        for (const Candidate &entry : std::as_const(ordered)) {
            const QString &candidate = entry.name;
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
