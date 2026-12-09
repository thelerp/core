#include "SystemInfo.h"
#include "DBusHelpers.h"
#include "PosixHelpers.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <functional>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <thread>
#include <unistd.h>

#ifdef LERP_HAVE_PULSE
#include <pulse/pulseaudio.h>
#endif

namespace {

QString readTrimmedFile(const QString &path, qint64 maxBytes = 4096)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(file.read(maxBytes)).trimmed();
}

QString readDmi(const QString &attr)
{
    return readTrimmedFile(QStringLiteral("/sys/class/dmi/id/") + attr, 512);
}

QVariantMap queryHostname1Properties(const QDBusConnection &sysBus)
{
    return LerpDBus::getAllProperties(
               sysBus,
               QStringLiteral("org.freedesktop.hostname1"),
               QStringLiteral("/org/freedesktop/hostname1"),
               QStringLiteral("org.freedesktop.hostname1"),
               200)
        .value_or(QVariantMap{});
}

bool hasBatteryPowerSupply()
{
    QDir dir(QStringLiteral("/sys/class/power_supply"));
    if (!dir.exists())
        return false;
    const QStringList bats =
        dir.entryList(QStringList{QStringLiteral("BAT*")}, QDir::Dirs | QDir::NoDotAndDotDot);
    return !bats.isEmpty();
}

bool detectVirtualMachine(const QString &cpuInfoText, const QString &sysVendor,
                          const QString &productName, const QString &hostname1Chassis)
{
    if (hostname1Chassis == QLatin1String("vm")
        || hostname1Chassis == QLatin1String("container")) {
        return true;
    }

    if (!readTrimmedFile(QStringLiteral("/sys/hypervisor/type"), 128).isEmpty())
        return true;

    const QStringList lines = cpuInfoText.split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        if (line.startsWith(QLatin1String("flags")) || line.startsWith(QLatin1String("Features"))) {
            const qsizetype colon = line.indexOf(QLatin1Char(':'));
            if (colon >= 0) {
                const QString flags = line.mid(colon + 1);
                const QStringList tokens =
                    flags.split(QLatin1Char(' '), Qt::SkipEmptyParts);
                if (tokens.contains(QLatin1String("hypervisor")))
                    return true;
            }
            break;
        }
    }

    const QString biosVendor = readDmi(QStringLiteral("bios_vendor"));
    const QString combined =
        (sysVendor + QLatin1Char(' ') + productName + QLatin1Char(' ') + biosVendor).toLower();
    static const QStringList kVmHints = {
        QStringLiteral("qemu"),
        QStringLiteral("kvm"),
        QStringLiteral("vmware"),
        QStringLiteral("virtualbox"),
        QStringLiteral("innotek"),
        QStringLiteral("bochs"),
        QStringLiteral("xen"),
        QStringLiteral("parallels"),
        QStringLiteral("bhyve"),
        QStringLiteral("virtual machine"),
        QStringLiteral("openstack"),
        QStringLiteral("amazon ec2"),
        QStringLiteral("google compute engine"),
    };
    for (const QString &hint : kVmHints) {
        if (combined.contains(hint))
            return true;
    }
    return false;
}

struct CpuSummary
{
    QString model;
    int cores = 0;
    int threads = 0;
};

CpuSummary readCpuSummary(const QString &cpuInfoText)
{
    CpuSummary summary;
    QString fallbackModel;
    int processorCount = 0;
    QSet<QString> cpuInfoCoreKeys;
    QString currentPhysicalId;
    QString currentCoreId;
    int fallbackCpuCores = 0;

    auto commitBlock = [&]() {
        if (!currentCoreId.isEmpty()) {
            cpuInfoCoreKeys.insert(currentPhysicalId + QLatin1Char(':') + currentCoreId);
        }
        currentPhysicalId.clear();
        currentCoreId.clear();
    };

    const QStringList lines = cpuInfoText.split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        if (line.trimmed().isEmpty()) {
            commitBlock();
            continue;
        }
        const qsizetype colon = line.indexOf(QLatin1Char(':'));
        if (colon < 0)
            continue;
        const QString key = line.left(colon).trimmed();
        const QString val = line.mid(colon + 1).trimmed();

        if (key == QLatin1String("processor")) {
            ++processorCount;
        } else if (key == QLatin1String("model name")) {
            if (summary.model.isEmpty() && !val.isEmpty())
                summary.model = val;
        } else if (key == QLatin1String("Hardware") || key == QLatin1String("Processor")
                   || key == QLatin1String("cpu model")) {
            if (fallbackModel.isEmpty() && !val.isEmpty())
                fallbackModel = val;
        } else if (key == QLatin1String("physical id")) {
            currentPhysicalId = val;
        } else if (key == QLatin1String("core id")) {
            currentCoreId = val;
        } else if (key == QLatin1String("cpu cores") && fallbackCpuCores == 0) {
            bool ok = false;
            const int c = val.toInt(&ok);
            if (ok && c > 0)
                fallbackCpuCores = c;
        }
    }
    commitBlock();

    if (summary.model.isEmpty())
        summary.model = fallbackModel;
    summary.model = SystemInfo::cleanCpuName(summary.model);
    if (summary.model.isEmpty())
        summary.model = QStringLiteral("Unknown");

    summary.threads = processorCount > 0
        ? processorCount
        : static_cast<int>(std::thread::hardware_concurrency());

    // Prefer sysfs topology for accurate physical core count across SMT and hybrid CPUs.
    QSet<QString> topoCores;
    QDir cpuDir(QStringLiteral("/sys/devices/system/cpu"));
    if (cpuDir.exists()) {
        const QStringList entries =
            cpuDir.entryList(QStringList{QStringLiteral("cpu[0-9]*")},
                             QDir::Dirs | QDir::NoDotAndDotDot);
        static const QRegularExpression kCpuNumRe(QStringLiteral("^cpu[0-9]+$"));
        for (const QString &entry : entries) {
            if (!kCpuNumRe.match(entry).hasMatch())
                continue;
            const QString topoDir =
                QStringLiteral("/sys/devices/system/cpu/") + entry + QStringLiteral("/topology/");
            const QString pkg = readTrimmedFile(topoDir + QStringLiteral("physical_package_id"), 64);
            QString coreId = readTrimmedFile(topoDir + QStringLiteral("core_id"), 64);
            if (coreId.isEmpty())
                coreId = readTrimmedFile(topoDir + QStringLiteral("core_cpus_list"), 64);
            if (coreId.isEmpty())
                coreId = readTrimmedFile(topoDir + QStringLiteral("thread_siblings_list"), 64);
            if (!coreId.isEmpty())
                topoCores.insert(pkg + QLatin1Char(':') + coreId);
        }
    }

    if (!topoCores.isEmpty())
        summary.cores = static_cast<int>(topoCores.size());
    else if (!cpuInfoCoreKeys.isEmpty())
        summary.cores = static_cast<int>(cpuInfoCoreKeys.size());
    else if (fallbackCpuCores > 0)
        summary.cores = fallbackCpuCores;
    else
        summary.cores = summary.threads;

    return summary;
}

QString normalizeHex4(const QString &raw)
{
    QString s = raw.trimmed().toLower();
    if (s.startsWith(QLatin1String("0x")))
        s = s.mid(2);
    if (s.size() < 4 && !s.isEmpty())
        s = s.rightJustified(4, QLatin1Char('0'));
    return s;
}

QString shortenGpuVendor(QString vendor)
{
    if (vendor.contains(QLatin1String("AMD"))
        || vendor.contains(QLatin1String("ATI"))
        || vendor.contains(QLatin1String("Advanced Micro"))) {
        return QStringLiteral("AMD");
    }
    if (vendor.contains(QLatin1String("NVIDIA")))
        return QStringLiteral("NVIDIA");
    if (vendor.contains(QLatin1String("Intel")))
        return QStringLiteral("Intel");
    const qsizetype corpPos = vendor.indexOf(QLatin1String(" Corporation"));
    if (corpPos >= 0)
        vendor.truncate(corpPos);
    return vendor.trimmed();
}

QString extractGpuDeviceName(const QString &rawDevice)
{
    const qsizetype open = rawDevice.indexOf(QLatin1Char('['));
    const qsizetype close = open >= 0 ? rawDevice.indexOf(QLatin1Char(']'), open + 1) : -1;
    if (open >= 0 && close > open + 1)
        return rawDevice.mid(open + 1, close - open - 1).trimmed();
    return rawDevice.trimmed();
}

