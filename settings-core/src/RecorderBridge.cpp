#include "RecorderBridge.h"
#include "DBusHelpers.h"
#include "DlopenHelpers.h"
#include "PosixHelpers.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QSet>
#include <QStandardPaths>
#include <QThread>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <linux/capability.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#ifdef LERP_HAVE_AVCODEC
#include <dlfcn.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/log.h>
}
#endif

namespace {

constexpr auto kNotificationsService = "org.freedesktop.Notifications";
constexpr auto kNotificationsPath = "/org/freedesktop/Notifications";
constexpr auto kNotificationsInterface = "org.freedesktop.Notifications";

constexpr int kHelpProbeTimeoutMs = 2000;
constexpr int kStaleStopWaitTotalMs = 600;
constexpr int kStaleStopPollStepMs = 50;
constexpr qint64 kMaxLogReadBytes = 64 * 1024;

uint32_t readLe32(const unsigned char *p)
{
    return static_cast<uint32_t>(p[0])
        | (static_cast<uint32_t>(p[1]) << 8)
        | (static_cast<uint32_t>(p[2]) << 16)
        | (static_cast<uint32_t>(p[3]) << 24);
}

QVariantMap makeEncoderResult(const QString &encoder,
                              const QString &vaapiDevice,
                              const QString &codecName)
{
    return QVariantMap{
        {QStringLiteral("encoder"), encoder},
        {QStringLiteral("vaapiDevice"), vaapiDevice},
        {QStringLiteral("codecName"), codecName},
    };
}

bool writePrivateFile(const QString &path, const QByteArray &data, bool append)
{
    if (path.isEmpty() || path.contains(QChar::Null))
        return false;

    const QByteArray native = QFile::encodeName(path);
    int flags = O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC;
    flags |= append ? O_APPEND : O_TRUNC;

    int fd = -1;
    do {
        fd = ::open(native.constData(), flags, 0600);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
        return false;

    const char *ptr = data.constData();
    qsizetype remaining = data.size();
    bool ok = true;
    while (remaining > 0) {
        ssize_t written = 0;
        do {
            written = ::write(fd, ptr, static_cast<size_t>(remaining));
        } while (written < 0 && errno == EINTR);
        if (written <= 0) {
            ok = false;
            break;
        }
        ptr += written;
        remaining -= static_cast<qsizetype>(written);
    }
    ::close(fd);
    return ok;
}

QString readProcComm(pid_t pid)
{
    if (pid <= 0)
        return {};
    const QString path = QStringLiteral("/proc/") + QString::number(static_cast<qint64>(pid))
        + QStringLiteral("/comm");
    auto raw = LerpPosix::readFileBoundedNoFollow(path, 128);
    if (!raw || raw->isEmpty())
        return {};
    while (!raw->isEmpty() && (raw->endsWith('\n') || raw->endsWith('\r')))
        raw->chop(1);
    return QString::fromUtf8(*raw);
}

bool signalIfRecorder(pid_t pid)
{
    if (!LerpPosix::procDirOwnedByEffectiveUid(pid)
        || !RecorderBridge::isRecorderComm(readProcComm(pid))) {
        return false;
    }
    return LerpPosix::sendSignalViaPidfd(pid, SIGINT, [pid]() {
        return RecorderBridge::isRecorderComm(readProcComm(pid));
    });
}

bool parsePositivePid(const char *str, pid_t *out)
{
    if (!str || str[0] == '\0' || !out)
        return false;
    qint64 value = 0;
    for (const char *p = str; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9')
            return false;
        const qint64 digit = static_cast<qint64>(*p - '0');
        if (value > (static_cast<qint64>(std::numeric_limits<pid_t>::max()) - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    if (value <= 0)
        return false;
    *out = static_cast<pid_t>(value);
    return true;
}

QList<pid_t> parsePidFile(const QString &pidFile)
{
    QList<pid_t> pids;
    const auto raw = LerpPosix::readFileBoundedNoFollow(pidFile, 4096);
    if (!raw || raw->isEmpty())
        return pids;

    const QList<QByteArray> lines = raw->split('\n');
    for (const QByteArray &line : lines) {
        const QByteArray trimmed = line.trimmed();
        if (trimmed.isEmpty())
            continue;
        pid_t pid = 0;
        if (parsePositivePid(trimmed.constData(), &pid) && pid > 1)
            pids.append(pid);
    }
    return pids;
}

QString resolveRuntimeDir()
{
    const QString xdg = qEnvironmentVariable("XDG_RUNTIME_DIR").trimmed();
    if (!xdg.isEmpty()
        && QDir::isAbsolutePath(xdg)
        && !LerpPosix::hasParentTraversalSegment(xdg)
        && !LerpDBus::hasControlChars(xdg)
        && !xdg.contains(QChar::Null)) {
        const QString cleaned = QDir::cleanPath(xdg);
        if (!QFileInfo::exists(cleaned))
            LerpPosix::ensureOwnedDir(cleaned, 0700);
        return cleaned;
    }

    QString cacheHome = LerpPosix::xdgDir("XDG_CACHE_HOME", QStringLiteral(".cache"));
    if (LerpPosix::hasParentTraversalSegment(cacheHome)
        || LerpDBus::hasControlChars(cacheHome)) {
        cacheHome = QDir::cleanPath(QDir::homePath() + QStringLiteral("/.cache"));
    }
    const QString fallback = QDir::cleanPath(cacheHome + QStringLiteral("/lerp/runtime"));
    LerpPosix::ensureOwnedDir(fallback, 0700);
    return fallback;
}

bool ensureWritableParentDir(const QString &parentDir, QString *errorOut)
{
    if (parentDir.isEmpty()
        || !QDir::isAbsolutePath(parentDir)
        || LerpPosix::hasParentTraversalSegment(parentDir)
        || LerpDBus::hasControlChars(parentDir)
        || parentDir.contains(QChar::Null)) {
        if (errorOut)
            *errorOut = QStringLiteral("Invalid recording folder: ") + parentDir;
        return false;
    }

    const QString cleaned = QDir::cleanPath(parentDir);
    if (!QFileInfo::exists(cleaned)) {
        const QStringList parts = cleaned.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        QString current;
        for (const QString &part : parts) {
            current += QLatin1Char('/') + part;
            const QByteArray native = QFile::encodeName(current);
            struct stat st{};
            if (::stat(native.constData(), &st) == 0) {
                if (!S_ISDIR(st.st_mode)) {
                    if (errorOut)
                        *errorOut = QStringLiteral("Cannot create recording folder: ") + cleaned;
                    return false;
                }
                continue;
            }
            if (::mkdir(native.constData(), 0755) != 0) {
                if (errno != EEXIST) {
                    if (errorOut)
                        *errorOut = QStringLiteral("Cannot create recording folder: ") + cleaned;
                    return false;
                }
            } else {
                ::chmod(native.constData(), 0755);
            }
        }
    }

    const QFileInfo fi(cleaned);
    const QByteArray native = QFile::encodeName(cleaned);
    if (!fi.isDir() || ::access(native.constData(), W_OK | X_OK) != 0) {
        if (errorOut)
            *errorOut = QStringLiteral("Cannot write to recording folder: ") + cleaned;
        return false;
    }
    return true;
}

bool isValidOutputName(const QString &out)
{
    if (out.isEmpty()
        || LerpDBus::hasControlChars(out)
        || out.contains(QChar::Null)
        || out.contains(QLatin1Char('/'))
        || out == QLatin1String(".")
        || out == QLatin1String("..")) {
        return false;
    }
    return true;
}

QString runHelpProbe(const QString &binaryPath)
{
    if (binaryPath.isEmpty())
        return {};
    QProcess proc;
    proc.setProcessChannelMode(QProcess::MergedChannels);
    proc.setStandardInputFile(QProcess::nullDevice());
    proc.start(binaryPath, {QStringLiteral("--help")});
    if (!proc.waitForStarted(kHelpProbeTimeoutMs))
        return {};
    if (!proc.waitForFinished(kHelpProbeTimeoutMs)) {
        proc.kill();
        proc.waitForFinished(500);
        return {};
    }
    return QString::fromUtf8(proc.readAll());
}

#ifdef LERP_HAVE_AVCODEC
struct AvCodecApi
{
    decltype(&::avcodec_find_encoder_by_name) findEncoderByName = nullptr;
    decltype(&::avcodec_alloc_context3) allocContext3 = nullptr;
    decltype(&::avcodec_open2) open2 = nullptr;
    decltype(&::avcodec_free_context) freeContext = nullptr;
    decltype(&::av_hwdevice_ctx_create) hwdeviceCtxCreate = nullptr;
    decltype(&::av_buffer_unref) bufferUnref = nullptr;
    decltype(&::av_log_get_level) logGetLevel = nullptr;
    decltype(&::av_log_set_level) logSetLevel = nullptr;
    bool loaded = false;

    static const AvCodecApi &instance()
    {
        static const AvCodecApi api;
        return api;
    }

private:
    AvCodecApi()
    {
        // Lazy process-lifetime dlopen avoids hard-linking to a specific FFmpeg SONAME.
        void *codecHandle = LerpDlopen::openFirst({
            "libavcodec.so.63", "libavcodec.so.62", "libavcodec.so.61",
            "libavcodec.so.60", "libavcodec.so.59", "libavcodec.so",
        });
        if (!codecHandle)
            return;

        void *utilHandle = LerpDlopen::openFirst({
            "libavutil.so.61", "libavutil.so.60", "libavutil.so.59",
            "libavutil.so.58", "libavutil.so.57", "libavutil.so",
        });
        if (!utilHandle) {
            ::dlclose(codecHandle);
            return;
        }

        const bool ok = LerpDlopen::resolveSym(codecHandle, "avcodec_find_encoder_by_name", findEncoderByName)
            && LerpDlopen::resolveSym(codecHandle, "avcodec_alloc_context3", allocContext3)
            && LerpDlopen::resolveSym(codecHandle, "avcodec_open2", open2)
            && LerpDlopen::resolveSym(codecHandle, "avcodec_free_context", freeContext)
            && LerpDlopen::resolveSym(utilHandle, "av_hwdevice_ctx_create", hwdeviceCtxCreate)
            && LerpDlopen::resolveSym(utilHandle, "av_buffer_unref", bufferUnref)
            && LerpDlopen::resolveSym(utilHandle, "av_log_set_level", logSetLevel);

        LerpDlopen::resolveSym(utilHandle, "av_log_get_level", logGetLevel);

        if (!ok) {
            findEncoderByName = nullptr;
            allocContext3 = nullptr;
            open2 = nullptr;
            freeContext = nullptr;
            hwdeviceCtxCreate = nullptr;
            bufferUnref = nullptr;
            logGetLevel = nullptr;
            logSetLevel = nullptr;
            ::dlclose(utilHandle);
            ::dlclose(codecHandle);
            return;
        }

        loaded = true;
    }
};

QStringList listVaapiRenderNodes()
{
    QStringList nodes;
    DIR *dir = ::opendir("/dev/dri");
    if (!dir)
        return nodes;

    while (const struct dirent *ent = ::readdir(dir)) {
        if (std::strncmp(ent->d_name, "renderD", 7) != 0)
            continue;
        const QString devPath = QStringLiteral("/dev/dri/") + QString::fromLocal8Bit(ent->d_name);
        const QByteArray native = QFile::encodeName(devPath);
        if (::access(native.constData(), R_OK) == 0)
            nodes.append(devPath);
    }
    ::closedir(dir);
    std::sort(nodes.begin(), nodes.end());
    return nodes;
}

QVariantMap probeEncoderInProcess(bool forceSoftware)
{
    const AvCodecApi &av = AvCodecApi::instance();
    if (!av.loaded)
        return makeEncoderResult(QStringLiteral("sw"), QString(), QStringLiteral("libx264"));

    struct AvLogSilenceGuard
    {
        const AvCodecApi &api;
        int prevLevel;
        explicit AvLogSilenceGuard(const AvCodecApi &avApi)
            : api(avApi)
            , prevLevel(api.logGetLevel ? api.logGetLevel() : AV_LOG_INFO)
        {
            api.logSetLevel(AV_LOG_QUIET);
        }
        ~AvLogSilenceGuard()
        {
            api.logSetLevel(prevLevel);
        }
    } silenceGuard(av);

    if (!forceSoftware) {
        const AVCodec *nvenc = av.findEncoderByName("h264_nvenc");
        if (nvenc != nullptr && ::access("/dev/nvidia0", F_OK) == 0) {
            AVCodecContext *ctx = av.allocContext3(nvenc);
            if (ctx != nullptr) {
                ctx->width = 256;
                ctx->height = 256;
                ctx->pix_fmt = AV_PIX_FMT_YUV420P;
                ctx->time_base = AVRational{1, 60};
                const int ret = av.open2(ctx, nvenc, nullptr);
                av.freeContext(&ctx);
                if (ret >= 0) {
                    return makeEncoderResult(QStringLiteral("nvenc"),
                                             QString(),
                                             QStringLiteral("h264_nvenc"));
                }
            }
        }

        const AVCodec *vaapi = av.findEncoderByName("h264_vaapi");
        if (vaapi != nullptr) {
            const QStringList renderNodes = listVaapiRenderNodes();
            for (const QString &dev : renderNodes) {
                const QByteArray devNative = QFile::encodeName(dev);
                AVBufferRef *hwCtx = nullptr;
                const int ret = av.hwdeviceCtxCreate(&hwCtx,
                                                     AV_HWDEVICE_TYPE_VAAPI,
                                                     devNative.constData(),
                                                     nullptr,
                                                     0);
                if (ret >= 0 && hwCtx != nullptr) {
                    av.bufferUnref(&hwCtx);
                    return makeEncoderResult(QStringLiteral("vaapi"),
                                             dev,
                                             QStringLiteral("h264_vaapi"));
                }
                if (hwCtx != nullptr)
                    av.bufferUnref(&hwCtx);
            }
        }
    }

    if (av.findEncoderByName("libx264") != nullptr)
        return makeEncoderResult(QStringLiteral("sw"), QString(), QStringLiteral("libx264"));
    if (av.findEncoderByName("libopenh264") != nullptr)
        return makeEncoderResult(QStringLiteral("openh264"), QString(), QStringLiteral("libopenh264"));
    if (av.findEncoderByName("libvpx-vp9") != nullptr)
        return makeEncoderResult(QStringLiteral("vp9"), QString(), QStringLiteral("libvpx-vp9"));
    if (av.findEncoderByName("mpeg4") != nullptr)
        return makeEncoderResult(QStringLiteral("mpeg4"), QString(), QStringLiteral("mpeg4"));

    return makeEncoderResult(QStringLiteral("sw"), QString(), QStringLiteral("libx264"));
}
#endif

} // namespace

RecorderBridge::RecorderBridge(QObject *parent)
    : QObject(parent)
{
}

RecorderBridge::~RecorderBridge()
{
    bool hadActive = false;
    for (const TrackedProcess &entry : std::as_const(m_processes)) {
        QProcess *proc = entry.process;
        if (!proc)
            continue;
        proc->disconnect(this);
        if (proc->state() != QProcess::NotRunning) {
            hadActive = true;
            const qint64 rawPid = proc->processId();
            if (rawPid > 1 && rawPid <= static_cast<qint64>(std::numeric_limits<pid_t>::max()))
                LerpPosix::sendSignalViaPidfd(static_cast<pid_t>(rawPid), SIGINT);
            if (!proc->waitForFinished(1500)) {
                proc->terminate();
                if (!proc->waitForFinished(500)) {
                    proc->kill();
                    proc->waitForFinished(500);
                }
            }
        }
    }
    m_processes.clear();
    if (hadActive && !m_pidFile.isEmpty())
        QFile::remove(m_pidFile);
}

bool RecorderBridge::running() const
{
    return m_running;
}

bool RecorderBridge::parseVfsCapHasSysAdmin(const QByteArray &raw)
{
    if (raw.size() < static_cast<qsizetype>(XATTR_CAPS_SZ_2))
        return false;

    const auto *bytes = reinterpret_cast<const unsigned char *>(raw.constData());
    const uint32_t magicEtc = readLe32(bytes);
    const uint32_t revision = magicEtc & static_cast<uint32_t>(VFS_CAP_REVISION_MASK);

    if (revision == static_cast<uint32_t>(VFS_CAP_REVISION_2)) {
        if (raw.size() < static_cast<qsizetype>(XATTR_CAPS_SZ_2))
            return false;
    } else if (revision == static_cast<uint32_t>(VFS_CAP_REVISION_3)) {
        if (raw.size() < static_cast<qsizetype>(XATTR_CAPS_SZ_3))
            return false;
    } else {
        return false;
    }

    const uint32_t permitted0 = readLe32(bytes + 4);
    constexpr uint32_t kCapSysAdminMask = 1U << static_cast<unsigned int>(CAP_SYS_ADMIN);
    return (permitted0 & kCapSysAdminMask) != 0U;
}

bool RecorderBridge::isValidTargetPath(const QString &targetPath)
{
    if (targetPath.isEmpty()
        || !QDir::isAbsolutePath(targetPath)
        || LerpPosix::hasParentTraversalSegment(targetPath)
        || LerpDBus::hasControlChars(targetPath)
        || targetPath.contains(QChar::Null)) {
        return false;
    }
    const QString cleaned = QDir::cleanPath(targetPath);
    if (cleaned.isEmpty() || cleaned == QLatin1String("/"))
        return false;
    return true;
}

bool RecorderBridge::isRecorderComm(const QString &comm)
{
    return comm == QLatin1String("wf-recorder")
        || comm.startsWith(QLatin1String("gpu-screen-reco"));
}

pid_t RecorderBridge::parseProcStatPpid(const QByteArray &statContent)
{
    // /proc/<pid>/stat format: "pid (comm) state ppid ..."; use lastIndexOf(')')
    // because comm itself may contain spaces or parentheses.
    const qsizetype closeParen = statContent.lastIndexOf(')');
    if (closeParen < 0 || closeParen + 2 >= statContent.size())
        return -1;

    qsizetype pos = closeParen + 1;
    const qsizetype len = statContent.size();
    auto isSpace = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r';
    };

    while (pos < len && isSpace(statContent.at(pos)))
        ++pos;
    if (pos >= len)
        return -1;
    while (pos < len && !isSpace(statContent.at(pos)))
        ++pos;
    while (pos < len && isSpace(statContent.at(pos)))
        ++pos;
    if (pos >= len)
        return -1;

    const qsizetype start = pos;
    while (pos < len && !isSpace(statContent.at(pos)))
        ++pos;

    const QByteArray ppidToken = statContent.mid(start, pos - start);
    pid_t ppid = 0;
    if (!parsePositivePid(ppidToken.constData(), &ppid))
        return -1;
    return ppid;
}

bool RecorderBridge::hasCapSysAdmin(const QString &binaryPath) const
{
    if (binaryPath.isEmpty()
        || LerpDBus::hasControlChars(binaryPath)
        || binaryPath.contains(QChar::Null)) {
        return false;
    }

    const QByteArray native = QFile::encodeName(binaryPath);
    unsigned char buf[64] = {};
    const ssize_t n = ::getxattr(native.constData(), "security.capability", buf, sizeof(buf));
    if (n <= 0)
        return false;

    const QByteArray raw(reinterpret_cast<const char *>(buf), static_cast<qsizetype>(n));
    return parseVfsCapHasSysAdmin(raw);
}

QVariantMap RecorderBridge::probeBestEncoder(bool forceSoftware)
{
    const bool swOnly = forceSoftware
        || (qEnvironmentVariable("LERP_RECORDER_SW") == QLatin1String("1"));

    if (swOnly && m_hasCachedSwProbe)
        return m_cachedSwProbe;
    if (!swOnly && m_hasCachedHwProbe)
        return m_cachedHwProbe;

#ifdef LERP_HAVE_AVCODEC
    const QVariantMap result = probeEncoderInProcess(swOnly);
#else
    const QVariantMap result = makeEncoderResult(
        QStringLiteral("sw"), QString(), QStringLiteral("libx264"));
#endif

    if (swOnly) {
        m_cachedSwProbe = result;
        m_hasCachedSwProbe = true;
    } else {
        m_cachedHwProbe = result;
        m_hasCachedHwProbe = true;
    }
    return result;
}

int RecorderBridge::cleanupOrphans()
{
    DIR *procDir = ::opendir("/proc");
    if (!procDir)
        return 0;

    const pid_t selfPid = ::getpid();
    int signaled = 0;

    while (const struct dirent *ent = ::readdir(procDir)) {
        pid_t pid = 0;
        if (!parsePositivePid(ent->d_name, &pid))
            continue;
        if (pid <= 1 || pid == selfPid)
            continue;
        if (!LerpPosix::procDirOwnedByEffectiveUid(pid))
            continue;

        const QString comm = readProcComm(pid);
        if (!isRecorderComm(comm))
            continue;

        const QString statPath = QStringLiteral("/proc/")
            + QString::number(static_cast<qint64>(pid)) + QStringLiteral("/stat");
        const auto statRaw = LerpPosix::readFileBoundedNoFollow(statPath, 4096);
        if (!statRaw || statRaw->isEmpty())
            continue;

        const pid_t ppid = parseProcStatPpid(*statRaw);
        if (ppid <= 0)
            continue;

        bool isOrphan = (ppid == 1);
        if (!isOrphan) {
            const QString parentComm = readProcComm(ppid);
            isOrphan = (parentComm == QLatin1String("systemd")
                        || parentComm == QLatin1String("init"));
        }
        if (!isOrphan)
            continue;

        if (LerpPosix::sendSignalViaPidfd(pid, SIGINT, [pid]() {
                return RecorderBridge::isRecorderComm(readProcComm(pid));
            })) {
            ++signaled;
        }
    }

    ::closedir(procDir);
    return signaled;
}

bool RecorderBridge::stopRecording()
{
    QSet<pid_t> attempted;
    bool sent = false;

    for (const TrackedProcess &entry : std::as_const(m_processes)) {
        if (!entry.process || entry.process->state() == QProcess::NotRunning)
            continue;
        const qint64 rawPid = entry.process->processId();
        if (rawPid <= 1 || rawPid > static_cast<qint64>(std::numeric_limits<pid_t>::max()))
            continue;
        const pid_t pid = static_cast<pid_t>(rawPid);
        attempted.insert(pid);
        if (LerpPosix::sendSignalViaPidfd(pid, SIGINT))
            sent = true;
    }

    const QString pidFile = m_pidFile.isEmpty()
        ? (resolveRuntimeDir() + QStringLiteral("/lerp-recorder.pid"))
        : m_pidFile;
    for (const pid_t pid : parsePidFile(pidFile)) {
        if (attempted.contains(pid))
            continue;
        attempted.insert(pid);
        if (signalIfRecorder(pid))
            sent = true;
    }

    if (!sent) {
        DIR *procDir = ::opendir("/proc");
        if (procDir) {
            const pid_t selfPid = ::getpid();
            while (const struct dirent *ent = ::readdir(procDir)) {
                pid_t pid = 0;
                if (!parsePositivePid(ent->d_name, &pid))
                    continue;
                if (pid <= 1 || pid == selfPid || attempted.contains(pid))
                    continue;
                if (signalIfRecorder(pid))
                    sent = true;
            }
            ::closedir(procDir);
        }
    }

    return sent;
}

void RecorderBridge::sendNotification(const QString &title, const QString &body) const
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;

    QDBusMessage msg = QDBusMessage::createMethodCall(
        QString::fromLatin1(kNotificationsService),
        QString::fromLatin1(kNotificationsPath),
        QString::fromLatin1(kNotificationsInterface),
        QStringLiteral("Notify"));
    msg << QStringLiteral("Lerp")
        << static_cast<quint32>(0U)
        << QString()
        << title
        << body
        << QStringList()
        << QVariantMap()
        << static_cast<qint32>(-1);
    bus.asyncCall(msg);
}

void RecorderBridge::ensureGsrFlags(const QString &gsrBin)
{
    if (m_gsrFlags.probed && m_gsrFlags.binaryPath == gsrBin)
        return;
    const QString help = runHelpProbe(gsrBin);
    m_gsrFlags.binaryPath = gsrBin;
    m_gsrFlags.hasFallbackCpuEncoding = help.contains(QLatin1String("-fallback-cpu-encoding"));
    m_gsrFlags.probed = true;
}

void RecorderBridge::ensureWfFlags(const QString &wfBin)
{
    if (m_wfFlags.probed && m_wfFlags.binaryPath == wfBin)
        return;
    const QString help = runHelpProbe(wfBin);
    m_wfFlags.binaryPath = wfBin;
    m_wfFlags.hasFramerate = help.contains(QLatin1String("--framerate"));
    m_wfFlags.hasAudio = help.contains(QLatin1String("--audio"));
    m_wfFlags.probed = true;
}

void RecorderBridge::stopStalePidfileProcesses(const QString &pidFile) const
{
    QList<pid_t> signaled;
    for (const pid_t pid : parsePidFile(pidFile)) {
        if (signalIfRecorder(pid))
            signaled.append(pid);
    }

    if (!signaled.isEmpty()) {
        int waitedMs = 0;
        while (waitedMs < kStaleStopWaitTotalMs) {
            bool anyAlive = false;
            for (const pid_t pid : std::as_const(signaled)) {
                if (LerpPosix::procDirOwnedByEffectiveUid(pid)
                    && isRecorderComm(readProcComm(pid))) {
                    anyAlive = true;
                    break;
                }
            }
            if (!anyAlive)
                break;
            QThread::msleep(kStaleStopPollStepMs);
            waitedMs += kStaleStopPollStepMs;
        }
    }

    if (QFileInfo::exists(pidFile))
        writePrivateFile(pidFile, QByteArray(), false);
}

bool RecorderBridge::startRecording(const QString &targetPath,
                                    const QStringList &outputs,
                                    bool audio,
                                    bool allOutputs)
{
    if (m_running)
        return false;

    if (!isValidTargetPath(targetPath))
        return false;

    const QString cleanedTarget = QDir::cleanPath(targetPath);
    if (QFileInfo(cleanedTarget).isDir())
        return false;

    const QString runtimeDir = resolveRuntimeDir();
    const QString pidFile = runtimeDir + QStringLiteral("/lerp-recorder.pid");
    const QString logFile = runtimeDir + QStringLiteral("/lerp-recorder.log");

    writePrivateFile(logFile, QByteArray(), false);

    auto failStart = [&](const QString &err) {
        writePrivateFile(logFile, (err + QLatin1Char('\n')).toUtf8(), true);
        sendNotification(QStringLiteral("Screen Recording Failed"), err);
        emit recordingFinished(false, err);
        return false;
    };

    const QString parentDir = QFileInfo(cleanedTarget).path();
    QString folderError;
    if (!ensureWritableParentDir(parentDir, &folderError))
        return failStart(folderError);

    stopStalePidfileProcesses(pidFile);

    QStringList validOutputs;
    for (const QString &rawOut : outputs) {
        const QString trimmed = rawOut.trimmed();
        if (trimmed.isEmpty())
            continue;
        if (!isValidOutputName(trimmed))
            return failStart(QStringLiteral("Invalid display output name"));
        validOutputs.append(trimmed);
    }

    if (allOutputs && validOutputs.isEmpty())
        return failStart(QStringLiteral("No display is available to record"));

    const QString gsrBin = QStandardPaths::findExecutable(QStringLiteral("gpu-screen-recorder"));
    const QString wfBin = QStandardPaths::findExecutable(QStringLiteral("wf-recorder"));

    auto gsrReady = [this, &gsrBin]() -> bool {
        if (gsrBin.isEmpty())
            return false;
        QString kms = QStandardPaths::findExecutable(QStringLiteral("gsr-kms-server"));
        if (kms.isEmpty())
            kms = QStringLiteral("/usr/bin/gsr-kms-server");
        return QFileInfo::exists(kms) && hasCapSysAdmin(kms);
    };

    enum class Backend { None, Gsr, Wf };
    Backend backend = Backend::None;
    const QString envOverride = qEnvironmentVariable("LERP_RECORDER").trimmed();
    if (envOverride == QLatin1String("wf-recorder")) {
        if (!wfBin.isEmpty())
            backend = Backend::Wf;
    } else if (envOverride == QLatin1String("gpu-screen-recorder")) {
        if (!gsrBin.isEmpty())
            backend = Backend::Gsr;
    } else {
        if (gsrReady())
            backend = Backend::Gsr;
        else if (!wfBin.isEmpty())
            backend = Backend::Wf;
        else if (!gsrBin.isEmpty())
            backend = Backend::Gsr;
    }

    if (backend == Backend::None) {
        return failStart(QStringLiteral(
            "wf-recorder is not installed (install gpu-screen-recorder or wf-recorder)"));
    }

    struct LaunchSpec
    {
        QString program;
        QStringList args;
        QString outputFile;
    };
    QList<LaunchSpec> specs;

    if (backend == Backend::Gsr) {
        ensureGsrFlags(gsrBin);
        auto makeGsrSpec = [this, &gsrBin](const QString &monitor,
                                           const QString &file,
                                           bool withAudio) -> LaunchSpec {
            QStringList args = {
                QStringLiteral("-w"), monitor,
                QStringLiteral("-f"), QStringLiteral("60"),
                QStringLiteral("-q"), QStringLiteral("very_high"),
                QStringLiteral("-o"), file,
            };
            if (m_gsrFlags.hasFallbackCpuEncoding) {
                args.append(QStringLiteral("-fallback-cpu-encoding"));
                args.append(QStringLiteral("yes"));
            }
            if (withAudio) {
                args.append(QStringLiteral("-a"));
                args.append(QStringLiteral("default_output"));
            }
            return LaunchSpec{gsrBin, args, file};
        };

        if (allOutputs) {
            for (qsizetype i = 0; i < validOutputs.size(); ++i) {
                const QString &out = validOutputs.at(i);
                const QString file = cleanedTarget + QLatin1Char('-') + out
                    + QStringLiteral(".mp4");
                specs.append(makeGsrSpec(out, file, audio && (i == 0)));
            }
        } else {
            const QString mon = validOutputs.isEmpty()
                ? QStringLiteral("screen")
                : validOutputs.first();
            specs.append(makeGsrSpec(mon, cleanedTarget, audio));
        }
    } else {
        ensureWfFlags(wfBin);
        const bool forceSw = (qEnvironmentVariable("LERP_RECORDER_SW") == QLatin1String("1"));
        const QVariantMap encInfo = probeBestEncoder(forceSw);
        const QString enc = encInfo.value(QStringLiteral("encoder")).toString();
        const QString vaapiDev = encInfo.value(QStringLiteral("vaapiDevice")).toString();

        auto makeWfSpec = [this, &wfBin, &enc, &vaapiDev](const QString &file,
                                                          const QString &out,
                                                          bool withAudio) -> LaunchSpec {
            QStringList args = {QStringLiteral("-f"), file};
            if (enc == QLatin1String("nvenc")) {
                args << QStringLiteral("-c") << QStringLiteral("h264_nvenc")
                     << QStringLiteral("-p") << QStringLiteral("preset=p4")
                     << QStringLiteral("-p") << QStringLiteral("rc=vbr")
                     << QStringLiteral("-p") << QStringLiteral("cq=20")
                     << QStringLiteral("-x") << QStringLiteral("yuv420p");
            } else if (enc == QLatin1String("vaapi") && !vaapiDev.isEmpty()) {
                args << QStringLiteral("-c") << QStringLiteral("h264_vaapi")
                     << QStringLiteral("-d") << vaapiDev
                     << QStringLiteral("-p") << QStringLiteral("qp=20");
            } else if (enc == QLatin1String("openh264")) {
                args << QStringLiteral("-c") << QStringLiteral("libopenh264")
                     << QStringLiteral("-p") << QStringLiteral("b=8M")
                     << QStringLiteral("-x") << QStringLiteral("yuv420p");
            } else if (enc == QLatin1String("vp9")) {
                args << QStringLiteral("-c") << QStringLiteral("libvpx-vp9")
                     << QStringLiteral("-p") << QStringLiteral("deadline=realtime")
                     << QStringLiteral("-p") << QStringLiteral("cpu-used=8")
                     << QStringLiteral("-x") << QStringLiteral("yuv420p");
            } else if (enc == QLatin1String("mpeg4")) {
                args << QStringLiteral("-c") << QStringLiteral("mpeg4")
                     << QStringLiteral("-p") << QStringLiteral("b=8M")
                     << QStringLiteral("-x") << QStringLiteral("yuv420p");
            } else {
                args << QStringLiteral("-p") << QStringLiteral("preset=veryfast")
                     << QStringLiteral("-p") << QStringLiteral("crf=20");
            }

            if (!out.isEmpty())
                args << QStringLiteral("-o") << out;
            if (m_wfFlags.hasFramerate)
                args << QStringLiteral("-r") << QStringLiteral("60");
            if (withAudio && m_wfFlags.hasAudio)
                args << QStringLiteral("--audio");

            return LaunchSpec{wfBin, args, file};
        };

        if (allOutputs) {
            for (qsizetype i = 0; i < validOutputs.size(); ++i) {
                const QString &out = validOutputs.at(i);
                const QString file = cleanedTarget + QLatin1Char('-') + out
                    + QStringLiteral(".mp4");
                specs.append(makeWfSpec(file, out, audio && (i == 0)));
            }
        } else {
            const QString firstOut = validOutputs.isEmpty() ? QString() : validOutputs.first();
            specs.append(makeWfSpec(cleanedTarget, firstOut, audio));
        }
    }

    ++m_sessionId;
    const quint64 sessionId = m_sessionId;
    m_processes.clear();
    m_expectedFiles.clear();
    m_targetPath = cleanedTarget;
    m_pidFile = pidFile;
    m_logFile = logFile;
    m_allOutputs = allOutputs;
    m_pendingProcesses = 0;
    m_hadLaunchError = false;
    m_launching = true;

    QByteArray pidFileContent;
    int startedCount = 0;

    for (const LaunchSpec &spec : specs) {
        m_expectedFiles.append(spec.outputFile);

        auto *proc = new QProcess(this);
        proc->setStandardInputFile(QProcess::nullDevice());
        proc->setProcessChannelMode(QProcess::MergedChannels);
        proc->setStandardOutputFile(m_logFile, QIODevice::Append);
        // Deliver SIGINT if the shell exits so the recorder finalizes the output container.
        proc->setChildProcessModifier([]() {
            ::prctl(PR_SET_PDEATHSIG, SIGINT);
        });

        TrackedProcess tracked;
        tracked.process = proc;
        tracked.outputFile = spec.outputFile;
        m_processes.append(tracked);
        ++m_pendingProcesses;

        connect(proc, &QProcess::finished, this,
                [this, sessionId, proc](int, QProcess::ExitStatus) {
                    onTrackedProcessDone(sessionId, proc, false);
                });
        connect(proc, &QProcess::errorOccurred, this,
                [this, sessionId, proc](QProcess::ProcessError err) {
                    if (err == QProcess::FailedToStart)
                        onTrackedProcessDone(sessionId, proc, true);
                });

        proc->start(spec.program, spec.args);
        if (proc->state() != QProcess::NotRunning && proc->processId() > 0) {
            ++startedCount;
            pidFileContent.append(QByteArray::number(proc->processId()));
            pidFileContent.append('\n');
        } else {
            m_hadLaunchError = true;
            onTrackedProcessDone(sessionId, proc, true);
        }
    }

    m_launching = false;

    if (startedCount == 0) {
        for (const TrackedProcess &entry : std::as_const(m_processes)) {
            if (entry.process) {
                entry.process->disconnect(this);
                entry.process->deleteLater();
            }
        }
        m_processes.clear();
        m_pendingProcesses = 0;
        QFile::remove(m_pidFile);

        const QString err = readFailureBody();
        sendNotification(QStringLiteral("Screen Recording Failed"), err);
        emit recordingFinished(false, err);
        return false;
    }

    writePrivateFile(m_pidFile, pidFileContent, false);
    setRunning(true);

    if (m_pendingProcesses == 0) {
        QMetaObject::invokeMethod(this, &RecorderBridge::finalizeSession, Qt::QueuedConnection);
    }

    return true;
}

void RecorderBridge::onTrackedProcessDone(quint64 sessionId, QProcess *proc, bool failedToStart)
{
    if (sessionId != m_sessionId || !proc)
        return;

    for (TrackedProcess &entry : m_processes) {
        if (entry.process != proc)
            continue;
        if (entry.done)
            return;
        entry.done = true;
        entry.failedToStart = failedToStart;
        if (failedToStart)
            m_hadLaunchError = true;
        if (m_pendingProcesses > 0)
            --m_pendingProcesses;
        break;
    }

    if (!m_launching && m_pendingProcesses == 0)
        finalizeSession();
}

void RecorderBridge::finalizeSession()
{
    if (!m_running && m_processes.isEmpty())
        return;

    if (!m_pidFile.isEmpty())
        QFile::remove(m_pidFile);

    for (const TrackedProcess &entry : std::as_const(m_processes)) {
        if (entry.process) {
            entry.process->disconnect(this);
            entry.process->deleteLater();
        }
    }
    m_processes.clear();
    m_pendingProcesses = 0;
    setRunning(false);

    bool ok = false;
    QString message;

    if (m_allOutputs) {
        QStringList savedFiles;
        for (const QString &file : std::as_const(m_expectedFiles)) {
            const QFileInfo fi(file);
            if (fi.exists() && fi.isFile() && fi.size() > 0) {
                sendNotification(QStringLiteral("Screen Recording Saved"), file);
                savedFiles.append(file);
            }
        }

        if (savedFiles.size() == m_expectedFiles.size()
            && !m_expectedFiles.isEmpty()
            && !m_hadLaunchError) {
            ok = true;
            message = savedFiles.join(QStringLiteral(", "));
        } else {
            if (savedFiles.size() < m_expectedFiles.size()) {
                writePrivateFile(
                    m_logFile,
                    QByteArray("One or more displays did not produce a recording\n"),
                    true);
            }
            const QString body = readFailureBody();
            sendNotification(QStringLiteral("Screen Recording Failed"), body);
            ok = false;
            message = body;
        }
    } else {
        const QFileInfo fi(m_targetPath);
        if (fi.exists() && fi.isFile() && fi.size() > 0 && !m_hadLaunchError) {
            sendNotification(QStringLiteral("Screen Recording Saved"), m_targetPath);
            ok = true;
            message = m_targetPath;
        } else {
            const QString body = readFailureBody();
            sendNotification(QStringLiteral("Screen Recording Failed"), body);
            ok = false;
            message = body;
        }
    }

    emit recordingFinished(ok, message);
}

QString RecorderBridge::readFailureBody() const
{
    const bool hasGsr = !QStandardPaths::findExecutable(QStringLiteral("gpu-screen-recorder")).isEmpty();
    const bool hasWf = !QStandardPaths::findExecutable(QStringLiteral("wf-recorder")).isEmpty();
    if (!hasGsr && !hasWf) {
        return QStringLiteral(
            "wf-recorder is not installed (install gpu-screen-recorder or wf-recorder)");
    }

    if (!m_logFile.isEmpty()) {
        QFile f(m_logFile);
        if (f.open(QIODevice::ReadOnly)) {
            const qint64 sz = f.size();
            if (sz > kMaxLogReadBytes)
                f.seek(sz - kMaxLogReadBytes);
            const QString content = QString::fromUtf8(f.read(kMaxLogReadBytes));
            const QStringList lines = content.split(QLatin1Char('\n'));
            QStringList nonEmpty;
            for (const QString &line : lines) {
                if (!line.trimmed().isEmpty())
                    nonEmpty.append(line.trimmed());
            }
            if (!nonEmpty.isEmpty()) {
                const qsizetype start = std::max<qsizetype>(0, nonEmpty.size() - 2);
                QStringList tail;
                for (qsizetype i = start; i < nonEmpty.size(); ++i)
                    tail.append(nonEmpty.at(i));
                return tail.join(QLatin1Char('\n'));
            }
        }
    }

    return QStringLiteral("The recorder exited before writing a file");
}

void RecorderBridge::setRunning(bool value)
{
    if (m_running == value)
        return;
    m_running = value;
    emit runningChanged();
}
