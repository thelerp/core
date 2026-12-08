#include "UDisks2Bridge.h"
#include "DBusHelpers.h"

#include <QByteArray>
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
#include <QHash>
#include <QList>
#include <QLoggingCategory>
#include <QMap>
#include <QMetaObject>
#include <QSet>
#include <QTextStream>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

Q_LOGGING_CATEGORY(lcUDisks2Bridge, "lerp.system.udisks2bridge", QtInfoMsg)

using UDisksInterfaceMap = QMap<QString, QVariantMap>;
using UDisksManagedObjectsMap = QMap<QDBusObjectPath, UDisksInterfaceMap>;
using UDisksByteArrayList = QList<QByteArray>;

namespace {

constexpr int kQueryTimeoutMs = 2000;
constexpr int kInteractiveTimeoutMs = 120000;
constexpr int kMaxWalkDepth = 128;

constexpr auto kDBusService = "org.freedesktop.DBus";
constexpr auto kDBusPath = "/org/freedesktop/DBus";
constexpr auto kDBusInterface = "org.freedesktop.DBus";
constexpr auto kPropsInterface = "org.freedesktop.DBus.Properties";
constexpr auto kObjectManagerInterface = "org.freedesktop.DBus.ObjectManager";

constexpr auto kUDisksRootPath = "/org/freedesktop/UDisks2";
constexpr auto kUDisksBlockPrefix = "/org/freedesktop/UDisks2/block_devices/";
constexpr auto kUDisksDrivePrefix = "/org/freedesktop/UDisks2/drives/";
constexpr auto kUDisksBlockInterface = "org.freedesktop.UDisks2.Block";
constexpr auto kUDisksFilesystemInterface = "org.freedesktop.UDisks2.Filesystem";
constexpr auto kUDisksEncryptedInterface = "org.freedesktop.UDisks2.Encrypted";
constexpr auto kUDisksPartitionInterface = "org.freedesktop.UDisks2.Partition";
constexpr auto kUDisksDriveInterface = "org.freedesktop.UDisks2.Drive";
constexpr auto kUDisksLoopInterface = "org.freedesktop.UDisks2.Loop";

void ensureMetaTypesRegistered()
{
    static std::once_flag once;
    std::call_once(once, []() {
        qDBusRegisterMetaType<UDisksInterfaceMap>();
        qDBusRegisterMetaType<UDisksManagedObjectsMap>();
        qDBusRegisterMetaType<UDisksByteArrayList>();
    });
}

QDBusConnection udisksBus()
{
    if (qEnvironmentVariable("LERP_UDISKS_BUS") == QLatin1String("session"))
        return QDBusConnection::sessionBus();
    return QDBusConnection::systemBus();
}

QString udisksServiceName()
{
    const QString override = qEnvironmentVariable("LERP_UDISKS_SERVICE").trimmed();
    return override.isEmpty() ? QStringLiteral("org.freedesktop.UDisks2") : override;
}

QString formatUDisksError(const QDBusError &err, const QString &fallback)
{
    if (err.name() == QLatin1String("org.freedesktop.UDisks2.Error.NotAuthorizedDismissed")
        || err.name() == QLatin1String("org.freedesktop.UDisks2.Error.NotAuthorized")) {
        return QStringLiteral("Authentication was cancelled.");
    }
    return LerpDBus::formatError(err, fallback);
}

QString decodeCStringBytes(const QByteArray &raw)
{
    if (raw.isEmpty())
        return {};
    const qsizetype nulIdx = raw.indexOf('\0');
    const QByteArray trimmed = nulIdx >= 0 ? raw.left(nulIdx) : raw;
    return QString::fromUtf8(trimmed);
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

QStringList extractMountPoints(const QVariant &value)
{
    QStringList out;
    const QVariant unwrapped = LerpDBus::unwrapVariant(value);
    if (unwrapped.userType() == qMetaTypeId<QDBusArgument>()) {
        const QDBusArgument arg = unwrapped.value<QDBusArgument>();
        if (arg.currentSignature() == QLatin1String("aay")) {
            UDisksByteArrayList list;
            arg >> list;
            for (const QByteArray &entry : list) {
                const QString mp = decodeCStringBytes(entry);
                if (!mp.isEmpty())
                    out.append(mp);
            }
            return out;
        }
    } else if (unwrapped.userType() == qMetaTypeId<UDisksByteArrayList>()) {
        for (const QByteArray &entry : unwrapped.value<UDisksByteArrayList>()) {
            const QString mp = decodeCStringBytes(entry);
            if (!mp.isEmpty())
                out.append(mp);
        }
    } else if (unwrapped.typeId() == QMetaType::QVariantList) {
        for (const QVariant &item : unwrapped.toList()) {
            const QString mp = decodeCStringBytes(extractByteArray(item));
            if (!mp.isEmpty())
                out.append(mp);
        }
    } else if (unwrapped.typeId() == QMetaType::QStringList) {
        for (const QString &s : unwrapped.toStringList()) {
            if (!s.isEmpty())
                out.append(s);
        }
    }
    return out;
}

QString extractObjectPath(const QVariant &value)
{
    const QVariant unwrapped = LerpDBus::unwrapVariant(value);
    QString path;
    if (unwrapped.userType() == qMetaTypeId<QDBusObjectPath>())
        path = unwrapped.value<QDBusObjectPath>().path();
    else if (unwrapped.typeId() == QMetaType::QString)
        path = unwrapped.toString();
    if (path.isEmpty() || path == QLatin1String("/"))
        return {};
    return path;
}

UDisksManagedObjectsMap demarshalManagedObjects(const QVariant &raw)
{
    UDisksManagedObjectsMap out;
    const QVariant unwrapped = LerpDBus::unwrapVariant(raw);
    if (unwrapped.userType() == qMetaTypeId<UDisksManagedObjectsMap>()) {
        out = unwrapped.value<UDisksManagedObjectsMap>();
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

bool isExcludedFsType(const QString &fs)
{
    static const QSet<QString> kExcluded = {
        QStringLiteral("tmpfs"),
        QStringLiteral("devtmpfs"),
        QStringLiteral("squashfs"),
        QStringLiteral("overlay"),
        QStringLiteral("proc"),
        QStringLiteral("sysfs"),
        QStringLiteral("efivarfs"),
        QStringLiteral("devpts"),
        QStringLiteral("cgroup"),
        QStringLiteral("cgroup2"),
        QStringLiteral("pstore"),
        QStringLiteral("bpf"),
        QStringLiteral("tracefs"),
        QStringLiteral("debugfs"),
        QStringLiteral("securityfs"),
        QStringLiteral("configfs"),
        QStringLiteral("fusectl"),
        QStringLiteral("hugetlbfs"),
        QStringLiteral("mqueue"),
        QStringLiteral("autofs"),
        QStringLiteral("ramfs"),
        QStringLiteral("binfmt_misc"),
        QStringLiteral("rpc_pipefs"),
        QStringLiteral("nsfs"),
        QStringLiteral("rootfs"),
        QStringLiteral("pipefs"),
        QStringLiteral("sockfs"),
        QStringLiteral("anon_inodefs"),
    };
    return kExcluded.contains(fs);
}

bool isExcludedVolumeMount(const QString &mount)
{
    if (mount.isEmpty() || mount == QLatin1String("/"))
        return true;
    if (mount.contains(QLatin1String("/.")))
        return true;
    if (mount.startsWith(QLatin1String("/run/media/")))
        return false;

    static const QStringList kPrefixes = {
        QStringLiteral("/proc"),
        QStringLiteral("/sys"),
        QStringLiteral("/dev"),
        QStringLiteral("/run"),
        QStringLiteral("/boot"),
        QStringLiteral("/etc"),
        QStringLiteral("/var"),
        QStringLiteral("/usr"),
        QStringLiteral("/nix"),
    };
    for (const QString &prefix : kPrefixes) {
        if (mount == prefix || mount.startsWith(prefix + QLatin1Char('/')))
            return true;
    }
    return false;
}

QString canonicalDevicePath(const QString &dev)
{
    if (dev.isEmpty())
        return {};
    const QString canon = QFileInfo(dev).canonicalFilePath();
    return canon.isEmpty() ? dev : canon;
}

qint64 statAllocatedBytes(const struct stat &st)
{
    if (st.st_blocks > 0)
        return static_cast<qint64>(st.st_blocks) * 512;
    return st.st_size > 0 ? static_cast<qint64>(st.st_size) : 0;
}

bool queryStatVfs(const QString &mountPoint, qint64 *totalOut, qint64 *usedOut, qint64 *availOut,
                  unsigned long *fsIdOut = nullptr)
{
    struct statvfs st{};
    const QByteArray nativePath = QFile::encodeName(mountPoint);
    if (::statvfs(nativePath.constData(), &st) != 0)
        return false;

    const quint64 frsize = st.f_frsize > 0 ? static_cast<quint64>(st.f_frsize)
                                           : static_cast<quint64>(st.f_bsize);
    const quint64 blocks = static_cast<quint64>(st.f_blocks);
    const quint64 bfree = static_cast<quint64>(st.f_bfree);
    const quint64 bavail = static_cast<quint64>(st.f_bavail);

    *totalOut = static_cast<qint64>(blocks * frsize);
    *usedOut = static_cast<qint64>(blocks >= bfree ? (blocks - bfree) * frsize : 0u);
    *availOut = static_cast<qint64>(bavail * frsize);
    if (fsIdOut)
        *fsIdOut = st.f_fsid;
    return true;
}

QVariantMap computeDiskSummary()
{
    const QVariantList mounts = UDisks2Bridge::parseMountsFile(QStringLiteral("/proc/mounts"));

    QString rootFs;
    QString rootDev;
    for (const QVariant &item : mounts) {
        const QVariantMap entry = item.toMap();
        if (entry.value(QStringLiteral("mount")).toString() == QLatin1String("/")) {
            rootFs = entry.value(QStringLiteral("fs")).toString();
            rootDev = entry.value(QStringLiteral("dev")).toString();
        }
    }

    qint64 rootTotal = 0;
    qint64 rootUsed = 0;
    qint64 rootAvail = 0;
    unsigned long rootFsId = 0;
    queryStatVfs(QStringLiteral("/"), &rootTotal, &rootUsed, &rootAvail, &rootFsId);

    QSet<QString> seenDevs;
    QSet<quint64> seenFsIds;
    const QString canonRootDev = canonicalDevicePath(rootDev);
    if (!canonRootDev.isEmpty())
        seenDevs.insert(canonRootDev);
    if (rootFsId != 0)
        seenFsIds.insert(static_cast<quint64>(rootFsId));

    QVariantList otherVolumes;
    for (const QVariant &item : mounts) {
        const QVariantMap entry = item.toMap();
        const QString dev = entry.value(QStringLiteral("dev")).toString();
        const QString mount = entry.value(QStringLiteral("mount")).toString();
        const QString fs = entry.value(QStringLiteral("fs")).toString();

        if (isExcludedFsType(fs) || isExcludedVolumeMount(mount))
            continue;
        const QString canonDev = canonicalDevicePath(dev);
        if (!canonDev.isEmpty() && seenDevs.contains(canonDev))
            continue;

        qint64 vTotal = 0;
        qint64 vUsed = 0;
        qint64 vAvail = 0;
        unsigned long vFsId = 0;
        if (!queryStatVfs(mount, &vTotal, &vUsed, &vAvail, &vFsId) || vTotal <= 0)
            continue;

        if (vFsId != 0 && seenFsIds.contains(static_cast<quint64>(vFsId)))
            continue;

        if (!canonDev.isEmpty())
            seenDevs.insert(canonDev);
        if (vFsId != 0)
            seenFsIds.insert(static_cast<quint64>(vFsId));
        otherVolumes.append(QVariantMap{
            {QStringLiteral("mount"), mount},
            {QStringLiteral("total"), vTotal},
            {QStringLiteral("used"), vUsed},
            {QStringLiteral("avail"), vAvail},
            {QStringLiteral("fs"), fs},
            {QStringLiteral("dev"), dev},
        });
    }

    return {
        {QStringLiteral("fs"), rootFs},
        {QStringLiteral("total"), rootTotal},
        {QStringLiteral("used"), rootUsed},
        {QStringLiteral("avail"), rootAvail},
        {QStringLiteral("mount"), QStringLiteral("/")},
        {QStringLiteral("dev"), rootDev},
        {QStringLiteral("volumes"), otherVolumes},
    };
}

} // namespace

UDisks2Bridge::UDisks2Bridge(QObject *parent)
    : QObject(parent)
{
}

UDisks2Bridge::~UDisks2Bridge()
{
    stopBreakdownThread();
}

void UDisks2Bridge::stopBreakdownThread()
{
    m_breakdownGen.fetch_add(1, std::memory_order_relaxed);
    if (m_breakdownCancel)
        m_breakdownCancel->store(true, std::memory_order_relaxed);
    if (m_breakdownThread.joinable())
        m_breakdownThread.join();
    m_breakdownCancel.reset();
}

bool UDisks2Bridge::available() const
{
    if (!m_availableChecked) {
        m_availableChecked = true;
        QDBusConnection conn = udisksBus();
        if (conn.isConnected()) {
            const QString service = udisksServiceName();
            QDBusMessage msg = QDBusMessage::createMethodCall(
                QString::fromLatin1(kDBusService), QString::fromLatin1(kDBusPath),
                QString::fromLatin1(kDBusInterface), QStringLiteral("NameHasOwner"));
            msg << service;
            const QDBusMessage reply = conn.call(msg, QDBus::Block, 1000);
            if (reply.type() == QDBusMessage::ReplyMessage)
                m_available = reply.arguments().value(0).toBool();

            if (!m_available) {
                QDBusMessage actMsg = QDBusMessage::createMethodCall(
                    QString::fromLatin1(kDBusService), QString::fromLatin1(kDBusPath),
                    QString::fromLatin1(kDBusInterface), QStringLiteral("ListActivatableNames"));
                const QDBusMessage actReply = conn.call(actMsg, QDBus::Block, 1000);
                if (actReply.type() == QDBusMessage::ReplyMessage && !actReply.arguments().isEmpty())
                    m_available = actReply.arguments().at(0).toStringList().contains(service);
            }
        }
    }
    return m_available;
}

void UDisks2Bridge::ensureSubscribed()
{
    ensureMetaTypesRegistered();
    if (m_subscribed)
        return;

    QDBusConnection conn = udisksBus();
    if (!conn.isConnected())
        return;

    const QString service = udisksServiceName();
    conn.connect(service, QString::fromLatin1(kUDisksRootPath),
                 QString::fromLatin1(kObjectManagerInterface), QStringLiteral("InterfacesAdded"),
                 this, SLOT(onObjectManagerSignal(QDBusMessage)));
    conn.connect(service, QString::fromLatin1(kUDisksRootPath),
                 QString::fromLatin1(kObjectManagerInterface), QStringLiteral("InterfacesRemoved"),
                 this, SLOT(onObjectManagerSignal(QDBusMessage)));
    conn.connect(service, QString(), QString::fromLatin1(kPropsInterface),
                 QStringLiteral("PropertiesChanged"),
                 this, SLOT(onPropertiesChanged(QString, QVariantMap, QStringList)));
    m_subscribed = true;
}

void UDisks2Bridge::onObjectManagerSignal(const QDBusMessage &)
{
    emit volumesChanged();
}

void UDisks2Bridge::onPropertiesChanged(const QString &interface,
                                        const QVariantMap &changed,
                                        const QStringList &invalidated)
{
    if (!interface.startsWith(QLatin1String("org.freedesktop.UDisks2.")))
        return;
    if (!changed.isEmpty() || !invalidated.isEmpty())
        emit volumesChanged();
}

bool UDisks2Bridge::isValidUDisksObjectPath(const QString &path, const QString &requiredPrefix)
{
    if (path.isEmpty() || path.size() > 512 || LerpDBus::hasControlChars(path))
        return false;
    if (!path.startsWith(QLatin1Char('/')) || path.endsWith(QLatin1Char('/')))
        return false;
    if (path.contains(QLatin1String("//")))
        return false;

    for (const QChar c : path) {
        const char16_t u = c.unicode();
        const bool ok = (u >= 'A' && u <= 'Z')
            || (u >= 'a' && u <= 'z')
            || (u >= '0' && u <= '9')
            || u == '_' || u == '/';
        if (!ok)
            return false;
    }

    const QString prefix = requiredPrefix.isEmpty()
        ? QStringLiteral("/org/freedesktop/UDisks2/")
        : requiredPrefix;
    if (!path.startsWith(prefix) || path.size() <= prefix.size())
        return false;

    if (!requiredPrefix.isEmpty()) {
        const QString tail = path.mid(prefix.size());
        if (tail.contains(QLatin1Char('/')))
            return false;
    }
    return true;
}

QString UDisks2Bridge::unescapeMountField(const QString &field)
{
    QString out;
    out.reserve(field.size());
    const qsizetype len = field.size();
    for (qsizetype i = 0; i < len; ++i) {
        if (field.at(i) == QLatin1Char('\\') && i + 3 < len) {
            const char16_t d1 = field.at(i + 1).unicode();
            const char16_t d2 = field.at(i + 2).unicode();
            const char16_t d3 = field.at(i + 3).unicode();
            if (d1 >= '0' && d1 <= '3' && d2 >= '0' && d2 <= '7' && d3 >= '0' && d3 <= '7') {
                const int code = ((d1 - '0') << 6) | ((d2 - '0') << 3) | (d3 - '0');
                out.append(QChar(code));
                i += 3;
                continue;
            }
        }
        out.append(field.at(i));
    }
    return out;
}

QVariantList UDisks2Bridge::parseMountsFile(const QString &mountsPath)
{
    QVariantList out;
    QFile file(mountsPath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return out;

    const QByteArray raw = file.readAll();
    const QList<QByteArray> lines = raw.split('\n');
    for (const QByteArray &lineBytes : lines) {
        const QString line = QString::fromUtf8(lineBytes).trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        const QStringList parts = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (parts.size() < 3)
            continue;
        out.append(QVariantMap{
            {QStringLiteral("dev"), unescapeMountField(parts.at(0))},
            {QStringLiteral("mount"), unescapeMountField(parts.at(1))},
            {QStringLiteral("fs"), parts.at(2)},
            {QStringLiteral("options"), parts.size() >= 4 ? parts.at(3) : QString()},
        });
    }
    return out;
}

QString UDisks2Bridge::resolveXdgUserDir(const QString &key, const QString &fallbackSubdir,
                                         const QString &homeDir, const QString &configHome)
{
    const QString cleanHome = QDir::cleanPath(homeDir);
    const QString fallback = QDir::cleanPath(cleanHome + QLatin1Char('/') + fallbackSubdir);
    if (!QDir::isAbsolutePath(configHome))
        return fallback;

    const QString cfgPath = QDir::cleanPath(configHome) + QStringLiteral("/user-dirs.dirs");
    QFile file(cfgPath);
    if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QString prefix = key + QLatin1String("=\"");
        QTextStream ts(&file);
        while (!ts.atEnd()) {
            const QString line = ts.readLine().trimmed();
            if (!line.startsWith(prefix) || !line.endsWith(QLatin1Char('"')))
                continue;
            const QString raw = line.mid(prefix.size(), line.size() - prefix.size() - 1);
            if (raw.isEmpty() || LerpDBus::hasControlChars(raw))
                break;

            QString val;
            if (raw.startsWith(QLatin1String("$HOME/"))) {
                val = cleanHome + raw.mid(5);
            } else if (raw.startsWith(QLatin1Char('/'))) {
                val = raw;
            } else {
                break;
            }

            val = QDir::cleanPath(val);
            if (!QDir::isAbsolutePath(val) || val == cleanHome || val == QLatin1String("/"))
                break;
            if (QFileInfo(val).isDir())
                return val;
            break;
        }
    }
    return fallback;
}

qint64 UDisks2Bridge::directorySizeBytes(const QString &path,
                                         const std::atomic<bool> *cancel,
                                         int timeoutMs)
{
    if (path.isEmpty())
        return 0;

    const QByteArray rootNative = QFile::encodeName(path);
    struct stat rootSt{};
    if (::stat(rootNative.constData(), &rootSt) != 0 || !S_ISDIR(rootSt.st_mode))
        return 0;

    const dev_t rootDev = rootSt.st_dev;
    qint64 totalBytes = statAllocatedBytes(rootSt);

    const auto deadline = timeoutMs > 0
        ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs)
        : std::chrono::steady_clock::time_point::max();

    struct StackItem
    {
        QByteArray path;
        int depth = 0;
    };

    std::vector<StackItem> stack;
    stack.reserve(64);
    stack.push_back(StackItem{rootNative, 0});

    std::unordered_set<quint64> seenInodes;
    quint64 visitedEntries = 0;

    while (!stack.empty()) {
        if (cancel && cancel->load(std::memory_order_relaxed))
            return 0;
        if (timeoutMs > 0 && std::chrono::steady_clock::now() >= deadline)
            break;

        StackItem current = std::move(stack.back());
        stack.pop_back();

        const int openFlags = O_RDONLY | O_DIRECTORY | O_CLOEXEC
            | (current.depth > 0 ? O_NOFOLLOW : 0);
        const int dirFd = ::open(current.path.constData(), openFlags);
        if (dirFd < 0)
            continue;

        DIR *dir = ::fdopendir(dirFd);
        if (!dir) {
            ::close(dirFd);
            continue;
        }

        const int fd = ::dirfd(dir);
        while (struct dirent *ent = ::readdir(dir)) {
            if ((++visitedEntries & 63u) == 0u) {
                if (cancel && cancel->load(std::memory_order_relaxed)) {
                    ::closedir(dir);
                    return 0;
                }
                if (timeoutMs > 0 && std::chrono::steady_clock::now() >= deadline) {
                    ::closedir(dir);
                    return totalBytes;
                }
            }

            const char *name = ent->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
                continue;

            struct stat st{};
            if (::fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
                continue;

            if (st.st_dev != rootDev)
                continue;

            if (!S_ISDIR(st.st_mode) && st.st_nlink > 1) {
                if (!seenInodes.insert(static_cast<quint64>(st.st_ino)).second)
                    continue;
            }

            totalBytes += statAllocatedBytes(st);

            if (S_ISDIR(st.st_mode) && current.depth < kMaxWalkDepth) {
                QByteArray childPath;
                childPath.reserve(current.path.size() + 1 + static_cast<qsizetype>(std::strlen(name)));
                childPath.append(current.path);
                if (!childPath.endsWith('/'))
                    childPath.append('/');
                childPath.append(name);
                stack.push_back(StackItem{std::move(childPath), current.depth + 1});
            }
        }

        ::closedir(dir);
    }

    return totalBytes;
}

QVariantList UDisks2Bridge::volumes()
{
    ensureSubscribed();
    QVariantList out;

    QDBusConnection conn = udisksBus();
    if (!conn.isConnected())
        return out;

    QDBusMessage msg = QDBusMessage::createMethodCall(
        udisksServiceName(), QString::fromLatin1(kUDisksRootPath),
        QString::fromLatin1(kObjectManagerInterface), QStringLiteral("GetManagedObjects"));
    const QDBusMessage reply = conn.call(msg, QDBus::Block, kQueryTimeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty())
        return out;

    const UDisksManagedObjectsMap objects = demarshalManagedObjects(reply.arguments().at(0));

    QHash<QString, QVariantMap> drives;
    QHash<QString, QVariantMap> blocks;
    QHash<QString, QString> cleartextToBacking;
    for (auto it = objects.cbegin(); it != objects.cend(); ++it) {
        const QString path = it.key().path();
        const UDisksInterfaceMap &ifaces = it.value();
        if (ifaces.contains(QString::fromLatin1(kUDisksDriveInterface)))
            drives.insert(path, ifaces.value(QString::fromLatin1(kUDisksDriveInterface)));
        if (ifaces.contains(QString::fromLatin1(kUDisksBlockInterface)))
            blocks.insert(path, ifaces.value(QString::fromLatin1(kUDisksBlockInterface)));
        if (ifaces.contains(QString::fromLatin1(kUDisksEncryptedInterface))) {
            const QString clearPath = extractObjectPath(
                ifaces.value(QString::fromLatin1(kUDisksEncryptedInterface))
                    .value(QStringLiteral("CleartextDevice")));
            if (!clearPath.isEmpty())
                cleartextToBacking.insert(clearPath, path);
        }
    }

    const QString blockPrefix = QString::fromLatin1(kUDisksBlockPrefix);

    for (auto it = objects.cbegin(); it != objects.cend(); ++it) {
        const QString objPath = it.key().path();
        if (!objPath.startsWith(blockPrefix))
            continue;

        const UDisksInterfaceMap &ifaces = it.value();
        if (!ifaces.contains(QString::fromLatin1(kUDisksBlockInterface)))
            continue;

        const bool hasFs = ifaces.contains(QString::fromLatin1(kUDisksFilesystemInterface));
        const bool hasEnc = ifaces.contains(QString::fromLatin1(kUDisksEncryptedInterface));
        if (!hasFs && !hasEnc)
            continue;

        const QVariantMap blockProps = ifaces.value(QString::fromLatin1(kUDisksBlockInterface));
        if (blockProps.value(QStringLiteral("HintIgnore")).toBool())
            continue;

        const QVariantMap fsProps = hasFs
            ? ifaces.value(QString::fromLatin1(kUDisksFilesystemInterface))
            : QVariantMap{};
        const QVariantMap encProps = hasEnc
            ? ifaces.value(QString::fromLatin1(kUDisksEncryptedInterface))
            : QVariantMap{};
        const QVariantMap partProps = ifaces.value(QString::fromLatin1(kUDisksPartitionInterface));

        const QString cleartextPath = hasEnc
            ? extractObjectPath(encProps.value(QStringLiteral("CleartextDevice")))
            : QString();
        if (hasEnc && !cleartextPath.isEmpty()) {
            const auto clearIt = objects.constFind(QDBusObjectPath(cleartextPath));
            if (clearIt != objects.cend()
                && clearIt->contains(QString::fromLatin1(kUDisksBlockInterface))
                && (clearIt->contains(QString::fromLatin1(kUDisksFilesystemInterface))
                    || clearIt->contains(QString::fromLatin1(kUDisksEncryptedInterface)))) {
                continue;
            }
        }

        const bool hasLoop = ifaces.contains(QString::fromLatin1(kUDisksLoopInterface));
        const QString fsType = blockProps.value(QStringLiteral("IdType")).toString();
        const bool readOnly = blockProps.value(QStringLiteral("ReadOnly")).toBool();
        if (hasLoop) {
            if (fsType.compare(QLatin1String("squashfs"), Qt::CaseInsensitive) == 0)
                continue;
            const QVariantMap loopProps = ifaces.value(QString::fromLatin1(kUDisksLoopInterface));
            const QString backingFile = decodeCStringBytes(
                extractByteArray(loopProps.value(QStringLiteral("BackingFile"))));
            if (readOnly
                && (backingFile.endsWith(QLatin1String(".snap"), Qt::CaseInsensitive)
                    || backingFile.endsWith(QLatin1String(".appimage"), Qt::CaseInsensitive)
                    || backingFile.startsWith(QLatin1String("/var/lib/snapd/")))) {
                continue;
            }
        }

        const QString preferredDev = decodeCStringBytes(
            extractByteArray(blockProps.value(QStringLiteral("PreferredDevice"))));
        const QString rawDev = decodeCStringBytes(
            extractByteArray(blockProps.value(QStringLiteral("Device"))));
        const QString devPath = !preferredDev.isEmpty() ? preferredDev : rawDev;
        const QString rawDevPath = !rawDev.isEmpty() ? rawDev : devPath;
        const QString name = !devPath.isEmpty()
            ? QFileInfo(devPath).fileName()
            : objPath.mid(blockPrefix.size());

        QString cryptoBackingPath = extractObjectPath(
            blockProps.value(QStringLiteral("CryptoBackingDevice")));
        if (cryptoBackingPath.isEmpty())
            cryptoBackingPath = cleartextToBacking.value(objPath);

        bool backingHintIgnore = false;
        QString drivePath = extractObjectPath(blockProps.value(QStringLiteral("Drive")));

        QString cursor = cryptoBackingPath;
        for (int depth = 0; !cursor.isEmpty() && depth < 4; ++depth) {
            const QVariantMap backing = blocks.value(cursor);
            if (backing.isEmpty())
                break;
            if (backing.value(QStringLiteral("HintIgnore")).toBool())
                backingHintIgnore = true;
            if (drivePath.isEmpty())
                drivePath = extractObjectPath(backing.value(QStringLiteral("Drive")));
            QString next = extractObjectPath(backing.value(QStringLiteral("CryptoBackingDevice")));
            if (next.isEmpty())
                next = cleartextToBacking.value(cursor);
            cursor = next;
        }
        if (backingHintIgnore)
            continue;

        const QVariantMap driveProps = !drivePath.isEmpty() ? drives.value(drivePath) : QVariantMap{};
        const QString bus = driveProps.value(QStringLiteral("ConnectionBus")).toString();
        const bool removable = driveProps.value(QStringLiteral("Removable")).toBool()
            || driveProps.value(QStringLiteral("MediaRemovable")).toBool();
        const bool usb = bus.compare(QLatin1String("usb"), Qt::CaseInsensitive) == 0;
        const bool ejectable = driveProps.value(QStringLiteral("Ejectable")).toBool();
        const bool canPowerOff = driveProps.value(QStringLiteral("CanPowerOff")).toBool();
        const bool optical = driveProps.value(QStringLiteral("Optical")).toBool();
        const bool mediaAvailable = driveProps.value(QStringLiteral("MediaAvailable")).toBool();
        const bool opticalBlank = driveProps.value(QStringLiteral("OpticalBlank")).toBool();
        const QString model = driveProps.value(QStringLiteral("Model")).toString().trimmed();
        const QString vendor = driveProps.value(QStringLiteral("Vendor")).toString().trimmed();

        const QStringList mountPoints = hasFs
            ? extractMountPoints(fsProps.value(QStringLiteral("MountPoints")))
            : QStringList{};
        const QString mountPoint = mountPoints.isEmpty() ? QString() : mountPoints.first();
        const bool mounted = !mountPoint.isEmpty();

        const QString idUsage = blockProps.value(QStringLiteral("IdUsage")).toString();
        const QString uuid = blockProps.value(QStringLiteral("IdUUID")).toString();
        const qint64 size = static_cast<qint64>(blockProps.value(QStringLiteral("Size")).toULongLong());
        const bool system = blockProps.value(QStringLiteral("HintSystem")).toBool();
        const bool hintAuto = blockProps.value(QStringLiteral("HintAuto")).toBool();

        QString label = blockProps.value(QStringLiteral("IdLabel")).toString();
        if (label.isEmpty())
            label = blockProps.value(QStringLiteral("HintName")).toString();
        if (label.isEmpty())
            label = partProps.value(QStringLiteral("Name")).toString();

        const bool isCryptoContainer = hasEnc
            || idUsage == QLatin1String("crypto")
            || fsType == QLatin1String("crypto_LUKS");
        const bool encrypted = isCryptoContainer || !cryptoBackingPath.isEmpty();
        const bool locked = isCryptoContainer && cleartextPath.isEmpty();

        out.append(QVariantMap{
            {QStringLiteral("objectPath"), objPath},
            {QStringLiteral("devPath"), devPath},
            {QStringLiteral("rawDevPath"), rawDevPath},
            {QStringLiteral("name"), name},
            {QStringLiteral("label"), label},
            {QStringLiteral("mountPoint"), mountPoint},
            {QStringLiteral("mountPoints"), mountPoints},
            {QStringLiteral("size"), size},
            {QStringLiteral("fsType"), fsType},
            {QStringLiteral("uuid"), uuid},
            {QStringLiteral("removable"), removable},
            {QStringLiteral("usb"), usb},
            {QStringLiteral("ejectable"), ejectable},
            {QStringLiteral("canPowerOff"), canPowerOff},
            {QStringLiteral("drivePath"), drivePath},
            {QStringLiteral("encrypted"), encrypted},
            {QStringLiteral("locked"), locked},
            {QStringLiteral("cleartextPath"), cleartextPath},
            {QStringLiteral("cryptoBackingPath"), cryptoBackingPath},
            {QStringLiteral("hasFilesystem"), hasFs},
            {QStringLiteral("mounted"), mounted},
            {QStringLiteral("readOnly"), readOnly},
            {QStringLiteral("system"), system},
            {QStringLiteral("hintAuto"), hintAuto},
            {QStringLiteral("loop"), hasLoop},
            {QStringLiteral("optical"), optical},
            {QStringLiteral("mediaAvailable"), mediaAvailable},
            {QStringLiteral("opticalBlank"), opticalBlank},
            {QStringLiteral("bus"), bus},
            {QStringLiteral("model"), model},
            {QStringLiteral("vendor"), vendor},
        });
    }

    std::sort(out.begin(), out.end(), [](const QVariant &a, const QVariant &b) {
        const QVariantMap ma = a.toMap();
        const QVariantMap mb = b.toMap();
        const QString da = ma.value(QStringLiteral("devPath")).toString();
        const QString db = mb.value(QStringLiteral("devPath")).toString();
        if (da != db)
            return da < db;
        return ma.value(QStringLiteral("objectPath")).toString()
            < mb.value(QStringLiteral("objectPath")).toString();
    });

    return out;
}

void UDisks2Bridge::mount(const QString &objectPath, const QVariantMap &options)
{
    const QString op = QStringLiteral("mount");
    if (!isValidUDisksObjectPath(objectPath, QString::fromLatin1(kUDisksBlockPrefix))) {
        emit operationFinished(op, objectPath, false, QStringLiteral("Invalid UDisks2 block device path."));
        return;
    }

    QVariantMap dbusOpts;
    if (options.value(QStringLiteral("readOnly")).toBool())
        dbusOpts.insert(QStringLiteral("options"), QStringLiteral("ro"));

    ensureSubscribed();
    QDBusConnection conn = udisksBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, objectPath, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        udisksServiceName(), objectPath,
        QString::fromLatin1(kUDisksFilesystemInterface), QStringLiteral("Mount"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << dbusOpts;

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op, objectPath](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    const QString mountPoint = reply.arguments().value(0).toString();
                    emit mounted(objectPath, mountPoint);
                    emit operationFinished(op, objectPath, true, QString());
                    emit volumesChanged();
                } else {
                    emit operationFinished(
                        op, objectPath, false,
                        formatUDisksError(QDBusError(reply), QStringLiteral("Failed to mount volume.")));
                }
            });
}

void UDisks2Bridge::unmount(const QString &objectPath, bool force)
{
    const QString op = QStringLiteral("unmount");
    if (!isValidUDisksObjectPath(objectPath, QString::fromLatin1(kUDisksBlockPrefix))) {
        emit operationFinished(op, objectPath, false, QStringLiteral("Invalid UDisks2 block device path."));
        return;
    }

    ensureSubscribed();
    QDBusConnection conn = udisksBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, objectPath, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    QVariantMap dbusOpts;
    if (force)
        dbusOpts.insert(QStringLiteral("force"), true);

    QDBusMessage msg = QDBusMessage::createMethodCall(
        udisksServiceName(), objectPath,
        QString::fromLatin1(kUDisksFilesystemInterface), QStringLiteral("Unmount"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << dbusOpts;

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op, objectPath](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    emit operationFinished(op, objectPath, true, QString());
                    emit volumesChanged();
                } else {
                    emit operationFinished(
                        op, objectPath, false,
                        formatUDisksError(QDBusError(reply), QStringLiteral("Failed to unmount volume.")));
                }
            });
}