QString fallbackVendorGpuName(const QString &vendorHex)
{
    if (vendorHex == QLatin1String("10de"))
        return QStringLiteral("NVIDIA Graphics");
    if (vendorHex == QLatin1String("1002"))
        return QStringLiteral("AMD Graphics");
    if (vendorHex == QLatin1String("8086"))
        return QStringLiteral("Intel Graphics");
    if (vendorHex == QLatin1String("1af4"))
        return QStringLiteral("VirtIO Graphics");
    if (vendorHex == QLatin1String("1234"))
        return QStringLiteral("QEMU Graphics");
    if (vendorHex == QLatin1String("15ad"))
        return QStringLiteral("VMware Graphics");
    if (vendorHex == QLatin1String("80ee"))
        return QStringLiteral("VirtualBox Graphics");
    return {};
}

QString findPciIdsFile()
{
    static const QStringList kPaths = {
        QStringLiteral("/usr/share/hwdata/pci.ids"),
        QStringLiteral("/usr/share/misc/pci.ids"),
        QStringLiteral("/usr/share/pci.ids"),
    };
    for (const QString &path : kPaths) {
        if (QFileInfo::exists(path))
            return path;
    }
    return {};
}

QString detectGpus()
{
    struct PciGpu
    {
        QString vendorHex;
        QString deviceHex;
    };

    QList<PciGpu> found;

    QDir pciDir(QStringLiteral("/sys/bus/pci/devices"));
    if (pciDir.exists()) {
        const QStringList devices =
            pciDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QString &dev : devices) {
            const QString base = QStringLiteral("/sys/bus/pci/devices/") + dev + QLatin1Char('/');
            const QString cls = readTrimmedFile(base + QStringLiteral("class"), 32).toLower();
            if (!cls.startsWith(QLatin1String("0x0300"))
                && !cls.startsWith(QLatin1String("0x0302"))
                && !cls.startsWith(QLatin1String("0x0380"))) {
                continue;
            }
            const QString vendor = normalizeHex4(readTrimmedFile(base + QStringLiteral("vendor"), 32));
            const QString device = normalizeHex4(readTrimmedFile(base + QStringLiteral("device"), 32));
            if (!vendor.isEmpty())
                found.append({vendor, device});
        }
    }

    if (found.isEmpty()) {
        QDir drmDir(QStringLiteral("/sys/class/drm"));
        if (drmDir.exists()) {
            static const QRegularExpression kCardRe(QStringLiteral("^card[0-9]+$"));
            const QStringList cards =
                drmDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
            for (const QString &card : cards) {
                if (!kCardRe.match(card).hasMatch())
                    continue;
                const QString base = QStringLiteral("/sys/class/drm/") + card + QStringLiteral("/device/");
                const QString vendor = normalizeHex4(readTrimmedFile(base + QStringLiteral("vendor"), 32));
                const QString device = normalizeHex4(readTrimmedFile(base + QStringLiteral("device"), 32));
                if (!vendor.isEmpty())
                    found.append({vendor, device});
            }
        }
    }

    if (found.isEmpty())
        return QStringLiteral("Unknown");

    QSet<QString> wantedVendors;
    QSet<QString> wantedPairs;
    for (const PciGpu &gpu : found) {
        wantedVendors.insert(gpu.vendorHex);
        if (!gpu.deviceHex.isEmpty())
            wantedPairs.insert(gpu.vendorHex + QLatin1Char(':') + gpu.deviceHex);
    }

    QHash<QString, QString> vendorNames;
    QHash<QString, QString> deviceNames;

    const QString pciIdsPath = findPciIdsFile();
    if (!pciIdsPath.isEmpty()) {
        QFile file(pciIdsPath);
        if (file.open(QIODevice::ReadOnly)) {
            QString activeVendor;
            bool trackVendor = false;
            while (!file.atEnd()) {
                const QByteArray line = file.readLine();
                if (line.isEmpty() || line.at(0) == '#' || line.at(0) == '\n' || line.at(0) == '\r')
                    continue;

                // Stop at device classes section.
                if (line.at(0) == 'C' && line.size() > 1 && line.at(1) == ' ')
                    break;

                if (line.at(0) != '\t') {
                    if (line.size() >= 6 && line.at(4) == ' ') {
                        const QString vid = QString::fromLatin1(line.left(4)).toLower();
                        trackVendor = wantedVendors.contains(vid);
                        if (trackVendor) {
                            activeVendor = vid;
                            vendorNames.insert(vid, QString::fromUtf8(line.mid(5)).trimmed());
                        } else {
                            activeVendor.clear();
                        }
                    } else {
                        trackVendor = false;
                        activeVendor.clear();
                    }
                } else if (trackVendor && line.size() >= 7 && line.at(1) != '\t' && line.at(5) == ' ') {
                    const QString did = QString::fromLatin1(line.mid(1, 4)).toLower();
                    const QString pairKey = activeVendor + QLatin1Char(':') + did;
                    if (wantedPairs.contains(pairKey)) {
                        deviceNames.insert(pairKey, QString::fromUtf8(line.mid(6)).trimmed());
                        if (deviceNames.size() == wantedPairs.size()
                            && vendorNames.size() == wantedVendors.size()) {
                            break;
                        }
                    }
                }
            }
        }
    }

    QStringList result;
    QSet<QString> seen;
    for (const PciGpu &gpu : found) {
        QString label;
        const QString pairKey = gpu.vendorHex + QLatin1Char(':') + gpu.deviceHex;
        const QString rawVendor = vendorNames.value(gpu.vendorHex);
        const QString rawDevice = deviceNames.value(pairKey);

        if (!rawVendor.isEmpty() && !rawDevice.isEmpty()) {
            const QString v = shortenGpuVendor(rawVendor);
            const QString d = extractGpuDeviceName(rawDevice);
            label = v.isEmpty() ? d : (v + QLatin1Char(' ') + d);
        } else {
            label = fallbackVendorGpuName(gpu.vendorHex);
        }

        if (!label.isEmpty() && !seen.contains(label)) {
            seen.insert(label);
            result.append(label);
            if (result.size() >= 3)
                break;
        }
    }

    return result.isEmpty() ? QStringLiteral("Unknown") : result.join(QLatin1Char('|'));
}

QString readPacmanPackageVersion(const QStringList &candidateNames)
{
    QDir dbDir(QStringLiteral("/var/lib/pacman/local"));
    if (!dbDir.exists())
        return {};

    for (const QString &pkgName : candidateNames) {
        const QStringList dirs = dbDir.entryList(
            QStringList{pkgName + QStringLiteral("-*")},
            QDir::Dirs | QDir::NoDotAndDotDot,
            QDir::Name);
        for (const QString &dirName : dirs) {
            QFile desc(dbDir.filePath(dirName + QStringLiteral("/desc")));
            if (!desc.open(QIODevice::ReadOnly))
                continue;
            const QString text = QString::fromUtf8(desc.read(8192));
            const QStringList lines = text.split(QLatin1Char('\n'));
            QString foundName;
            QString foundVersion;
            for (qsizetype i = 0; i + 1 < lines.size(); ++i) {
                const QString line = lines.at(i).trimmed();
                if (line == QLatin1String("%NAME%"))
                    foundName = lines.at(i + 1).trimmed();
                else if (line == QLatin1String("%VERSION%"))
                    foundVersion = lines.at(i + 1).trimmed();
            }
            if (foundName == pkgName && !foundVersion.isEmpty()) {
                // Strip optional epoch (N:) and pkgrel (-rel).
                const qsizetype colon = foundVersion.indexOf(QLatin1Char(':'));
                if (colon >= 0)
                    foundVersion = foundVersion.mid(colon + 1);
                const qsizetype dash = foundVersion.lastIndexOf(QLatin1Char('-'));
                if (dash > 0)
                    foundVersion.truncate(dash);
                return foundVersion;
            }
        }
    }
    return {};
}

QString queryHyprlandVersionIpc(const QString &sig, const QString &runtimeDir)
{
    static const QRegularExpression kSigRe(QStringLiteral("^[A-Za-z0-9._-]+$"));
    if (sig.isEmpty() || sig.size() > 128 || !kSigRe.match(sig).hasMatch())
        return {};
    if (sig == QLatin1String(".") || sig == QLatin1String("..")
        || sig.contains(QLatin1String(".."))) {
        return {};
    }

    const uid_t myUid = ::geteuid();
    auto isOwnedSocket = [myUid](const QString &sigDir, const QString &sockFile) -> bool {
        struct stat dirSt = {};
        const QByteArray nativeDir = QFile::encodeName(sigDir);
        if (::lstat(nativeDir.constData(), &dirSt) != 0
            || !S_ISDIR(dirSt.st_mode)
            || dirSt.st_uid != myUid) {
            return false;
        }
        struct stat sockSt = {};
        const QByteArray nativeSock = QFile::encodeName(sockFile);
        return ::lstat(nativeSock.constData(), &sockSt) == 0
            && S_ISSOCK(sockSt.st_mode)
            && sockSt.st_uid == myUid;
    };

    QString socketPath;
    if (!runtimeDir.isEmpty() && QDir::isAbsolutePath(runtimeDir)) {
        const QString sigDir = QDir::cleanPath(runtimeDir) + QStringLiteral("/hypr/") + sig;
        const QString candidate = sigDir + QStringLiteral("/.socket.sock");
        if (isOwnedSocket(sigDir, candidate))
            socketPath = candidate;
    }
    if (socketPath.isEmpty()) {
        const QString sigDir = QStringLiteral("/tmp/hypr/") + sig;
        const QString fallback = sigDir + QStringLiteral("/.socket.sock");
        if (isOwnedSocket(sigDir, fallback))
            socketPath = fallback;
    }
    if (socketPath.isEmpty())
        return {};

    constexpr qint64 kDeadlineMs = 200;
    constexpr qint64 kMaxReplyBytes = 64 * 1024;

    QElapsedTimer timer;
    timer.start();
    auto remainingMs = [&timer]() -> int {
        const qint64 rem = kDeadlineMs - timer.elapsed();
        return rem > 0 ? static_cast<int>(rem) : 0;
    };

    QLocalSocket sock;
    sock.connectToServer(socketPath);
    if (!sock.waitForConnected(remainingMs()))
        return {};

    sock.write("j/version");
    sock.flush();

    QByteArray reply;
    while (reply.size() < kMaxReplyBytes) {
        const int rem = remainingMs();
        if (rem <= 0)
            break;
        if (sock.bytesAvailable() == 0 && !sock.waitForReadyRead(rem))
            break;
        const qint64 room = kMaxReplyBytes - reply.size();
        const QByteArray chunk = sock.read(room);
        if (chunk.isEmpty())
            break;
        reply.append(chunk);
    }
    sock.disconnectFromServer();

    if (reply.isEmpty())
        return {};

    const QJsonDocument doc = QJsonDocument::fromJson(reply);
    if (!doc.isObject())
        return {};

    const QJsonObject obj = doc.object();
    QString ver = obj.value(QStringLiteral("version")).toString().trimmed();
    if (ver.isEmpty())
        ver = obj.value(QStringLiteral("tag")).toString().trimmed();
    if (ver.startsWith(QLatin1Char('v')) && ver.size() > 1 && ver.at(1).isDigit())
        ver = ver.mid(1);
    return ver;
}

QString detectHyprlandVersion(const QString &hyprSig, const QString &runtimeDir)
{
    QString ver = queryHyprlandVersionIpc(hyprSig, runtimeDir);
    if (!ver.isEmpty())
        return ver;
    return readPacmanPackageVersion({
        QStringLiteral("hyprlerp"),
        QStringLiteral("hyprlerp-git"),
        QStringLiteral("hyprland"),
        QStringLiteral("hyprland-git"),
    });
}

QString queryQuickshellVersionCliOnce(const QStringList &pathDirs)
{
    static const QString cached = [&pathDirs]() -> QString {
        QString bin = QStandardPaths::findExecutable(QStringLiteral("qs"), pathDirs);
        if (bin.isEmpty())
            bin = QStandardPaths::findExecutable(QStringLiteral("quickshell"), pathDirs);
        if (bin.isEmpty())
            return {};

        QProcess proc;
        proc.start(bin, {QStringLiteral("--version")});
        if (!proc.waitForFinished(300)) {
            proc.kill();
            proc.waitForFinished(50);
            return {};
        }

        const QString out = QString::fromUtf8(proc.readAllStandardOutput()).trimmed();
        if (out.isEmpty())
            return {};

        static const QRegularExpression kVerRe(
            QStringLiteral("\\b([0-9]+\\.[0-9]+(?:\\.[0-9]+)?(?:[+-][^\\s,)]+)?)\\b"));
        const QRegularExpressionMatch match = kVerRe.match(out);
        if (match.hasMatch())
            return match.captured(1);

        const QString firstLine = out.section(QLatin1Char('\n'), 0, 0).trimmed();
        return firstLine.left(64);
    }();
    return cached;
}

QString detectQuickshellVersion(const QString &appName, const QString &appVer,
                                const QStringList &pathDirs)
{
    if (appName.contains(QLatin1String("quickshell"), Qt::CaseInsensitive)
        || appName.contains(QLatin1String("quicklerp"), Qt::CaseInsensitive)) {
        if (!appVer.isEmpty())
            return appVer;
    }

    const QString pkgVer = readPacmanPackageVersion({
        QStringLiteral("quicklerp"),
        QStringLiteral("quicklerp-git"),
        QStringLiteral("quickshell"),
        QStringLiteral("quickshell-git"),
    });
    if (!pkgVer.isEmpty())
        return pkgVer;

    return queryQuickshellVersionCliOnce(pathDirs);
}

quint64 readMemTotalKiB()
{
    QFile file(QStringLiteral("/proc/meminfo"));
    if (!file.open(QIODevice::ReadOnly))
        return 0;
    const QList<QByteArray> lines = file.readAll().split('\n');
    for (const QByteArray &line : lines) {
        if (line.startsWith("MemTotal:")) {
            const QStringList parts =
                QString::fromLatin1(line).split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (parts.size() >= 2) {
                bool ok = false;
                const quint64 kib = parts.at(1).toULongLong(&ok);
                if (ok)
                    return kib;
            }
            break;
        }
    }
    return 0;
}

qint64 readUptimeSeconds()
{
    const QString text = readTrimmedFile(QStringLiteral("/proc/uptime"), 128);
    if (text.isEmpty())
        return 0;
    const QString first = text.section(QLatin1Char(' '), 0, 0);
    bool ok = false;
    const double secs = first.toDouble(&ok);
    return (ok && std::isfinite(secs) && secs >= 0.0) ? static_cast<qint64>(secs) : 0;
}

QString findAudioPlayer(const QStringList &pathDirs)
{
    static constexpr const char *kPlayers[] = {
        "pw-play",
        "paplay",
        "canberra-gtk-play",
    };
    for (const char *player : kPlayers) {
        const QString name = QString::fromLatin1(player);
        if (!QStandardPaths::findExecutable(name, pathDirs).isEmpty())
            return name;
    }
    return QStringLiteral("none");
}

#ifdef LERP_HAVE_PULSE

constexpr const char *kMonoSinkName = "lerp_a11y_mono";

QString monoPrevSinkFilePath()
{
    const QString stateHome = LerpPosix::xdgDir("XDG_STATE_HOME", QStringLiteral(".local/state"));
    return stateHome + QStringLiteral("/lerp/a11y-audio-prev-sink");
}

bool writeMonoPrevSinkFile(const QString &filePath, const QString &sinkName)
{
    constexpr QFileDevice::Permissions kMode0600 =
        QFileDevice::ReadOwner | QFileDevice::WriteOwner;
    return LerpPosix::writeAtomicFile(filePath, sinkName.toUtf8() + '\n', 0700, kMode0600);
}

QString readMonoPrevSinkFile(const QString &filePath)
{
    const QString stateDir = QFileInfo(filePath).absolutePath();
    struct stat dirSt = {};
    const QByteArray nativeDir = QFile::encodeName(stateDir);
    if (::lstat(nativeDir.constData(), &dirSt) != 0
        || !S_ISDIR(dirSt.st_mode)
        || dirSt.st_uid != ::geteuid()) {
        return {};
    }

    constexpr qsizetype kMaxPrevSinkBytes = 512;
    const auto bytes = LerpPosix::readFileBoundedNoFollow(filePath, kMaxPrevSinkBytes, true);
    return bytes ? QString::fromUtf8(*bytes).trimmed() : QString();
}