void UDisks2Bridge::unlock(const QString &objectPath, const QString &passphrase)
{
    const QString op = QStringLiteral("unlock");
    if (!isValidUDisksObjectPath(objectPath, QString::fromLatin1(kUDisksBlockPrefix))) {
        emit operationFinished(op, objectPath, false, QStringLiteral("Invalid UDisks2 block device path."));
        return;
    }
    if (passphrase.isEmpty()) {
        emit operationFinished(op, objectPath, false, QStringLiteral("Passphrase is required."));
        return;
    }
    if (passphrase.contains(QChar(u'\0'))) {
        emit operationFinished(op, objectPath, false, QStringLiteral("Invalid passphrase."));
        return;
    }

    ensureSubscribed();
    QDBusConnection conn = udisksBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, objectPath, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        udisksServiceName(), objectPath,
        QString::fromLatin1(kUDisksEncryptedInterface), QStringLiteral("Unlock"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << passphrase << QVariantMap{};

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op, objectPath](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    const QString cleartext = extractObjectPath(reply.arguments().value(0));
                    emit unlocked(objectPath, cleartext);
                    emit operationFinished(op, objectPath, true, QString());
                    emit volumesChanged();
                } else {
                    emit operationFinished(
                        op, objectPath, false,
                        formatUDisksError(QDBusError(reply), QStringLiteral("Failed to unlock volume.")));
                }
            });
}