bool hasExactSinkNameArg(QByteArrayView args, QByteArrayView expectedName)
{
    qsizetype i = 0;
    const qsizetype n = args.size();
    while (i < n) {
        while (i < n && (args[i] == ' ' || args[i] == '\t' || args[i] == '\r' || args[i] == '\n'))
            ++i;
        if (i >= n)
            break;

        QByteArray token;
        char quote = '\0';
        while (i < n) {
            const char c = args[i];
            if (quote != '\0') {
                if (c == quote) {
                    quote = '\0';
                    ++i;
                    continue;
                }
                if (quote == '"' && c == '\\' && i + 1 < n) {
                    token.append(args[i + 1]);
                    i += 2;
                    continue;
                }
                token.append(c);
                ++i;
            } else {
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                    break;
                if (c == '"' || c == '\'') {
                    quote = c;
                    ++i;
                    continue;
                }
                token.append(c);
                ++i;
            }
        }

        const qsizetype eq = token.indexOf('=');
        if (eq > 0
            && QByteArrayView(token).left(eq) == "sink_name"
            && QByteArrayView(token).mid(eq + 1) == expectedName) {
            return true;
        }
    }
    return false;
}

class PulseSession
{
public:
    PulseSession() = default;
    ~PulseSession() { close(); }

    PulseSession(const PulseSession &) = delete;
    PulseSession &operator=(const PulseSession &) = delete;

    bool connect(int timeoutMs = 500)
    {
        m_ml = pa_mainloop_new();
        if (!m_ml)
            return false;

        pa_mainloop_api *api = pa_mainloop_get_api(m_ml);
        m_ctx = pa_context_new(api, "lerp-system-info");
        if (!m_ctx) {
            close();
            return false;
        }

        if (pa_context_connect(m_ctx, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
            close();
            return false;
        }

        const bool ready = waitUntil(
            [this]() {
                const pa_context_state_t st = pa_context_get_state(m_ctx);
                return st == PA_CONTEXT_READY
                    || st == PA_CONTEXT_FAILED
                    || st == PA_CONTEXT_TERMINATED;
            },
            timeoutMs);

        if (!ready || pa_context_get_state(m_ctx) != PA_CONTEXT_READY) {
            close();
            return false;
        }
        return true;
    }

    pa_context *context() const { return m_ctx; }

    bool waitOperation(pa_operation *op, int timeoutMs = 500)
    {
        if (!op)
            return false;

        const bool done = waitUntil(
            [this, op]() {
                const pa_context_state_t st = pa_context_get_state(m_ctx);
                if (st != PA_CONTEXT_READY)
                    return true;
                return pa_operation_get_state(op) != PA_OPERATION_RUNNING;
            },
            timeoutMs);

        const bool completed = done
            && pa_context_get_state(m_ctx) == PA_CONTEXT_READY
            && pa_operation_get_state(op) == PA_OPERATION_DONE;
        if (pa_operation_get_state(op) == PA_OPERATION_RUNNING)
            pa_operation_cancel(op);
        pa_operation_unref(op);
        return completed;
    }

    QString defaultSinkName()
    {
        struct State
        {
            QString sink;
        } st;

        pa_operation *op = pa_context_get_server_info(
            m_ctx,
            [](pa_context *, const pa_server_info *info, void *userdata) {
                auto *s = static_cast<State *>(userdata);
                if (info && info->default_sink_name)
                    s->sink = QString::fromUtf8(info->default_sink_name);
            },
            &st);
        waitOperation(op);
        return st.sink;
    }

    struct SinkSnapshot
    {
        bool valid = false;
        QString name;
        pa_cvolume volume{};
        pa_channel_map channelMap{};
    };

    SinkSnapshot getSink(const QString &sinkName)
    {
        SinkSnapshot snap;
        if (sinkName.isEmpty())
            return snap;

        const QByteArray utf8 = sinkName.toUtf8();
        pa_operation *op = pa_context_get_sink_info_by_name(
            m_ctx,
            utf8.constData(),
            [](pa_context *, const pa_sink_info *info, int eol, void *userdata) {
                if (eol != 0 || !info)
                    return;
                auto *s = static_cast<SinkSnapshot *>(userdata);
                s->valid = true;
                s->name = info->name ? QString::fromUtf8(info->name) : QString();
                s->volume = info->volume;
                s->channelMap = info->channel_map;
            },
            &snap);
        waitOperation(op);
        return snap;
    }

    QStringList listSinkNames()
    {
        QStringList names;
        pa_operation *op = pa_context_get_sink_info_list(
            m_ctx,
            [](pa_context *, const pa_sink_info *info, int eol, void *userdata) {
                if (eol != 0 || !info || !info->name)
                    return;
                auto *list = static_cast<QStringList *>(userdata);
                list->append(QString::fromUtf8(info->name));
            },
            &names);
        waitOperation(op);
        return names;
    }

    QList<uint32_t> findMonoModuleIndices()
    {
        QList<uint32_t> indices;
        pa_operation *op = pa_context_get_module_info_list(
            m_ctx,
            [](pa_context *, const pa_module_info *info, int eol, void *userdata) {
                if (eol != 0 || !info || !info->name)
                    return;
                if (QByteArrayView(info->name) != "module-remap-sink")
                    return;
                if (!info->argument)
                    return;
                if (hasExactSinkNameArg(QByteArrayView(info->argument), kMonoSinkName)) {
                    auto *list = static_cast<QList<uint32_t> *>(userdata);
                    list->append(info->index);
                }
            },
            &indices);
        waitOperation(op);
        return indices;
    }

    bool setDefaultSink(const QString &sinkName)
    {
        if (sinkName.isEmpty())
            return false;
        int ok = 0;
        const QByteArray utf8 = sinkName.toUtf8();
        pa_operation *op = pa_context_set_default_sink(
            m_ctx,
            utf8.constData(),
            [](pa_context *, int success, void *userdata) {
                *static_cast<int *>(userdata) = success;
            },
            &ok);
        return waitOperation(op) && ok != 0;
    }

    bool setDefaultSource(const QString &sourceName)
    {
        if (sourceName.isEmpty())
            return false;
        int ok = 0;
        const QByteArray utf8 = sourceName.toUtf8();
        pa_operation *op = pa_context_set_default_source(
            m_ctx,
            utf8.constData(),
            [](pa_context *, int success, void *userdata) {
                *static_cast<int *>(userdata) = success;
            },
            &ok);
        return waitOperation(op) && ok != 0;
    }

    QString findSinkNameByObjectId(const QString &objectId)
    {
        struct Lookup {
            QByteArray wantId;
            QString foundName;
            QString fallbackIndexName;
        } st{objectId.toUtf8(), {}, {}};

        pa_operation *op = pa_context_get_sink_info_list(
            m_ctx,
            [](pa_context *, const pa_sink_info *info, int eol, void *userdata) {
                if (eol != 0 || !info || !info->name)
                    return;
                auto *s = static_cast<Lookup *>(userdata);
                if (!s->foundName.isEmpty())
                    return;
                const char *objId = info->proplist
                    ? pa_proplist_gets(info->proplist, "object.id")
                    : nullptr;
                if (objId && s->wantId == objId) {
                    s->foundName = QString::fromUtf8(info->name);
                    return;
                }
                if (!objId && s->fallbackIndexName.isEmpty()
                    && QString::number(info->index).toUtf8() == s->wantId) {
                    s->fallbackIndexName = QString::fromUtf8(info->name);
                }
            },
            &st);
        waitOperation(op);
        return !st.foundName.isEmpty() ? st.foundName : st.fallbackIndexName;
    }

    QString findSourceNameByObjectId(const QString &objectId)
    {
        struct Lookup {
            QByteArray wantId;
            QString foundName;
            QString fallbackIndexName;
        } st{objectId.toUtf8(), {}, {}};

        pa_operation *op = pa_context_get_source_info_list(
            m_ctx,
            [](pa_context *, const pa_source_info *info, int eol, void *userdata) {
                if (eol != 0 || !info || !info->name)
                    return;
                auto *s = static_cast<Lookup *>(userdata);
                if (!s->foundName.isEmpty())
                    return;
                const char *objId = info->proplist
                    ? pa_proplist_gets(info->proplist, "object.id")
                    : nullptr;
                if (objId && s->wantId == objId) {
                    s->foundName = QString::fromUtf8(info->name);
                    return;
                }
                if (!objId && s->fallbackIndexName.isEmpty()
                    && QString::number(info->index).toUtf8() == s->wantId) {
                    s->fallbackIndexName = QString::fromUtf8(info->name);
                }
            },
            &st);
        waitOperation(op);
        return !st.foundName.isEmpty() ? st.foundName : st.fallbackIndexName;
    }

    bool setSinkVolume(const QString &sinkName, const pa_cvolume &volume)
    {
        if (sinkName.isEmpty())
            return false;
        int ok = 0;
        const QByteArray utf8 = sinkName.toUtf8();
        pa_operation *op = pa_context_set_sink_volume_by_name(
            m_ctx,
            utf8.constData(),
            &volume,
            [](pa_context *, int success, void *userdata) {
                *static_cast<int *>(userdata) = success;
            },
            &ok);
        return waitOperation(op) && ok != 0;
    }

    uint32_t loadModule(const QString &moduleName, const QString &args)
    {
        uint32_t idx = PA_INVALID_INDEX;
        const QByteArray nameUtf8 = moduleName.toUtf8();
        const QByteArray argsUtf8 = args.toUtf8();
        pa_operation *op = pa_context_load_module(
            m_ctx,
            nameUtf8.constData(),
            argsUtf8.constData(),
            [](pa_context *, uint32_t index, void *userdata) {
                *static_cast<uint32_t *>(userdata) = index;
            },
            &idx);
        return waitOperation(op, 1000) ? idx : PA_INVALID_INDEX;
    }

    bool unloadModule(uint32_t index)
    {
        int ok = 0;
        pa_operation *op = pa_context_unload_module(
            m_ctx,
            index,
            [](pa_context *, int success, void *userdata) {
                *static_cast<int *>(userdata) = success;
            },
            &ok);
        return waitOperation(op) && ok != 0;
    }

private:
    bool waitUntil(const std::function<bool()> &done, int timeoutMs)
    {
        QElapsedTimer timer;
        timer.start();
        while (!done()) {
            const qint64 elapsed = timer.elapsed();
            if (elapsed >= timeoutMs)
                return false;
            const int remainingUs = static_cast<int>((timeoutMs - elapsed) * 1000);
            const int stepUs = std::min(remainingUs, 50000);
            if (pa_mainloop_prepare(m_ml, stepUs) < 0)
                return false;
            if (pa_mainloop_poll(m_ml) < 0)
                return false;
            if (pa_mainloop_dispatch(m_ml) < 0)
                return false;
        }
        return true;
    }

    void close()
    {
        if (m_ctx) {
            pa_context_disconnect(m_ctx);
            pa_context_unref(m_ctx);
            m_ctx = nullptr;
        }
        if (m_ml) {
            pa_mainloop_free(m_ml);
            m_ml = nullptr;
        }
    }

    pa_mainloop *m_ml = nullptr;
    pa_context *m_ctx = nullptr;
};

bool isAllAsciiDigits(const QString &s)
{
    if (s.isEmpty())
        return false;
    for (const QChar ch : s) {
        const char16_t u = ch.unicode();
        if (u < '0' || u > '9')
            return false;
    }
    return true;
}

#endif // LERP_HAVE_PULSE

struct AboutContext
{
    QString hyprSig;
    QString runtimeDir;
    QString appName;
    QString appVer;
    QStringList pathDirs;
};

AboutContext captureAboutContext()
{
    AboutContext ctx;
    ctx.hyprSig = qEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE");
    ctx.runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (QCoreApplication::instance()) {
        ctx.appName = QCoreApplication::applicationName();
        ctx.appVer = QCoreApplication::applicationVersion().trimmed();
    }
    ctx.pathDirs = qEnvironmentVariable("PATH").split(QDir::listSeparator(), Qt::SkipEmptyParts);
    return ctx;
}

struct SoundContext
{
    QString dataHome;
    QStringList pathDirs;
};

SoundContext captureSoundContext()
{
    return {
        LerpPosix::xdgDir("XDG_DATA_HOME", QStringLiteral(".local/share")),
        qEnvironmentVariable("PATH").split(QDir::listSeparator(), Qt::SkipEmptyParts),
    };
}

QVariantMap buildAboutInfo(const QDBusConnection &sysBus, const AboutContext &ctx)
{
    QVariantMap out;

    const QVariantMap hostProps = queryHostname1Properties(sysBus);
    const QString hostChassis = hostProps.value(QStringLiteral("Chassis")).toString().trimmed().toLower();

    const QString vendor = readDmi(QStringLiteral("sys_vendor"));
    const QString pname = readDmi(QStringLiteral("product_name"));
    const QString pver = readDmi(QStringLiteral("product_version"));
    const QString bvendor = readDmi(QStringLiteral("board_vendor"));
    const QString bname = readDmi(QStringLiteral("board_name"));

    QString model;
    if (!SystemInfo::isJunkDmi(pname)) {
        model = pname;
        // Lenovo stores the marketing name in product_version and a model code in product_name.
        if (!SystemInfo::isJunkDmi(pver) && vendor.contains(QLatin1String("lenovo"), Qt::CaseInsensitive))
            model = pver;
    } else if (!SystemInfo::isJunkDmi(bname)) {
        if (!SystemInfo::isJunkDmi(bvendor)) {
            const QString cleaned = SystemInfo::cleanVendor(bvendor);
            model = cleaned.isEmpty() ? bname : (cleaned + QLatin1Char(' ') + bname);
        } else {
            model = bname;
        }
    } else {
        const QString hwModel = hostProps.value(QStringLiteral("HardwareModel")).toString().trimmed();
        if (!SystemInfo::isJunkDmi(hwModel))
            model = hwModel;
    }

    QString vend;
    if (!SystemInfo::isJunkDmi(vendor))
        vend = SystemInfo::cleanVendor(vendor);
    if (vend.isEmpty() && !SystemInfo::isJunkDmi(bvendor))
        vend = SystemInfo::cleanVendor(bvendor);
    if (vend.isEmpty()) {
        const QString hwVend = hostProps.value(QStringLiteral("HardwareVendor")).toString().trimmed();
        if (!SystemInfo::isJunkDmi(hwVend))
            vend = SystemInfo::cleanVendor(hwVend);
    }

    QString kind = QStringLiteral("Computer");
    QString kindKey = QStringLiteral("desktop");
    bool okChassis = false;
    const int chassisType = readDmi(QStringLiteral("chassis_type")).toInt(&okChassis);
    if (okChassis) {
        switch (chassisType) {
        case 8:
        case 9:
        case 10:
        case 14:
        case 31:
        case 32:
            kind = QStringLiteral("Laptop");
            kindKey = QStringLiteral("laptop");
            break;
        case 30:
            kind = QStringLiteral("Tablet");
            kindKey = QStringLiteral("tablet");
            break;
        case 3:
        case 4:
        case 5:
        case 6:
        case 7:
        case 13:
        case 15:
        case 16:
        case 17:
        case 23:
        case 24:
        case 35:
        case 36:
            kind = QStringLiteral("Desktop");
            kindKey = QStringLiteral("desktop");
            break;
        case 11:
            kind = QStringLiteral("Handheld");
            kindKey = QStringLiteral("tablet");
            break;
        default:
            break;
        }
    } else if (!hostChassis.isEmpty()) {
        if (hostChassis == QLatin1String("laptop") || hostChassis == QLatin1String("convertible")) {
            kind = QStringLiteral("Laptop");
            kindKey = QStringLiteral("laptop");
        } else if (hostChassis == QLatin1String("tablet") || hostChassis == QLatin1String("handset")) {
            kind = QStringLiteral("Tablet");
            kindKey = QStringLiteral("tablet");
        } else if (hostChassis == QLatin1String("desktop") || hostChassis == QLatin1String("server")) {
            kind = QStringLiteral("Desktop");
            kindKey = QStringLiteral("desktop");
        }
    }

    if (kind == QLatin1String("Computer") && hasBatteryPowerSupply()) {
        kind = QStringLiteral("Laptop");
        kindKey = QStringLiteral("laptop");
    }

    QFile cpuInfoFile(QStringLiteral("/proc/cpuinfo"));
    QString cpuInfoText;
    if (cpuInfoFile.open(QIODevice::ReadOnly))
        cpuInfoText = QString::fromUtf8(cpuInfoFile.readAll());

    if (detectVirtualMachine(cpuInfoText, vendor, pname, hostChassis))
        kind = QStringLiteral("Virtual Machine");

    struct utsname uts = {};
    const bool hasUname = (::uname(&uts) == 0);

    QString hostname = readTrimmedFile(QStringLiteral("/etc/hostname"), 256);
    if (hostname.isEmpty())
        hostname = hostProps.value(QStringLiteral("Hostname")).toString().trimmed();
    if (hostname.isEmpty() && hasUname)
        hostname = QString::fromLocal8Bit(uts.nodename);

    QString serial = readDmi(QStringLiteral("product_serial"));
    if (SystemInfo::isJunkDmi(serial))
        serial = readDmi(QStringLiteral("board_serial"));
    if (SystemInfo::isJunkDmi(serial))
        serial.clear();

    const QString sub = vend.isEmpty()
        ? kind
        : (kind + QStringLiteral(" \u00b7 ") + vend);

    out.insert(QStringLiteral("model"), model);
    out.insert(QStringLiteral("sub"), sub);
    out.insert(QStringLiteral("kind"), kindKey);
    out.insert(QStringLiteral("hostname"), hostname);
    out.insert(QStringLiteral("serial"), serial);

    const CpuSummary cpu = readCpuSummary(cpuInfoText);
    out.insert(QStringLiteral("cpu"), cpu.model);
    if (cpu.cores > 0 && cpu.threads > 0) {
        if (cpu.cores == cpu.threads) {
            out.insert(QStringLiteral("cpusub"),
                       QStringLiteral("%1 cores").arg(cpu.cores));
        } else {
            out.insert(QStringLiteral("cpusub"),
                       QStringLiteral("%1 cores, %2 threads").arg(cpu.cores).arg(cpu.threads));
        }
    } else {
        out.insert(QStringLiteral("cpusub"), QString());
    }

    out.insert(QStringLiteral("gpu"), detectGpus());

    const int memGb = SystemInfo::roundMemTotalGb(readMemTotalKiB());
    out.insert(QStringLiteral("mem"),
               memGb > 0 ? QStringLiteral("%1 GB").arg(memGb) : QString());

    struct statvfs vfs = {};
    if (::statvfs("/", &vfs) == 0 && vfs.f_frsize > 0) {
        const double blockSize = static_cast<double>(vfs.f_frsize);
        const double totalBytes = static_cast<double>(vfs.f_blocks) * blockSize;
        const double availBytes = static_cast<double>(vfs.f_bavail) * blockSize;
        const double usedBytes =
            static_cast<double>(vfs.f_blocks >= vfs.f_bfree ? (vfs.f_blocks - vfs.f_bfree) : 0)
            * blockSize;

        out.insert(QStringLiteral("disk"), SystemInfo::formatStorageBytes(totalBytes));
        out.insert(QStringLiteral("diskused"), SystemInfo::formatStorageBytes(usedBytes));
        out.insert(QStringLiteral("disksub"),
                   SystemInfo::formatStorageBytes(availBytes) + QStringLiteral(" available"));
    } else {
        out.insert(QStringLiteral("disk"), QString());
        out.insert(QStringLiteral("diskused"), QString());
        out.insert(QStringLiteral("disksub"), QString());
    }

    out.insert(QStringLiteral("kernel"),
               hasUname ? QString::fromLocal8Bit(uts.release) : QString());
    out.insert(QStringLiteral("hyprland"), detectHyprlandVersion(ctx.hyprSig, ctx.runtimeDir));
    out.insert(QStringLiteral("quickshell"),
               detectQuickshellVersion(ctx.appName, ctx.appVer, ctx.pathDirs));

    QString osReleaseText = readTrimmedFile(QStringLiteral("/etc/os-release"), 16384);
    if (osReleaseText.isEmpty())
        osReleaseText = readTrimmedFile(QStringLiteral("/usr/lib/os-release"), 16384);
    const QHash<QString, QString> os = SystemInfo::parseOsRelease(osReleaseText);

    QString osName = os.value(QStringLiteral("NAME"), QStringLiteral("Linux"));
    if (osName.endsWith(QLatin1String(" GNU/Linux")))
        osName.chop(10);
    else if (osName.endsWith(QLatin1String(" Linux")))
        osName.chop(6);

    QString osVer = os.value(QStringLiteral("VERSION"));
    if (osVer.isEmpty())
        osVer = os.value(QStringLiteral("VERSION_ID"));
    if (osVer.isEmpty()) {
        const QString buildId = os.value(QStringLiteral("BUILD_ID"));
        osVer = (buildId.isEmpty() || buildId == QLatin1String("rolling"))
            ? QStringLiteral("Rolling Release")
            : buildId;
    }

    out.insert(QStringLiteral("osname"), osName);
    out.insert(QStringLiteral("osver"), osVer);
    out.insert(QStringLiteral("pretty"),
               os.value(QStringLiteral("PRETTY_NAME"), QStringLiteral("Linux")));
    out.insert(QStringLiteral("logo"), os.value(QStringLiteral("LOGO")));
    out.insert(QStringLiteral("osid"), os.value(QStringLiteral("ID"), QStringLiteral("linux")));
    out.insert(QStringLiteral("home"),
               os.value(QStringLiteral("HOME_URL"), QStringLiteral("https://www.kernel.org")));
    out.insert(QStringLiteral("uptimeSeconds"), readUptimeSeconds());

    return out;
}

QVariantMap buildSoundInfo(const SoundContext &ctx)
{
    QVariantMap out;
    out.insert(QStringLiteral("player"), findAudioPlayer(ctx.pathDirs));

    bool pulseOk = false;
    double balance = 0.0;

#ifdef LERP_HAVE_PULSE
    PulseSession pa;
    if (pa.connect()) {
        pulseOk = true;
        const QString defSink = pa.defaultSinkName();
        const PulseSession::SinkSnapshot snap = pa.getSink(defSink);
        if (snap.valid
            && pa_cvolume_valid(&snap.volume)
            && pa_channel_map_valid(&snap.channelMap)
            && pa_cvolume_compatible_with_channel_map(&snap.volume, &snap.channelMap)
            && pa_channel_map_can_balance(&snap.channelMap)) {
            const float b = pa_cvolume_get_balance(&snap.volume, &snap.channelMap);
            if (std::isfinite(b))
                balance = std::clamp(static_cast<double>(b), -1.0, 1.0);
        }
    }
#endif

    out.insert(QStringLiteral("pulseAvailable"), pulseOk);
    out.insert(QStringLiteral("pactl"), pulseOk ? QStringLiteral("1") : QStringLiteral("0"));
    out.insert(QStringLiteral("balance"), balance);

    const QStringList soundDirs = {
        ctx.dataHome + QStringLiteral("/sounds/lerp"),
        QStringLiteral("/usr/share/sounds/freedesktop/stereo"),
    };
    out.insert(QStringLiteral("sounds"), SystemInfo::scanAlertSounds(soundDirs));

    return out;
}

QVariantMap buildAudioA11yStatus()
{
    QVariantMap out;
    bool audioOk = false;
    bool monoActive = false;
    QString defaultSink;

#ifdef LERP_HAVE_PULSE
    PulseSession pa;
    if (pa.connect()) {
        audioOk = true;
        defaultSink = pa.defaultSinkName();
        const QList<uint32_t> mods = pa.findMonoModuleIndices();
        monoActive = (defaultSink == QLatin1String(kMonoSinkName)) || !mods.isEmpty();
    }
#endif

    out.insert(QStringLiteral("audio"), audioOk ? QStringLiteral("1") : QStringLiteral("0"));
    out.insert(QStringLiteral("audioAvailable"), audioOk);
    out.insert(QStringLiteral("mono"), monoActive ? QStringLiteral("1") : QStringLiteral("0"));
    out.insert(QStringLiteral("monoActive"), monoActive);
    out.insert(QStringLiteral("default_sink"), defaultSink);
    return out;
}

} // namespace