void UDisks2Bridge::lock(const QString &objectPath)
{
    const QString op = QStringLiteral("lock");
    if (!isValidUDisksObjectPath(objectPath, QString::fromLatin1(kUDisksBlockPrefix))) {
        emit operationFinished(op, objectPath, false, QStringLiteral("Invalid UDisks2 block device path."));
        return;
    }

    ensureSubscribed();
    QDBusConnection conn = udisksBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, objectPath, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        udisksServiceName(), objectPath,
        QString::fromLatin1(kUDisksEncryptedInterface), QStringLiteral("Lock"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << QVariantMap{};

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op, objectPath](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    emit operationFinished(op, objectPath, true, QString());
                    emit volumesChanged();
                } else {
                    emit operationFinished(
                        op, objectPath, false,
                        formatUDisksError(QDBusError(reply), QStringLiteral("Failed to lock volume.")));
                }
            });
}

void UDisks2Bridge::eject(const QString &drivePath)
{
    const QString op = QStringLiteral("eject");
    if (!isValidUDisksObjectPath(drivePath, QString::fromLatin1(kUDisksDrivePrefix))) {
        emit operationFinished(op, drivePath, false, QStringLiteral("Invalid UDisks2 drive path."));
        return;
    }

    ensureSubscribed();
    QDBusConnection conn = udisksBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, drivePath, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        udisksServiceName(), drivePath,
        QString::fromLatin1(kUDisksDriveInterface), QStringLiteral("Eject"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << QVariantMap{};

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op, drivePath](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    emit operationFinished(op, drivePath, true, QString());
                    emit volumesChanged();
                } else {
                    emit operationFinished(
                        op, drivePath, false,
                        formatUDisksError(QDBusError(reply), QStringLiteral("Failed to eject drive.")));
                }
            });
}