SystemInfo::SystemInfo(QObject *parent)
    : QObject(parent)
{
}

bool SystemInfo::isJunkDmi(const QString &value)
{
    const QString s = value.trimmed().toLower();
    if (s.isEmpty() || s == QLatin1String("none")
        || s == QLatin1String("not applicable")
        || s == QLatin1String("not specified")
        || s == QLatin1String("n/a")
        || s == QLatin1String("-")) {
        return true;
    }
    if (s.startsWith(QLatin1String("unknown")))
        return true;
    if (s.contains(QLatin1String("to be filled"))
        || s.contains(QLatin1String("o.e.m"))
        || s.contains(QLatin1String("system product"))
        || s.contains(QLatin1String("system version"))
        || s.contains(QLatin1String("default string"))
        || s.contains(QLatin1String("type1productconfigid"))) {
        return true;
    }
    return false;
}

QString SystemInfo::cleanVendor(const QString &vendor)
{
    static const QRegularExpression kSuffixRe(
        QStringLiteral(",?\\s*(?:Inc|Corporation|Corp|Co\\.?\\s*,\\s*Ltd|Computer)\\.?"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression kMultiSpaceRe(QStringLiteral("\\s{2,}"));

    QString out = vendor;
    out.remove(kSuffixRe);
    out.replace(kMultiSpaceRe, QStringLiteral(" "));
    return out.trimmed();
}

QString SystemInfo::cleanCpuName(const QString &raw)
{
    static const QRegularExpression kAtRe(QStringLiteral(" @ .*$"));
    static const QRegularExpression kRadeonRe(QStringLiteral(" with Radeon.*$"));
    static const QRegularExpression kWithRe(QStringLiteral(" w/ .*$"));
    static const QRegularExpression kMultiSpaceRe(QStringLiteral("\\s{2,}"));

    QString out = raw;
    out.remove(QStringLiteral("(R)"));
    out.remove(QStringLiteral("(TM)"));
    out.replace(QStringLiteral(" CPU "), QStringLiteral(" "));
    if (out.endsWith(QStringLiteral(" CPU")))
        out.chop(4);
    out.remove(kAtRe);
    out.remove(kRadeonRe);
    out.remove(kWithRe);
    out.replace(kMultiSpaceRe, QStringLiteral(" "));
    return out.trimmed();
}

int SystemInfo::roundMemTotalGb(quint64 memTotalKiB)
{
    if (memTotalKiB == 0)
        return 0;
    const double g = static_cast<double>(memTotalKiB) / 1048576.0;
    static constexpr int kStdSizes[] = {
        1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024
    };
    int rounded = static_cast<int>(g + 0.5);
    for (int s : kStdSizes) {
        if (static_cast<double>(s) >= g) {
            rounded = s;
            break;
        }
    }
    return rounded;
}

QString SystemInfo::formatStorageBytes(double bytes)
{
    if (!std::isfinite(bytes) || bytes < 0.0)
        return QStringLiteral("0 GB");
    if (bytes >= 1e12)
        return QString::number(bytes / 1e12, 'f', 1) + QStringLiteral(" TB");
    return QString::number(static_cast<qint64>(bytes / 1e9 + 0.5)) + QStringLiteral(" GB");
}

QHash<QString, QString> SystemInfo::parseOsRelease(const QString &contents)
{
    QHash<QString, QString> out;
    const QStringList lines = contents.split(QLatin1Char('\n'));
    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        const qsizetype eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0)
            continue;
        const QString key = line.left(eq).trimmed();
        QString val = line.mid(eq + 1).trimmed();
        if (val.size() >= 2 && val.startsWith(QLatin1Char('"')) && val.endsWith(QLatin1Char('"'))) {
            val = val.mid(1, val.size() - 2);
            QString unescaped;
            unescaped.reserve(val.size());
            for (qsizetype i = 0; i < val.size(); ++i) {
                if (val.at(i) == QLatin1Char('\\') && i + 1 < val.size()) {
                    unescaped.append(val.at(i + 1));
                    ++i;
                } else {
                    unescaped.append(val.at(i));
                }
            }
            val = unescaped;
        } else if (val.size() >= 2 && val.startsWith(QLatin1Char('\''))
                   && val.endsWith(QLatin1Char('\''))) {
            val = val.mid(1, val.size() - 2);
        }
        out.insert(key, val);
    }
    return out;
}