void UDisks2Bridge::powerOff(const QString &drivePath)
{
    const QString op = QStringLiteral("powerOff");
    if (!isValidUDisksObjectPath(drivePath, QString::fromLatin1(kUDisksDrivePrefix))) {
        emit operationFinished(op, drivePath, false, QStringLiteral("Invalid UDisks2 drive path."));
        return;
    }

    ensureSubscribed();
    QDBusConnection conn = udisksBus();
    if (!conn.isConnected()) {
        emit operationFinished(op, drivePath, false, QStringLiteral("D-Bus is not connected."));
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        udisksServiceName(), drivePath,
        QString::fromLatin1(kUDisksDriveInterface), QStringLiteral("PowerOff"));
    msg.setInteractiveAuthorizationAllowed(true);
    msg << QVariantMap{};

    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(msg, kInteractiveTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, op, drivePath](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    emit operationFinished(op, drivePath, true, QString());
                    emit volumesChanged();
                } else {
                    emit operationFinished(
                        op, drivePath, false,
                        formatUDisksError(QDBusError(reply), QStringLiteral("Failed to power off drive.")));
                }
            });
}

QVariantMap UDisks2Bridge::diskSummary() const
{
    return computeDiskSummary();
}

void UDisks2Bridge::refreshBreakdown()
{
    stopBreakdownThread();

    const quint64 gen = m_breakdownGen.fetch_add(1, std::memory_order_relaxed) + 1;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    m_breakdownCancel = cancel;

    QString homeDir = qEnvironmentVariable("HOME");
    if (homeDir.isEmpty() || !QDir::isAbsolutePath(homeDir))
        homeDir = QDir::homePath();
    QString configHome = qEnvironmentVariable("XDG_CONFIG_HOME");
    if (configHome.isEmpty() || !QDir::isAbsolutePath(configHome))
        configHome = homeDir + QStringLiteral("/.config");
    QString dataHome = qEnvironmentVariable("XDG_DATA_HOME");
    if (dataHome.isEmpty() || !QDir::isAbsolutePath(dataHome))
        dataHome = homeDir + QStringLiteral("/.local/share");

    UDisks2Bridge *bridge = this;

    m_breakdownThread = std::thread(
        [bridge, gen, cancel, homeDir, configHome, dataHome]() {
            if (cancel->load(std::memory_order_relaxed))
                return;

            QVariantMap data = computeDiskSummary();
            if (cancel->load(std::memory_order_relaxed))
                return;

            const QString docsDir = resolveXdgUserDir(
                QStringLiteral("XDG_DOCUMENTS_DIR"), QStringLiteral("Documents"), homeDir, configHome);
            const QString dlDir = resolveXdgUserDir(
                QStringLiteral("XDG_DOWNLOAD_DIR"), QStringLiteral("Downloads"), homeDir, configHome);
            const QString picDir = resolveXdgUserDir(
                QStringLiteral("XDG_PICTURES_DIR"), QStringLiteral("Pictures"), homeDir, configHome);
            const QString vidDir = resolveXdgUserDir(
                QStringLiteral("XDG_VIDEOS_DIR"), QStringLiteral("Videos"), homeDir, configHome);
            const QString musDir = resolveXdgUserDir(
                QStringLiteral("XDG_MUSIC_DIR"), QStringLiteral("Music"), homeDir, configHome);

            const qint64 docs = directorySizeBytes(docsDir, cancel.get());
            const qint64 dl = directorySizeBytes(dlDir, cancel.get());
            const qint64 pic = directorySizeBytes(picDir, cancel.get());
            const qint64 vid = directorySizeBytes(vidDir, cancel.get());
            const qint64 mus = directorySizeBytes(musDir, cancel.get());

            qint64 apps = 0;
            const QStringList appDirs = {
                QStringLiteral("/opt"),
                QStringLiteral("/var/lib/flatpak"),
                dataHome + QStringLiteral("/flatpak"),
                dataHome + QStringLiteral("/applications"),
            };
            for (const QString &d : appDirs) {
                if (cancel->load(std::memory_order_relaxed))
                    return;
                apps += directorySizeBytes(d, cancel.get());
            }
            if (apps == 0 && QFileInfo(QStringLiteral("/usr/bin")).isDir())
                apps = directorySizeBytes(QStringLiteral("/usr/bin"), cancel.get());

            if (cancel->load(std::memory_order_relaxed))
                return;

            const qint64 used = data.value(QStringLiteral("used")).toLongLong();
            const qint64 accounted = apps + docs + dl + pic + vid + mus;
            const qint64 sys = used > accounted ? (used - accounted) : 0;

            const QVariantList categories = {
                QVariantMap{
                    {QStringLiteral("name"), QStringLiteral("Applications")},
                    {QStringLiteral("bytes"), apps},
                    {QStringLiteral("key"), QStringLiteral("apps")},
                    {QStringLiteral("path"), QStringLiteral("/usr/share/applications")},
                },
                QVariantMap{
                    {QStringLiteral("name"), QStringLiteral("Documents")},
                    {QStringLiteral("bytes"), docs},
                    {QStringLiteral("key"), QStringLiteral("docs")},
                    {QStringLiteral("path"), docsDir},
                },
                QVariantMap{
                    {QStringLiteral("name"), QStringLiteral("Downloads")},
                    {QStringLiteral("bytes"), dl},
                    {QStringLiteral("key"), QStringLiteral("downloads")},
                    {QStringLiteral("path"), dlDir},
                },
                QVariantMap{
                    {QStringLiteral("name"), QStringLiteral("Pictures")},
                    {QStringLiteral("bytes"), pic},
                    {QStringLiteral("key"), QStringLiteral("pictures")},
                    {QStringLiteral("path"), picDir},
                },
                QVariantMap{
                    {QStringLiteral("name"), QStringLiteral("Videos")},
                    {QStringLiteral("bytes"), vid},
                    {QStringLiteral("key"), QStringLiteral("videos")},
                    {QStringLiteral("path"), vidDir},
                },
                QVariantMap{
                    {QStringLiteral("name"), QStringLiteral("Music")},
                    {QStringLiteral("bytes"), mus},
                    {QStringLiteral("key"), QStringLiteral("music")},
                    {QStringLiteral("path"), musDir},
                },
                QVariantMap{
                    {QStringLiteral("name"), QStringLiteral("System")},
                    {QStringLiteral("bytes"), sys},
                    {QStringLiteral("key"), QStringLiteral("system")},
                    {QStringLiteral("path"), QStringLiteral("/")},
                },
            };

            data.insert(QStringLiteral("categories"), categories);

            if (cancel->load(std::memory_order_relaxed))
                return;

            QMetaObject::invokeMethod(
                bridge,
                [bridge, gen, cancel, data = std::move(data)]() {
                    if (cancel->load(std::memory_order_relaxed))
                        return;
                    if (gen != bridge->m_breakdownGen.load(std::memory_order_relaxed))
                        return;
                    emit bridge->breakdownReady(data);
                },
                Qt::QueuedConnection);
        });
}