QString SystemInfo::formatSoundLabel(const QString &fileName)
{
    QString base = fileName;
    const qsizetype dot = base.lastIndexOf(QLatin1Char('.'));
    if (dot > 0)
        base.truncate(dot);

    for (QChar &ch : base) {
        if (ch == QLatin1Char('_') || ch == QLatin1Char('-'))
            ch = QLatin1Char(' ');
    }

    const QStringList words = base.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    QStringList titled;
    titled.reserve(words.size());
    for (const QString &w : words) {
        if (w.isEmpty())
            continue;
        titled.append(w.at(0).toUpper() + w.mid(1));
    }
    return titled.join(QLatin1Char(' '));
}

QVariantList SystemInfo::scanAlertSounds(const QStringList &directories)
{
    static const QStringList kExcludedPrefixes = {
        QStringLiteral("audio-channel-"),
        QStringLiteral("audio-test-"),
        QStringLiteral("service-"),
        QStringLiteral("network-"),
        QStringLiteral("power-"),
        QStringLiteral("suspend-"),
        QStringLiteral("screen-"),
        QStringLiteral("window-"),
        QStringLiteral("phone-"),
        QStringLiteral("trash-"),
    };
    static const QStringList kFilters = {
        QStringLiteral("*.wav"),
        QStringLiteral("*.oga"),
        QStringLiteral("*.ogg"),
    };

    QVariantList sounds;
    QSet<QString> seenLabels;

    for (const QString &dirPath : directories) {
        QDir dir(dirPath);
        if (!dir.exists())
            continue;

        for (const QString &pattern : kFilters) {
            const QFileInfoList files =
                dir.entryInfoList(QStringList{pattern}, QDir::Files, QDir::Name);
            for (const QFileInfo &fi : files) {
                const QString base = fi.fileName();
                bool skip = false;
                for (const QString &prefix : kExcludedPrefixes) {
                    if (base.startsWith(prefix)) {
                        skip = true;
                        break;
                    }
                }
                if (skip)
                    continue;

                const QString label = formatSoundLabel(base);
                if (label.isEmpty() || seenLabels.contains(label))
                    continue;
                seenLabels.insert(label);

                QVariantMap item;
                item.insert(QStringLiteral("label"), label);
                item.insert(QStringLiteral("path"), fi.filePath());
                sounds.append(item);
            }
        }
    }

    return sounds;
}

bool SystemInfo::isValidPulseSinkName(const QString &name)
{
    if (name.isEmpty() || name.size() > 256)
        return false;
    static const QRegularExpression kSinkNameRe(QStringLiteral("^[A-Za-z0-9._:@/+~-]+$"));
    return kSinkNameRe.match(name).hasMatch();
}

void SystemInfo::cancelPending()
{
    m_async.cancelAll();
}

QVariantMap SystemInfo::aboutInfo() const
{
    return buildAboutInfo(QDBusConnection::systemBus(), captureAboutContext());
}

void SystemInfo::refreshAboutInfo()
{
    const AboutContext ctx = captureAboutContext();
    m_async.run(
        QStringLiteral("aboutInfo"),
        [ctx]() {
            LerpDBus::ScopedConnection scoped(QDBusConnection::SystemBus, "lerp-sysinfo-about");
            return buildAboutInfo(scoped.connection(), ctx);
        },
        [this](QVariantMap info) { emit aboutInfoReady(info); });
}

QVariantMap SystemInfo::soundInfo() const
{
    return buildSoundInfo(captureSoundContext());
}

void SystemInfo::refreshSoundInfo()
{
    const SoundContext ctx = captureSoundContext();
    m_async.run(
        QStringLiteral("soundInfo"),
        [ctx]() { return buildSoundInfo(ctx); },
        [this](QVariantMap info) { emit soundInfoReady(info); });
}

bool SystemInfo::setSinkBalance(double balance)
{
    if (!std::isfinite(balance))
        return false;
    const double clamped = std::clamp(balance, -1.0, 1.0);

#ifdef LERP_HAVE_PULSE
    PulseSession pa;
    if (!pa.connect())
        return false;
    const QString defSink = pa.defaultSinkName();
    const PulseSession::SinkSnapshot snap = pa.getSink(defSink);
    if (!snap.valid
        || !pa_cvolume_valid(&snap.volume)
        || !pa_channel_map_valid(&snap.channelMap)
        || !pa_cvolume_compatible_with_channel_map(&snap.volume, &snap.channelMap)
        || !pa_channel_map_can_balance(&snap.channelMap)) {
        return false;
    }

    pa_cvolume vol = snap.volume;
    if (!pa_cvolume_set_balance(&vol, &snap.channelMap, static_cast<float>(clamped)))
        return false;
    return pa.setSinkVolume(snap.name, vol);
#else
    Q_UNUSED(clamped);
    return false;
#endif
}

bool SystemInfo::setChannelVolumes(double left, double right)
{
    if (!std::isfinite(left) || !std::isfinite(right))
        return false;
    const double clampedLeft = std::clamp(left, 0.0, 1.5);
    const double clampedRight = std::clamp(right, 0.0, 1.5);

#ifdef LERP_HAVE_PULSE
    PulseSession pa;
    if (!pa.connect())
        return false;
    const QString defSink = pa.defaultSinkName();
    const PulseSession::SinkSnapshot snap = pa.getSink(defSink);
    if (!snap.valid || snap.volume.channels == 0)
        return false;

    const auto leftVol = static_cast<pa_volume_t>(
        std::llround(clampedLeft * static_cast<double>(PA_VOLUME_NORM)));
    const auto rightVol = static_cast<pa_volume_t>(
        std::llround(clampedRight * static_cast<double>(PA_VOLUME_NORM)));

    pa_cvolume vol = snap.volume;
    bool mappedAny = false;
    for (uint8_t i = 0; i < vol.channels && i < snap.channelMap.channels; ++i) {
        switch (snap.channelMap.map[i]) {
        case PA_CHANNEL_POSITION_FRONT_LEFT:
        case PA_CHANNEL_POSITION_REAR_LEFT:
        case PA_CHANNEL_POSITION_SIDE_LEFT:
        case PA_CHANNEL_POSITION_FRONT_LEFT_OF_CENTER:
        case PA_CHANNEL_POSITION_TOP_FRONT_LEFT:
        case PA_CHANNEL_POSITION_TOP_REAR_LEFT:
            vol.values[i] = leftVol;
            mappedAny = true;
            break;
        case PA_CHANNEL_POSITION_FRONT_RIGHT:
        case PA_CHANNEL_POSITION_REAR_RIGHT:
        case PA_CHANNEL_POSITION_SIDE_RIGHT:
        case PA_CHANNEL_POSITION_FRONT_RIGHT_OF_CENTER:
        case PA_CHANNEL_POSITION_TOP_FRONT_RIGHT:
        case PA_CHANNEL_POSITION_TOP_REAR_RIGHT:
            vol.values[i] = rightVol;
            mappedAny = true;
            break;
        default:
            break;
        }
    }

    if (!mappedAny) {
        if (vol.channels >= 2) {
            vol.values[0] = leftVol;
            vol.values[1] = rightVol;
        } else {
            vol.values[0] = std::max(leftVol, rightVol);
        }
    }

    return pa.setSinkVolume(snap.name, vol);
#else
    Q_UNUSED(clampedLeft);
    Q_UNUSED(clampedRight);
    return false;
#endif
}

QVariantMap SystemInfo::audioA11yStatus() const
{
    return buildAudioA11yStatus();
}

void SystemInfo::refreshAudioA11yStatus()
{
    m_async.run(
        QStringLiteral("audioA11y"),
        []() { return buildAudioA11yStatus(); },
        [this](QVariantMap status) { emit audioA11yStatusReady(status); });
}

bool SystemInfo::setMonoAudio(bool enabled)
{
#ifdef LERP_HAVE_PULSE
    PulseSession pa;
    if (!pa.connect())
        return false;

    const QString monoSink = QString::fromLatin1(kMonoSinkName);
    const QString prevFile = monoPrevSinkFilePath();

    if (enabled) {
        if (!pa.findMonoModuleIndices().isEmpty())
            return pa.setDefaultSink(monoSink);

        QString master = pa.defaultSinkName();
        if (master.isEmpty() || master == monoSink || !isValidPulseSinkName(master)) {
            master.clear();
            const QStringList sinks = pa.listSinkNames();
            for (const QString &sink : sinks) {
                if (sink != monoSink && isValidPulseSinkName(sink)) {
                    master = sink;
                    break;
                }
            }
        }
        if (master.isEmpty() || !isValidPulseSinkName(master))
            return false;

        writeMonoPrevSinkFile(prevFile, master);

        const QString args = QStringLiteral(
            "sink_name=%1 master=%2 channels=2 channel_map=mono,mono "
            "sink_properties=device.description=Mono_Audio")
                                 .arg(monoSink, master);
        const uint32_t modIdx = pa.loadModule(QStringLiteral("module-remap-sink"), args);
        if (modIdx == PA_INVALID_INDEX)
            return false;

        pa.setDefaultSink(monoSink);
        return true;
    }

    const QList<uint32_t> mods = pa.findMonoModuleIndices();
    bool allUnloaded = true;
    for (uint32_t idx : mods) {
        if (!pa.unloadModule(idx))
            allUnloaded = false;
    }

    const QString prev = readMonoPrevSinkFile(prevFile);
    if (!prev.isEmpty() && prev != monoSink && isValidPulseSinkName(prev))
        pa.setDefaultSink(prev);
    return allUnloaded;
#else
    Q_UNUSED(enabled);
    return false;
#endif
}

bool SystemInfo::setDefaultAudioNode(const QString &nodeName, bool isSource)
{
    if (!isValidPulseSinkName(nodeName))
        return false;

#ifdef LERP_HAVE_PULSE
    PulseSession pa;
    if (!pa.connect())
        return false;

    QString targetName = nodeName;
    if (isAllAsciiDigits(nodeName)) {
        const QString byId = isSource
            ? pa.findSourceNameByObjectId(nodeName)
            : pa.findSinkNameByObjectId(nodeName);
        if (byId.isEmpty() || !isValidPulseSinkName(byId))
            return false;
        targetName = byId;
    }

    return isSource ? pa.setDefaultSource(targetName) : pa.setDefaultSink(targetName);
#else
    Q_UNUSED(isSource);
    return false;
#endif
}

QVariantList SystemInfo::parseEvdevLayouts(const QString &path)
{
    auto fallbackLayouts = []() -> QVariantList {
        return {
            QVariantMap{{QStringLiteral("code"), QStringLiteral("us")},
                        {QStringLiteral("name"), QStringLiteral("English (US)")}},
            QVariantMap{{QStringLiteral("code"), QStringLiteral("gb")},
                        {QStringLiteral("name"), QStringLiteral("English (UK)")}},
            QVariantMap{{QStringLiteral("code"), QStringLiteral("ara")},
                        {QStringLiteral("name"), QStringLiteral("Arabic")}},
            QVariantMap{{QStringLiteral("code"), QStringLiteral("de")},
                        {QStringLiteral("name"), QStringLiteral("German")}},
            QVariantMap{{QStringLiteral("code"), QStringLiteral("es")},
                        {QStringLiteral("name"), QStringLiteral("Spanish")}},
            QVariantMap{{QStringLiteral("code"), QStringLiteral("fr")},
                        {QStringLiteral("name"), QStringLiteral("French")}},
            QVariantMap{{QStringLiteral("code"), QStringLiteral("ru")},
                        {QStringLiteral("name"), QStringLiteral("Russian")}},
            QVariantMap{{QStringLiteral("code"), QStringLiteral("jp")},
                        {QStringLiteral("name"), QStringLiteral("Japanese")}},
        };
    };

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return fallbackLayouts();

    QVariantList layouts;
    bool inLayoutSection = false;
    while (!file.atEnd()) {
        QString line = QString::fromUtf8(file.readLine());
        while (line.endsWith(QLatin1Char('\n')) || line.endsWith(QLatin1Char('\r')))
            line.chop(1);

        if (line == QLatin1String("! layout")
            || line.startsWith(QLatin1String("! layout "))
            || line.startsWith(QLatin1String("! layout\t"))) {
            inLayoutSection = true;
            continue;
        }
        if (line.startsWith(QLatin1String("! "))) {
            inLayoutSection = false;
            continue;
        }
        if (!inLayoutSection)
            continue;

        const QString trimmed = line.trimmed();
        if (trimmed.isEmpty())
            continue;

        qsizetype ws = -1;
        for (qsizetype i = 0; i < trimmed.size(); ++i) {
            if (trimmed.at(i).isSpace()) {
                ws = i;
                break;
            }
        }
        if (ws <= 0)
            continue;

        const QString code = trimmed.left(ws);
        const QString name = trimmed.mid(ws).trimmed();
        if (code.isEmpty() || name.isEmpty())
            continue;

        layouts.append(QVariantMap{
            {QStringLiteral("code"), code},
            {QStringLiteral("name"), name},
        });
    }

    return layouts.isEmpty() ? fallbackLayouts() : layouts;
}

QVariantList SystemInfo::xkbLayouts() const
{
    return parseEvdevLayouts(QStringLiteral("/usr/share/X11/xkb/rules/evdev.lst"));
}

void SystemInfo::refreshXkbLayouts()
{
    m_async.run(
        QStringLiteral("xkbLayouts"),
        []() { return parseEvdevLayouts(QStringLiteral("/usr/share/X11/xkb/rules/evdev.lst")); },
        [this](QVariantList layouts) { emit xkbLayoutsReady(layouts); });
}
