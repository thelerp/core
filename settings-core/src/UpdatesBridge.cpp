#include "UpdatesBridge.h"
#include "DBusHelpers.h"
#include "DlopenHelpers.h"
#include "PosixHelpers.h"
#include "SystemInfo.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QMetaObject>
#include <QProcess>
#include <QSet>
#include <QStandardPaths>
#include <QThread>

#include <atomic>
#include <dlfcn.h>
#include <future>
#include <glob.h>
#include <mutex>
#include <sys/utsname.h>
#include <utility>

#ifdef LERP_HAVE_ALPM
#include <alpm.h>
#endif

#ifdef LERP_HAVE_FLATPAK
#pragma push_macro("signals")
#pragma push_macro("slots")
#undef signals
#undef slots
#include <flatpak.h>
#pragma pop_macro("slots")
#pragma pop_macro("signals")
#endif

Q_LOGGING_CATEGORY(lcUpdatesBridge, "lerp.system.updates", QtInfoMsg)

struct UpdatesBridge::ShutdownGuard
{
    std::mutex mutex;
    bool alive = true;
    std::atomic<bool> cancelled{false};
#ifdef LERP_HAVE_FLATPAK
    QList<GCancellable *> activeCancellables;
#endif
};

namespace {

constexpr int kDBusTimeoutMs = 1500;
constexpr int kLerpTimeoutMs = 15000;
constexpr int kPkgTimeoutMs = 15000;
constexpr int kPacmanQueryTimeoutMs = 10000;
constexpr int kFlatpakFallbackTimeoutMs = 10000;
constexpr int kProcessPollSliceMs = 100;
constexpr int kMaxPkgItems = 40;
constexpr int kMaxFlatpakItems = 20;
constexpr int kMaxPacmanIncludeDepth = 4;

constexpr auto kSystemdPath = "/org/freedesktop/systemd1";
constexpr auto kSystemdManagerInterface = "org.freedesktop.systemd1.Manager";

constexpr const char *kAutoTimerCandidates[] = {
    "pacman-sync.timer",
    "pkgfile-update.timer",
    "pamac-cleancache.timer",
    "archlinux-keyring-wkd-sync.timer",
    "dnf5-automatic.timer",
    "dnf-makecache.timer",
    "apt-daily-upgrade.timer",
    "flatpak-update.timer",
    "unattended-upgrades.service",
};

QDBusConnection systemdBus()
{
    if (qEnvironmentVariable("LERP_SYSTEMD_BUS") == QLatin1String("session"))
        return QDBusConnection::sessionBus();
    return QDBusConnection::systemBus();
}

QString systemdService()
{
    const QString override = qEnvironmentVariable("LERP_SYSTEMD_SERVICE");
    return override.isEmpty() ? QStringLiteral("org.freedesktop.systemd1") : override;
}

bool isExecutableFile(const QString &path)
{
    if (path.isEmpty())
        return false;
    const QFileInfo fi(path);
    return fi.exists() && fi.isFile() && fi.isExecutable();
}

QString runProcessWithTimeout(const QString &program,
                              const QStringList &args,
                              int timeoutMs,
                              bool mergeStderr,
                              bool *timedOutOut,
                              std::atomic<bool> *cancelFlag = nullptr,
                              int *exitCodeOut = nullptr)
{
    if (timedOutOut)
        *timedOutOut = false;
    if (exitCodeOut)
        *exitCodeOut = -1;

    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed))
        return {};

    QProcess proc;
    proc.setProcessChannelMode(mergeStderr ? QProcess::MergedChannels : QProcess::SeparateChannels);
    proc.start(program, args, QIODevice::ReadOnly);
    if (!proc.waitForStarted(2000))
        return {};
    proc.closeWriteChannel();

    QElapsedTimer timer;
    timer.start();
    QByteArray output;

    while (proc.state() != QProcess::NotRunning) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            proc.terminate();
            if (!proc.waitForFinished(200)) {
                proc.kill();
                proc.waitForFinished(500);
            }
            return {};
        }

        const qint64 elapsed = timer.elapsed();
        if (elapsed >= timeoutMs) {
            if (timedOutOut)
                *timedOutOut = true;
            proc.terminate();
            if (!proc.waitForFinished(200)) {
                proc.kill();
                proc.waitForFinished(500);
            }
            output.append(proc.readAllStandardOutput());
            return QString::fromUtf8(output);
        }

        const int slice = static_cast<int>(
            std::min<qint64>(kProcessPollSliceMs, timeoutMs - elapsed));
        proc.waitForFinished(slice);
        output.append(proc.readAllStandardOutput());
    }

    output.append(proc.readAllStandardOutput());
    if (exitCodeOut) {
        *exitCodeOut = (proc.exitStatus() == QProcess::NormalExit)
            ? proc.exitCode()
            : -1;
    }
    return QString::fromUtf8(output);
}

QVariantMap makeItem(const QString &name, const QString &detail)
{
    return QVariantMap{
        {QStringLiteral("name"), name},
        {QStringLiteral("detail"), detail},
    };
}

QVariantMap makePkgResult(bool available, const QString &pkgMgr, int count, const QVariantList &items)
{
    return QVariantMap{
        {QStringLiteral("available"), available},
        {QStringLiteral("pkgMgr"), pkgMgr},
        {QStringLiteral("count"), count},
        {QStringLiteral("items"), items},
    };
}

QVariantMap makeFlatpakResult(bool available, int count, const QVariantList &items)
{
    return QVariantMap{
        {QStringLiteral("available"), available},
        {QStringLiteral("count"), count},
        {QStringLiteral("items"), items},
    };
}

QVariantMap queryOsAndKernel()
{
    auto rawOsRelease = LerpPosix::readFileBoundedNoFollow(QStringLiteral("/etc/os-release"), 262144);
    if (!rawOsRelease || rawOsRelease->isEmpty())
        rawOsRelease = LerpPosix::readFileBoundedNoFollow(QStringLiteral("/usr/lib/os-release"), 262144);
    const QString osReleaseText = rawOsRelease ? QString::fromUtf8(*rawOsRelease) : QString();

    const QHash<QString, QString> fields = SystemInfo::parseOsRelease(osReleaseText);
    QString os = fields.value(QStringLiteral("PRETTY_NAME")).trimmed();
    if (os.isEmpty())
        os = fields.value(QStringLiteral("NAME")).trimmed();
    if (os.isEmpty())
        os = QStringLiteral("Linux");

    QString kernel;
    struct utsname uts{};
    if (::uname(&uts) == 0)
        kernel = QString::fromLocal8Bit(uts.release);

    QVariantMap out;
    out.insert(QStringLiteral("os"), os);
    out.insert(QStringLiteral("kernel"), kernel);
    return out;
}

QVariantMap querySystemdAutoTimer()
{
    bool systemdOk = false;
    QString autoUnit;
    bool autoEnabled = false;

    const QDBusConnection bus = systemdBus();
    const QString service = systemdService();
    if (bus.isConnected()) {
        if (const auto stateVar = LerpDBus::getProperty(
                bus,
                service,
                QString::fromLatin1(kSystemdPath),
                QString::fromLatin1(kSystemdManagerInterface),
                QStringLiteral("SystemState"),
                kDBusTimeoutMs)) {
            const QString state = stateVar->toString();
            if (state == QLatin1String("running") || state == QLatin1String("degraded"))
                systemdOk = true;
        }

        if (systemdOk) {
            for (const char *candidate : kAutoTimerCandidates) {
                const QString unit = QString::fromLatin1(candidate);
                QDBusMessage unitMsg = QDBusMessage::createMethodCall(
                    service,
                    QString::fromLatin1(kSystemdPath),
                    QString::fromLatin1(kSystemdManagerInterface),
                    QStringLiteral("GetUnitFileState"));
                unitMsg << unit;

                const QDBusMessage unitReply = bus.call(unitMsg, QDBus::Block, kDBusTimeoutMs);
                if (unitReply.type() != QDBusMessage::ReplyMessage || unitReply.arguments().isEmpty())
                    continue;

                const QString fileState = unitReply.arguments().at(0).toString();
                if (fileState == QLatin1String("enabled")
                    || fileState == QLatin1String("enabled-runtime")
                    || fileState == QLatin1String("static")) {
                    autoUnit = unit;
                    autoEnabled = true;
                    break;
                }
                if (fileState == QLatin1String("disabled") && autoUnit.isEmpty())
                    autoUnit = unit;
            }
        }
    }

    QVariantMap out;
    out.insert(QStringLiteral("systemdOk"), systemdOk);
    out.insert(QStringLiteral("autoUnit"), autoUnit);
    out.insert(QStringLiteral("autoEnabled"), autoEnabled);
    return out;
}

bool extractPacmanSectionName(const QString &trimmedLine, QString *sectionOut)
{
    if (!trimmedLine.startsWith(QLatin1Char('[')))
        return false;
    const qsizetype close = trimmedLine.indexOf(QLatin1Char(']'));
    if (close <= 1)
        return false;
    const QString trailing = trimmedLine.mid(close + 1).trimmed();
    if (!trailing.isEmpty() && !trailing.startsWith(QLatin1Char('#')))
        return false;
    const QString name = trimmedLine.mid(1, close - 1).trimmed();
    if (name.isEmpty())
        return false;
    if (sectionOut)
        *sectionOut = name;
    return true;
}

#ifdef LERP_HAVE_ALPM
struct AlpmApi
{
    void *handle = nullptr;
    bool loaded = false;

    decltype(&::alpm_initialize) initialize = nullptr;
    decltype(&::alpm_release) release = nullptr;
    decltype(&::alpm_register_syncdb) register_syncdb = nullptr;
    decltype(&::alpm_get_localdb) get_localdb = nullptr;
    decltype(&::alpm_get_syncdbs) get_syncdbs = nullptr;
    decltype(&::alpm_db_get_pkgcache) db_get_pkgcache = nullptr;
    decltype(&::alpm_sync_get_new_version) sync_get_new_version = nullptr;
    decltype(&::alpm_pkg_get_name) pkg_get_name = nullptr;
    decltype(&::alpm_pkg_get_version) pkg_get_version = nullptr;
    decltype(&::alpm_strerror) strerror = nullptr;
    decltype(&::alpm_errno) get_errno = nullptr;

    AlpmApi()
    {
        // Lazy process-lifetime dlopen avoids a hard link dependency on libalpm.
        handle = LerpDlopen::openFirst({"libalpm.so.16", "libalpm.so.15", "libalpm.so.14", "libalpm.so"});
        if (!handle)
            return;

        const bool ok =
            LerpDlopen::resolveSym(handle, "alpm_initialize", initialize)
            && LerpDlopen::resolveSym(handle, "alpm_release", release)
            && LerpDlopen::resolveSym(handle, "alpm_register_syncdb", register_syncdb)
            && LerpDlopen::resolveSym(handle, "alpm_get_localdb", get_localdb)
            && LerpDlopen::resolveSym(handle, "alpm_get_syncdbs", get_syncdbs)
            && LerpDlopen::resolveSym(handle, "alpm_db_get_pkgcache", db_get_pkgcache)
            && LerpDlopen::resolveSym(handle, "alpm_sync_get_new_version", sync_get_new_version)
            && LerpDlopen::resolveSym(handle, "alpm_pkg_get_name", pkg_get_name)
            && LerpDlopen::resolveSym(handle, "alpm_pkg_get_version", pkg_get_version)
            && LerpDlopen::resolveSym(handle, "alpm_strerror", strerror)
            && LerpDlopen::resolveSym(handle, "alpm_errno", get_errno);

        if (!ok) {
            ::dlclose(handle);
            handle = nullptr;
            return;
        }
        loaded = true;
    }
};

const AlpmApi &alpmApi()
{
    static const AlpmApi api;
    return api;
}

void discoverPacmanReposFromFile(const QString &path,
                                 QSet<QString> &visitedFiles,
                                 int depth,
                                 QStringList &reposOut,
                                 QSet<QString> &seenRepos)
{
    if (depth > kMaxPacmanIncludeDepth)
        return;

    const QString canonical = QFileInfo(path).canonicalFilePath();
    const QString key = canonical.isEmpty() ? path : canonical;
    if (visitedFiles.contains(key))
        return;
    visitedFiles.insert(key);

    const auto raw = LerpPosix::readFileBoundedNoFollow(key, 262144);
    if (!raw || raw->isEmpty())
        return;
    const QString content = QString::fromUtf8(*raw);

    const QStringList lines = content.split(QLatin1Char('\n'));
    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;

        QString section;
        if (extractPacmanSectionName(line, &section)) {
            if (section.compare(QLatin1String("options"), Qt::CaseInsensitive) != 0
                && !seenRepos.contains(section)) {
                seenRepos.insert(section);
                reposOut.append(section);
            }
            continue;
        }

        const qsizetype eq = line.indexOf(QLatin1Char('='));
        if (eq > 0 && line.left(eq).trimmed().compare(QLatin1String("Include"), Qt::CaseInsensitive) == 0) {
            QString pattern = line.mid(eq + 1).trimmed();
            const qsizetype hash = pattern.indexOf(QLatin1Char('#'));
            if (hash >= 0)
                pattern = pattern.left(hash).trimmed();
            if (pattern.isEmpty())
                continue;

            glob_t globRes{};
            const QByteArray patternNative = QFile::encodeName(pattern);
            if (::glob(patternNative.constData(), 0, nullptr, &globRes) == 0) {
                for (size_t i = 0; i < globRes.gl_pathc; ++i) {
                    if (!globRes.gl_pathv[i])
                        continue;
                    discoverPacmanReposFromFile(
                        QFile::decodeName(globRes.gl_pathv[i]),
                        visitedFiles,
                        depth + 1,
                        reposOut,
                        seenRepos);
                }
            }
            ::globfree(&globRes);
        }
    }
}

struct AlpmHandle
{
    const AlpmApi *api = nullptr;
    alpm_handle_t *ptr = nullptr;
    ~AlpmHandle()
    {
        if (ptr && api && api->release)
            api->release(ptr);
    }
};
#endif

QVariantMap unavailablePkgResult()
{
    return makePkgResult(false, QStringLiteral("none"), 0, {});
}

QVariantMap queryAlpmUpdates()
{
#ifndef LERP_HAVE_ALPM
    return unavailablePkgResult();
#else
    if (!QDir(QStringLiteral("/var/lib/pacman")).exists())
        return unavailablePkgResult();

    QSet<QString> visitedFiles;
    QSet<QString> seenRepos;
    QStringList repos;
    discoverPacmanReposFromFile(QStringLiteral("/etc/pacman.conf"), visitedFiles, 0, repos, seenRepos);
    if (repos.isEmpty())
        return unavailablePkgResult();

    const AlpmApi &alpm = alpmApi();
    if (!alpm.loaded)
        return unavailablePkgResult();

    alpm_errno_t err = ALPM_ERR_OK;
    AlpmHandle handle{&alpm, alpm.initialize("/", "/var/lib/pacman", &err)};
    if (!handle.ptr) {
        qCInfo(lcUpdatesBridge) << "alpm_initialize failed:" << alpm.strerror(err);
        return unavailablePkgResult();
    }

    for (const QString &repo : std::as_const(repos)) {
        const QByteArray repoUtf8 = repo.toUtf8();
        if (!alpm.register_syncdb(handle.ptr, repoUtf8.constData(), ALPM_SIG_USE_DEFAULT)) {
            qCInfo(lcUpdatesBridge) << "alpm_register_syncdb failed for" << repo
                                    << ":" << alpm.strerror(alpm.get_errno(handle.ptr));
        }
    }

    alpm_db_t *localDb = alpm.get_localdb(handle.ptr);
    alpm_list_t *syncDbs = alpm.get_syncdbs(handle.ptr);

    int count = 0;
    QVariantList items;
    if (localDb && syncDbs) {
        for (alpm_list_t *it = alpm.db_get_pkgcache(localDb); it != nullptr; it = it->next) {
            auto *pkg = static_cast<alpm_pkg_t *>(it->data);
            if (!pkg)
                continue;
            alpm_pkg_t *newPkg = alpm.sync_get_new_version(pkg, syncDbs);
            if (!newPkg)
                continue;
            ++count;
            if (items.size() < kMaxPkgItems) {
                const char *rawName = alpm.pkg_get_name(pkg);
                const char *rawOld = alpm.pkg_get_version(pkg);
                const char *rawNew = alpm.pkg_get_version(newPkg);
                const QString name = QString::fromUtf8(rawName ? rawName : "");
                const QString detail = QString::fromUtf8(rawOld ? rawOld : "")
                    + QStringLiteral(" -> ")
                    + QString::fromUtf8(rawNew ? rawNew : "");
                items.append(makeItem(name, detail));
            }
        }
    }

    return makePkgResult(true, QStringLiteral("pacman"), count, items);
#endif
}

QVariantMap parsePacmanLines(const QString &raw)
{
    int count = 0;
    QVariantList items;
    const QStringList lines = raw.split(QLatin1Char('\n'));
    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty())
            continue;
        ++count;
        if (items.size() < kMaxPkgItems) {
            const qsizetype sp = line.indexOf(QLatin1Char(' '));
            const QString name = sp > 0 ? line.left(sp) : line;
            const QString detail = sp > 0 ? line.mid(sp + 1).trimmed() : QString();
            items.append(makeItem(name, detail));
        }
    }

    return makePkgResult(true, QStringLiteral("pacman"), count, items);
}

QVariantMap queryPackageUpdatesFallback(bool syncPacman, std::atomic<bool> *cancelFlag)
{
    const QString checkupdatesBin = QStandardPaths::findExecutable(QStringLiteral("checkupdates"));
    if (syncPacman && !checkupdatesBin.isEmpty()) {
        const QString raw = runProcessWithTimeout(
            checkupdatesBin, {}, kPkgTimeoutMs, false, nullptr, cancelFlag);
        return parsePacmanLines(raw);
    }

    if (syncPacman) {
        const QVariantMap alpm = queryAlpmUpdates();
        if (alpm.value(QStringLiteral("available")).toBool())
            return alpm;
    }

    if (!checkupdatesBin.isEmpty()) {
        const QString raw = runProcessWithTimeout(
            checkupdatesBin, {}, kPkgTimeoutMs, false, nullptr, cancelFlag);
        return parsePacmanLines(raw);
    }

    const QString pacmanBin = QStandardPaths::findExecutable(QStringLiteral("pacman"));
    if (!pacmanBin.isEmpty()) {
        const QString raw = runProcessWithTimeout(
            pacmanBin, {QStringLiteral("-Qu")}, kPacmanQueryTimeoutMs, false, nullptr, cancelFlag);
        return parsePacmanLines(raw);
    }

    const QString dnfBin = QStandardPaths::findExecutable(QStringLiteral("dnf"));
    if (!dnfBin.isEmpty()) {
        const QString raw = runProcessWithTimeout(
            dnfBin,
            {QStringLiteral("-q"), QStringLiteral("check-upgrade"), QStringLiteral("--refresh=0")},
            kPkgTimeoutMs,
            false,
            nullptr,
            cancelFlag);
        int count = 0;
        QVariantList items;
        const QStringList lines = raw.split(QLatin1Char('\n'));
        for (const QString &rawLine : lines) {
            const QString line = rawLine.trimmed();
            if (line.isEmpty())
                continue;
            const QStringList parts = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (parts.size() < 2)
                continue;
            const QString &first = parts.at(0);
            if (first.startsWith(QLatin1String("Last"))
                || first.startsWith(QLatin1String("Obsoleting"))
                || first.startsWith(QLatin1String("Security"))) {
                continue;
            }
            ++count;
            if (items.size() < kMaxPkgItems)
                items.append(makeItem(first, parts.at(1)));
        }
        return makePkgResult(true, QStringLiteral("dnf"), count, items);
    }

    const QString aptGetBin = QStandardPaths::findExecutable(QStringLiteral("apt-get"));
    const QString aptBin = QStandardPaths::findExecutable(QStringLiteral("apt"));
    if (!aptGetBin.isEmpty() || !aptBin.isEmpty()) {
        const QString raw = !aptBin.isEmpty()
            ? runProcessWithTimeout(
                  aptBin,
                  {QStringLiteral("list"), QStringLiteral("--upgradable")},
                  kPkgTimeoutMs,
                  false,
                  nullptr,
                  cancelFlag)
            : QString();
        int count = 0;
        QVariantList items;
        const QStringList lines = raw.split(QLatin1Char('\n'));
        for (qsizetype idx = 1; idx < lines.size(); ++idx) {
            const QString line = lines.at(idx).trimmed();
            if (line.isEmpty())
                continue;
            const qsizetype slash = line.indexOf(QLatin1Char('/'));
            const qsizetype sp = line.indexOf(QLatin1Char(' '));
            if (slash <= 0 && sp <= 0)
                continue;
            const QString name = (slash > 0 && (sp < 0 || slash < sp))
                ? line.left(slash)
                : line.left(sp);
            QString detail;
            if (sp > 0) {
                const QString rest = line.mid(sp + 1).trimmed();
                const qsizetype sp2 = rest.indexOf(QLatin1Char(' '));
                detail = sp2 > 0 ? rest.left(sp2) : rest;
            }
            if (name.isEmpty())
                continue;
            ++count;
            if (items.size() < kMaxPkgItems)
                items.append(makeItem(name, detail));
        }
        return makePkgResult(true, QStringLiteral("apt"), count, items);
    }

    const QString zypperBin = QStandardPaths::findExecutable(QStringLiteral("zypper"));
    if (!zypperBin.isEmpty()) {
        const QString raw = runProcessWithTimeout(
            zypperBin,
            {QStringLiteral("--non-interactive"), QStringLiteral("list-updates")},
            kPkgTimeoutMs,
            false,
            nullptr,
            cancelFlag);
        int count = 0;
        QVariantList items;
        const QStringList lines = raw.split(QLatin1Char('\n'));
        for (qsizetype idx = 4; idx < lines.size(); ++idx) {
            const QStringList cols = lines.at(idx).split(QLatin1Char('|'));
            if (cols.size() < 5)
                continue;
            const QString name = cols.at(2).trimmed();
            const QString detail = cols.at(4).trimmed();
            if (name.isEmpty())
                continue;
            ++count;
            if (items.size() < kMaxPkgItems)
                items.append(makeItem(name, detail));
        }
        return makePkgResult(true, QStringLiteral("zypper"), count, items);
    }

    return unavailablePkgResult();
}

QVariantMap unavailableFlatpakResult()
{
    return makeFlatpakResult(false, 0, {});
}

#ifdef LERP_HAVE_FLATPAK
struct FlatpakApi
{
    void *handle = nullptr;
    bool loaded = false;

    decltype(&::flatpak_installation_new_system) installation_new_system = nullptr;
    decltype(&::flatpak_installation_new_user) installation_new_user = nullptr;
    decltype(&::flatpak_installation_list_installed_refs_for_update) installation_list_installed_refs_for_update = nullptr;
    decltype(&::flatpak_ref_get_type) ref_get_type = nullptr;
    decltype(&::flatpak_ref_format_ref_cached) ref_format_ref_cached = nullptr;
    decltype(&::flatpak_ref_get_name) ref_get_name = nullptr;
    decltype(&::flatpak_ref_get_arch) ref_get_arch = nullptr;
    decltype(&::flatpak_ref_get_branch) ref_get_branch = nullptr;
    decltype(&::flatpak_installed_ref_get_appdata_name) installed_ref_get_appdata_name = nullptr;
    decltype(&::flatpak_installed_ref_get_appdata_version) installed_ref_get_appdata_version = nullptr;

    FlatpakApi()
    {
        // Lazy process-lifetime dlopen avoids a hard link dependency on libflatpak.
        handle = LerpDlopen::openFirst({"libflatpak.so.0", "libflatpak.so"});
        if (!handle)
            return;

        const bool ok =
            LerpDlopen::resolveSym(handle, "flatpak_installation_new_system", installation_new_system)
            && LerpDlopen::resolveSym(handle, "flatpak_installation_new_user", installation_new_user)
            && LerpDlopen::resolveSym(handle, "flatpak_installation_list_installed_refs_for_update", installation_list_installed_refs_for_update)
            && LerpDlopen::resolveSym(handle, "flatpak_ref_get_type", ref_get_type)
            && LerpDlopen::resolveSym(handle, "flatpak_ref_get_name", ref_get_name)
            && LerpDlopen::resolveSym(handle, "flatpak_ref_get_arch", ref_get_arch)
            && LerpDlopen::resolveSym(handle, "flatpak_ref_get_branch", ref_get_branch)
            && LerpDlopen::resolveSym(handle, "flatpak_installed_ref_get_appdata_name", installed_ref_get_appdata_name)
            && LerpDlopen::resolveSym(handle, "flatpak_installed_ref_get_appdata_version", installed_ref_get_appdata_version);
        LerpDlopen::resolveSym(handle, "flatpak_ref_format_ref_cached", ref_format_ref_cached);

        if (!ok) {
            ::dlclose(handle);
            handle = nullptr;
            return;
        }
        loaded = true;
    }
};

const FlatpakApi &flatpakApi()
{
    static const FlatpakApi api;
    return api;
}

QVariantMap queryFlatpakUpdatesNative(GCancellable *cancellable)
{
    const FlatpakApi &flatpak = flatpakApi();
    if (!flatpak.loaded)
        return unavailableFlatpakResult();

    bool anyInstallation = false;
    int count = 0;
    QVariantList items;
    QSet<QString> seenRefs;

    auto inspectInstallation = [&](FlatpakInstallation *inst, const char *scope) {
        if (!inst)
            return;
        anyInstallation = true;

        GError *listErr = nullptr;
        GPtrArray *refs = flatpak.installation_list_installed_refs_for_update(inst, cancellable, &listErr);
        if (listErr) {
            qCInfo(lcUpdatesBridge) << "flatpak update check failed for" << scope
                                    << ":" << listErr->message;
            g_clear_error(&listErr);
        }
        if (!refs)
            return;

        for (guint i = 0; i < refs->len; ++i) {
            auto *ref = static_cast<FlatpakInstalledRef *>(g_ptr_array_index(refs, i));
            if (!ref)
                continue;

            FlatpakRef *baseRef = G_TYPE_CHECK_INSTANCE_CAST(ref, flatpak.ref_get_type(), FlatpakRef);
            const char *cachedRef = flatpak.ref_format_ref_cached
                ? flatpak.ref_format_ref_cached(baseRef)
                : nullptr;
            QString refKey = cachedRef ? QString::fromUtf8(cachedRef) : QString();
            if (refKey.isEmpty()) {
                const char *rawId = flatpak.ref_get_name(baseRef);
                const char *rawArch = flatpak.ref_get_arch(baseRef);
                const char *rawBranch = flatpak.ref_get_branch(baseRef);
                refKey = QString::fromUtf8(rawId ? rawId : "")
                    + QLatin1Char('/') + QString::fromUtf8(rawArch ? rawArch : "")
                    + QLatin1Char('/') + QString::fromUtf8(rawBranch ? rawBranch : "");
            }
            if (seenRefs.contains(refKey))
                continue;
            seenRefs.insert(refKey);

            ++count;
            if (items.size() < kMaxFlatpakItems) {
                const char *appName = flatpak.installed_ref_get_appdata_name(ref);
                const char *rawName = flatpak.ref_get_name(baseRef);
                QString name = (appName && appName[0] != '\0')
                    ? QString::fromUtf8(appName)
                    : QString::fromUtf8(rawName ? rawName : "");

                const char *appVer = flatpak.installed_ref_get_appdata_version(ref);
                QString detail;
                if (appVer && appVer[0] != '\0') {
                    detail = QString::fromUtf8(appVer);
                } else {
                    const char *branch = flatpak.ref_get_branch(baseRef);
                    if (branch && branch[0] != '\0')
                        detail = QString::fromUtf8(branch);
                }
                items.append(makeItem(name, detail));
            }
        }

        g_ptr_array_unref(refs);
    };

    GError *sysErr = nullptr;
    FlatpakInstallation *sysInst = flatpak.installation_new_system(cancellable, &sysErr);
    if (sysErr) {
        qCInfo(lcUpdatesBridge) << "flatpak system installation unavailable:" << sysErr->message;
        g_clear_error(&sysErr);
    }
    if (sysInst) {
        inspectInstallation(sysInst, "system");
        g_object_unref(sysInst);
    }

    GError *userErr = nullptr;
    FlatpakInstallation *userInst = flatpak.installation_new_user(cancellable, &userErr);
    if (userErr) {
        qCInfo(lcUpdatesBridge) << "flatpak user installation unavailable:" << userErr->message;
        g_clear_error(&userErr);
    }
    if (userInst) {
        inspectInstallation(userInst, "user");
        g_object_unref(userInst);
    }

    const QString dataHome = LerpPosix::xdgDir("XDG_DATA_HOME", QStringLiteral(".local/share"));
    const bool flatpakPresent = !QStandardPaths::findExecutable(QStringLiteral("flatpak")).isEmpty()
        || QDir(QStringLiteral("/var/lib/flatpak")).exists()
        || (!dataHome.isEmpty() && QDir(dataHome + QStringLiteral("/flatpak")).exists());

    return makeFlatpakResult(anyInstallation && (flatpakPresent || count > 0), count, items);
}
#endif

QVariantMap queryFlatpakFallback(std::atomic<bool> *cancelFlag)
{
    const QString flatpakBin = QStandardPaths::findExecutable(QStringLiteral("flatpak"));
    if (flatpakBin.isEmpty())
        return unavailableFlatpakResult();

    const QString raw = runProcessWithTimeout(
        flatpakBin,
        {QStringLiteral("remote-ls"),
         QStringLiteral("--updates"),
         QStringLiteral("--columns=name,version")},
        kFlatpakFallbackTimeoutMs,
        false,
        nullptr,
        cancelFlag);

    int count = 0;
    QVariantList items;
    const QStringList lines = raw.split(QLatin1Char('\n'));
    for (const QString &rawLine : lines) {
        if (rawLine.trimmed().isEmpty())
            continue;
        ++count;
        if (items.size() < kMaxFlatpakItems) {
            const qsizetype tab = rawLine.indexOf(QLatin1Char('\t'));
            const QString name = (tab >= 0 ? rawLine.left(tab) : rawLine).trimmed();
            const QString detail = (tab >= 0 ? rawLine.mid(tab + 1) : QString()).trimmed();
            if (!name.isEmpty())
                items.append(makeItem(name, detail));
        }
    }

    return makeFlatpakResult(true, count, items);
}

QString readFirstNonSpaceLine(const QString &path)
{
    if (path.isEmpty())
        return {};
    const auto raw = LerpPosix::readFileBoundedNoFollow(path, 1024);
    if (!raw)
        return {};
    const QString text = QString::fromUtf8(*raw);
    const qsizetype nl = text.indexOf(QLatin1Char('\n'));
    const QString firstLine = nl >= 0 ? text.left(nl) : text;
    QString out;
    for (const QChar ch : firstLine) {
        if (!ch.isSpace())
            out.append(ch);
    }
    return out;
}

bool hasVersionedPacmanPrefix(const QString &entry, const QString &pkgName)
{
    const QString prefix = pkgName + QLatin1Char('-');
    if (!entry.startsWith(prefix))
        return false;
    const qsizetype nextIdx = prefix.size();
    return nextIdx < entry.size() && entry.at(nextIdx).isDigit();
}

QString detectInstalledPacmanLerpPkg()
{
    const QDir dbDir(QStringLiteral("/var/lib/pacman/local"));
    if (!dbDir.exists())
        return {};

    const QStringList entries = dbDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    bool hasStable = false;
    for (const QString &entry : entries) {
        if (hasVersionedPacmanPrefix(entry, QStringLiteral("lerp-git"))
            || hasVersionedPacmanPrefix(entry, QStringLiteral("lerp-shell-git"))
            || hasVersionedPacmanPrefix(entry, QStringLiteral("hyprlerp-git"))) {
            return QStringLiteral("lerp-git");
        }
        if (hasVersionedPacmanPrefix(entry, QStringLiteral("lerp"))
            || hasVersionedPacmanPrefix(entry, QStringLiteral("lerp-shell"))
            || hasVersionedPacmanPrefix(entry, QStringLiteral("hyprlerp"))) {
            hasStable = true;
        }
    }
    return hasStable ? QStringLiteral("lerp") : QString();
}

QString querySingleLineOutput(const QString &programName, const QStringList &args, std::atomic<bool> *cancelFlag)
{
    const QString bin = QStandardPaths::findExecutable(programName);
    if (bin.isEmpty())
        return {};

    bool timedOut = false;
    int exitCode = -1;
    const QString out = runProcessWithTimeout(
        bin,
        args,
        kPacmanQueryTimeoutMs,
        false,
        &timedOut,
        cancelFlag,
        &exitCode);
    if (timedOut || exitCode != 0)
        return {};

    const qsizetype nl = out.indexOf(QLatin1Char('\n'));
    return (nl >= 0 ? out.left(nl) : out).trimmed();
}

QString detectInstalledRpmLerpRelease(std::atomic<bool> *cancelFlag)
{
    return querySingleLineOutput(
        QStringLiteral("rpm"),
        {QStringLiteral("-q"), QStringLiteral("--qf"), QStringLiteral("%{VERSION}-%{RELEASE}\n"), QStringLiteral("lerp")},
        cancelFlag);
}

QString detectInstalledDebLerpVersion(std::atomic<bool> *cancelFlag)
{
    return querySingleLineOutput(
        QStringLiteral("dpkg-query"),
        {QStringLiteral("-W"), QStringLiteral("-f=${Version}\\n"), QStringLiteral("lerp")},
        cancelFlag);
}

QString detectPreferredAurHelper()
{
    if (!QStandardPaths::findExecutable(QStringLiteral("paru")).isEmpty())
        return QStringLiteral("paru");
    if (!QStandardPaths::findExecutable(QStringLiteral("yay")).isEmpty())
        return QStringLiteral("yay");
    return {};
}

bool detectIsSuse()
{
    return !QStandardPaths::findExecutable(QStringLiteral("zypper")).isEmpty()
        && QStandardPaths::findExecutable(QStringLiteral("dnf")).isEmpty();
}

bool detectIsNix()
{
    const QString sessionBin = QStandardPaths::findExecutable(QStringLiteral("hyprlerp-session"));
    if (sessionBin.isEmpty())
        return false;
    const QString canonical = QFileInfo(sessionBin).canonicalFilePath();
    return canonical.startsWith(QLatin1String("/nix/store/"));
}

bool isNativeLerpPackageName(const QString &name)
{
    static const QStringList kNativePkgs = {
        QStringLiteral("lerp"),
        QStringLiteral("lerp-git"),
        QStringLiteral("hyprlerp"),
        QStringLiteral("hyprlerp-git"),
        QStringLiteral("quicklerp"),
        QStringLiteral("quicklerp-git"),
        QStringLiteral("lerp-core"),
        QStringLiteral("lerp-core-git"),
        QStringLiteral("lerp-shell"),
        QStringLiteral("lerp-shell-git"),
        QStringLiteral("greetlerp"),
        QStringLiteral("greetlerp-git"),
    };
    return kNativePkgs.contains(name);
}

QVariantMap queryLerpStatus(std::atomic<bool> *cancelFlag)
{
    const QString configHome = LerpPosix::xdgDir("XDG_CONFIG_HOME", QStringLiteral(".config"));
    const QString stateHome = LerpPosix::xdgDir("XDG_STATE_HOME", QStringLiteral(".local/state"));
    const QString binHome = LerpPosix::xdgDir("XDG_BIN_HOME", QStringLiteral(".local/bin"));

    UpdatesBridge::LerpInstallProbe probe;

    if (!stateHome.isEmpty()) {
        const QString ledgerPath = stateHome + QStringLiteral("/lerp/ledger.json");
        if (QFileInfo(ledgerPath).isFile()) {
            probe.hasLedger = true;
            if (const auto ledgerRaw = LerpPosix::readFileBoundedNoFollow(ledgerPath, 1024 * 1024)) {
                probe.ledgerChannel = UpdatesBridge::parseLedgerChannel(*ledgerRaw);
                probe.ledgerVersion = UpdatesBridge::parseLedgerVersion(*ledgerRaw);
            }
            probe.lerpUpPath = QStandardPaths::findExecutable(QStringLiteral("lerp-up"));
            if (probe.lerpUpPath.isEmpty()) {
                const QStringList candidates = {
                    binHome.isEmpty() ? QString() : binHome + QStringLiteral("/lerp-up"),
                    QStringLiteral("/usr/local/bin/lerp-up"),
                    QStringLiteral("/usr/bin/lerp-up"),
                    QStringLiteral("/opt/lerp/current/bin/lerp-up"),
                };
                for (const QString &cand : candidates) {
                    if (isExecutableFile(cand)) {
                        probe.lerpUpPath = cand;
                        break;
                    }
                }
            }
        }
    }

    const QString nativeVersionPath = QStringLiteral("/usr/share/lerp/.version");
    probe.hasNativeInstall = QFileInfo(nativeVersionPath).isFile()
        || isExecutableFile(QStringLiteral("/usr/lib/hyprlerp/bin/Hyprland"));
    if (probe.hasNativeInstall) {
        probe.nativeVersion = readFirstNonSpaceLine(nativeVersionPath);
        probe.pacmanPackage = detectInstalledPacmanLerpPkg();
        if (!probe.pacmanPackage.isEmpty()) {
            probe.preferredAurHelper = detectPreferredAurHelper();
        } else {
            probe.rpmRelease = detectInstalledRpmLerpRelease(cancelFlag);
            if (!probe.rpmRelease.isEmpty())
                probe.isSuse = detectIsSuse();
            else
                probe.debVersion = detectInstalledDebLerpVersion(cancelFlag);
        }
    }

    if (!probe.hasLedger && !probe.hasNativeInstall)
        probe.isNix = detectIsNix();

    if (!probe.hasLedger || probe.lerpUpPath.isEmpty()) {
        probe.lerpUpdatePath = QStandardPaths::findExecutable(QStringLiteral("lerp-update"));
        if (probe.lerpUpdatePath.isEmpty() && !binHome.isEmpty()) {
            const QString cand = binHome + QStringLiteral("/lerp-update");
            if (isExecutableFile(cand))
                probe.lerpUpdatePath = cand;
        }
    }

    const QVariantMap classified = UpdatesBridge::classifyLerpInstall(probe);
    const QString installMode = classified.value(QStringLiteral("lerpInstallMode")).toString();
    const QString channel = classified.value(QStringLiteral("lerpChannel")).toString();

    QString lerpVersion = !configHome.isEmpty()
        ? readFirstNonSpaceLine(configHome + QStringLiteral("/quickshell/Lerp/VERSION"))
        : QString();
    if (lerpVersion.isEmpty())
        lerpVersion = classified.value(QStringLiteral("lerpVersion")).toString();

    QString lerpStatus = QStringLiteral("No Lerp updater found");
    bool lerpBehind = false;

    auto extractLastNonEmptyLine = [](const QString &text) {
        const QStringList lines = text.split(QLatin1Char('\n'));
        for (qsizetype i = lines.size() - 1; i >= 0; --i) {
            const QString trimmed = lines.at(i).trimmed();
            if (!trimmed.isEmpty())
                return trimmed;
        }
        return QString();
    };

    if (installMode == QLatin1String("lerp-up")) {
        bool timedOut = false;
        const QString out = runProcessWithTimeout(
            probe.lerpUpPath,
            {QStringLiteral("update"), QStringLiteral("--dry-run")},
            kLerpTimeoutMs,
            true,
            &timedOut,
            cancelFlag);
        if (timedOut) {
            lerpStatus = QStringLiteral("error: timed out");
            lerpBehind = false;
        } else {
            lerpStatus = extractLastNonEmptyLine(out);
            const QString lower = out.toLower();
            const bool upToDate = lower.contains(QLatin1String("up to date"))
                || lower.contains(QLatin1String("already current"))
                || lower.contains(QLatin1String("no update"));
            lerpBehind = !upToDate
                && (lower.contains(QLatin1String("update"))
                    || lower.contains(QLatin1String("upgrade"))
                    || lower.contains(QLatin1String("behind"))
                    || lower.contains(QLatin1String("available"))
                    || lower.contains(QLatin1String("->")));
        }
    } else if (installMode == QLatin1String("native-pacman")) {
        lerpStatus = QStringLiteral("Managed by pacman (%1)").arg(probe.pacmanPackage);
        const QVariantMap alpm = queryAlpmUpdates();
        if (alpm.value(QStringLiteral("available")).toBool()) {
            const QVariantList items = alpm.value(QStringLiteral("items")).toList();
            for (const QVariant &entry : items) {
                const QVariantMap item = entry.toMap();
                const QString pkgName = item.value(QStringLiteral("name")).toString();
                if (isNativeLerpPackageName(pkgName)) {
                    lerpBehind = true;
                    const QString detail = item.value(QStringLiteral("detail")).toString();
                    lerpStatus = detail.isEmpty()
                        ? QStringLiteral("Update available via pacman (%1)").arg(pkgName)
                        : QStringLiteral("Update available via pacman (%1 %2)").arg(pkgName, detail);
                    break;
                }
            }
        }
    } else if (installMode == QLatin1String("native-dnf")) {
        lerpStatus = channel.isEmpty()
            ? QStringLiteral("Managed by DNF")
            : QStringLiteral("Managed by DNF (%1)").arg(channel);
        const QString dnfBin = QStandardPaths::findExecutable(QStringLiteral("dnf"));
        if (!dnfBin.isEmpty()) {
            bool timedOut = false;
            int exitCode = -1;
            runProcessWithTimeout(
                dnfBin,
                {QStringLiteral("-q"), QStringLiteral("--cacheonly"), QStringLiteral("check-upgrade"), QStringLiteral("lerp")},
                kPacmanQueryTimeoutMs,
                false,
                &timedOut,
                cancelFlag,
                &exitCode);
            if (!timedOut && exitCode == 100) {
                lerpBehind = true;
                lerpStatus = QStringLiteral("Update available via DNF (lerp)");
            }
        }
    } else if (installMode == QLatin1String("native-zypper") || installMode == QLatin1String("native-apt")) {
        const QString mgr = installMode == QLatin1String("native-zypper")
            ? QStringLiteral("zypper")
            : QStringLiteral("apt");
        lerpStatus = channel.isEmpty()
            ? QStringLiteral("Managed by %1").arg(mgr)
            : QStringLiteral("Managed by %1 (%2)").arg(mgr, channel);
    } else if (installMode == QLatin1String("nix")) {
        lerpStatus = QStringLiteral("Managed by Nix");
    } else if (installMode == QLatin1String("git-checkout")) {
        bool timedOut = false;
        const QString out = runProcessWithTimeout(
            probe.lerpUpdatePath,
            {QStringLiteral("--check")},
            kLerpTimeoutMs,
            true,
            &timedOut,
            cancelFlag);
        if (timedOut) {
            lerpStatus = QStringLiteral("error: timed out");
            lerpBehind = false;
        } else {
            lerpStatus = extractLastNonEmptyLine(out);
            const QString lower = out.toLower();
            const bool upToDate = lower.contains(QLatin1String("up to date"))
                || lower.contains(QLatin1String("already current"))
                || lower.contains(QLatin1String("no update"));
            const bool hasUpdateAvail = lower.contains(QLatin1String("update"))
                && lower.contains(QLatin1String("available"));
            lerpBehind = !upToDate
                && (lower.contains(QLatin1String("behind")) || hasUpdateAvail);
        }
    }

    QVariantMap result = classified;
    result.insert(QStringLiteral("lerpVersion"), lerpVersion);
    result.insert(QStringLiteral("lerpStatus"), lerpStatus);
    result.insert(QStringLiteral("lerpBehind"), lerpBehind);
    return result;
}

} // namespace

UpdatesBridge::UpdatesBridge(QObject *parent)
    : QObject(parent)
    , m_shutdown(std::make_shared<ShutdownGuard>())
{
}

UpdatesBridge::~UpdatesBridge()
{
    {
        std::lock_guard<std::mutex> lock(m_shutdown->mutex);
        m_shutdown->alive = false;
        m_shutdown->cancelled.store(true, std::memory_order_release);
#ifdef LERP_HAVE_FLATPAK
        const auto cancellables = std::move(m_shutdown->activeCancellables);
        m_shutdown->activeCancellables.clear();
        for (GCancellable *c : cancellables) {
            g_cancellable_cancel(c);
            g_object_unref(c);
        }
#endif
    }

    const auto workers = m_workers;
    m_workers.clear();
    for (const QPointer<QThread> &worker : workers) {
        if (!worker)
            continue;
        QObject::disconnect(worker, nullptr, this, nullptr);
        if (worker->isRunning())
            worker->wait();
    }
}

QStringList UpdatesBridge::parsePacmanConfRepos(const QString &content)
{
    QStringList repos;
    QSet<QString> seen;

    const QStringList lines = content.split(QLatin1Char('\n'));
    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        QString section;
        if (!extractPacmanSectionName(line, &section))
            continue;
        if (section.compare(QLatin1String("options"), Qt::CaseInsensitive) == 0)
            continue;
        if (!seen.contains(section)) {
            seen.insert(section);
            repos.append(section);
        }
    }

    return repos;
}

QString UpdatesBridge::parseLedgerChannel(const QByteArray &jsonBytes)
{
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes);
    if (!doc.isObject())
        return QStringLiteral("stable");

    const QJsonObject obj = doc.object();
    const QString ch = obj.value(QStringLiteral("channel")).toString().trimmed().toLower();
    if (!ch.isEmpty()) {
        return ch == QLatin1String("nightly")
            ? QStringLiteral("nightly")
            : QStringLiteral("stable");
    }

    const QString manifestUrl = obj.value(QStringLiteral("manifest_url")).toString();
    if (manifestUrl.contains(QLatin1String("/releases/download/nightly/")))
        return QStringLiteral("nightly");

    return QStringLiteral("stable");
}

QString UpdatesBridge::parseLedgerVersion(const QByteArray &jsonBytes)
{
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes);
    if (!doc.isObject())
        return {};
    const QString raw = doc.object().value(QStringLiteral("version")).toString();
    QString cleaned;
    for (const QChar ch : raw) {
        if (!ch.isSpace())
            cleaned.append(ch);
    }
    return cleaned;
}

QVariantMap UpdatesBridge::classifyLerpInstall(const LerpInstallProbe &probe)
{
    QString installMode = QStringLiteral("none");
    QString mode = QStringLiteral("none");
    QString channel;
    bool canSwitchChannel = false;
    QString updateCommand;
    bool available = false;
    QString version;

    if (probe.hasLedger && !probe.lerpUpPath.isEmpty()) {
        installMode = QStringLiteral("lerp-up");
        mode = QStringLiteral("release");
        channel = probe.ledgerChannel.compare(QLatin1String("nightly"), Qt::CaseInsensitive) == 0
            ? QStringLiteral("nightly")
            : QStringLiteral("stable");
        canSwitchChannel = true;
        updateCommand = QStringLiteral("lerp-up update");
        available = true;
        version = probe.ledgerVersion;
    } else if (probe.hasNativeInstall && !probe.pacmanPackage.isEmpty()) {
        installMode = QStringLiteral("native-pacman");
        mode = QStringLiteral("native-pacman");
        channel = probe.pacmanPackage.endsWith(QLatin1String("-git"), Qt::CaseInsensitive)
            ? QStringLiteral("nightly")
            : QStringLiteral("stable");
        if (probe.preferredAurHelper == QLatin1String("paru"))
            updateCommand = QStringLiteral("paru -Syu ") + probe.pacmanPackage;
        else if (probe.preferredAurHelper == QLatin1String("yay"))
            updateCommand = QStringLiteral("yay -Syu ") + probe.pacmanPackage;
        else
            updateCommand = QStringLiteral("sudo pacman -Syu");
        available = true;
        version = probe.nativeVersion;
    } else if (probe.hasNativeInstall && !probe.rpmRelease.isEmpty()) {
        if (probe.isSuse) {
            installMode = QStringLiteral("native-zypper");
            mode = QStringLiteral("native-zypper");
            updateCommand = QStringLiteral("sudo zypper dup");
        } else {
            installMode = QStringLiteral("native-dnf");
            mode = QStringLiteral("native-dnf");
            updateCommand = QStringLiteral("sudo dnf upgrade lerp");
        }
        channel = probe.rpmRelease.contains(QLatin1String("nightly"), Qt::CaseInsensitive)
            ? QStringLiteral("nightly")
            : QStringLiteral("stable");
        available = true;
        version = probe.nativeVersion;
    } else if (probe.hasNativeInstall && !probe.debVersion.isEmpty()) {
        installMode = QStringLiteral("native-apt");
        mode = QStringLiteral("native-apt");
        updateCommand = QStringLiteral("sudo apt update && sudo apt upgrade");
        channel = probe.debVersion.contains(QLatin1String("nightly"), Qt::CaseInsensitive)
            ? QStringLiteral("nightly")
            : QStringLiteral("stable");
        available = true;
        version = probe.nativeVersion;
    } else if (probe.isNix) {
        installMode = QStringLiteral("nix");
        mode = QStringLiteral("nix");
        updateCommand = QStringLiteral("nix flake update");
        available = true;
    } else if (!probe.lerpUpdatePath.isEmpty()) {
        installMode = QStringLiteral("git-checkout");
        mode = QStringLiteral("checkout");
        const QString gitCh = probe.gitChannel.trimmed().toLower();
        if (gitCh == QLatin1String("nightly") || gitCh == QLatin1String("stable"))
            channel = gitCh;
        updateCommand = QStringLiteral("lerp update");
        available = true;
    }

    QVariantMap out;
    out.insert(QStringLiteral("lerpInstallMode"), installMode);
    out.insert(QStringLiteral("lerpMode"), mode);
    out.insert(QStringLiteral("lerpChannel"), channel);
    out.insert(QStringLiteral("lerpCanSwitchChannel"), canSwitchChannel);
    out.insert(QStringLiteral("lerpUpdateCommand"), updateCommand);
    out.insert(QStringLiteral("lerpAvailable"), available);
    out.insert(QStringLiteral("lerpVersion"), version);
    return out;
}

QVariantMap UpdatesBridge::osAndKernel() const
{
    return queryOsAndKernel();
}

QVariantMap UpdatesBridge::systemdAutoTimer() const
{
    return querySystemdAutoTimer();
}

QVariantMap UpdatesBridge::alpmUpdates() const
{
    return queryAlpmUpdates();
}

QVariantMap UpdatesBridge::flatpakUpdates() const
{
#ifdef LERP_HAVE_FLATPAK
    return queryFlatpakUpdatesNative(nullptr);
#else
    return unavailableFlatpakResult();
#endif
}

QVariantMap UpdatesBridge::lerpStatus() const
{
    return queryLerpStatus(nullptr);
}

void UpdatesBridge::checkAll(bool syncPacman)
{
    QPointer<UpdatesBridge> self(this);
    const std::shared_ptr<ShutdownGuard> guard = m_shutdown;

    QThread *thread = QThread::create([self, guard, syncPacman]() {
        auto systemdFuture = std::async(std::launch::async, []() {
            return querySystemdAutoTimer();
        });

        auto pkgFuture = std::async(std::launch::async, [guard, syncPacman]() {
            if (!syncPacman) {
                const QVariantMap alpm = queryAlpmUpdates();
                if (alpm.value(QStringLiteral("available")).toBool())
                    return alpm;
            }
            return queryPackageUpdatesFallback(syncPacman, &guard->cancelled);
        });

        auto flatpakFuture = std::async(std::launch::async, [guard]() {
#ifdef LERP_HAVE_FLATPAK
            if (flatpakApi().loaded) {
                GCancellable *cancellable = g_cancellable_new();
                {
                    std::lock_guard<std::mutex> lock(guard->mutex);
                    if (guard->cancelled.load(std::memory_order_acquire)) {
                        g_cancellable_cancel(cancellable);
                    } else {
                        g_object_ref(cancellable);
                        guard->activeCancellables.append(cancellable);
                    }
                }

                const QVariantMap res = queryFlatpakUpdatesNative(cancellable);

                {
                    std::lock_guard<std::mutex> lock(guard->mutex);
                    if (guard->activeCancellables.removeOne(cancellable))
                        g_object_unref(cancellable);
                }
                g_object_unref(cancellable);
                return res;
            }
#endif
            return queryFlatpakFallback(&guard->cancelled);
        });

        auto lerpFuture = std::async(std::launch::async, [guard]() {
            return queryLerpStatus(&guard->cancelled);
        });

        const QVariantMap osKernel = queryOsAndKernel();
        const QVariantMap systemd = systemdFuture.get();
        const QVariantMap pkg = pkgFuture.get();
        const QVariantMap flatpak = flatpakFuture.get();
        const QVariantMap lerp = lerpFuture.get();

        QVariantMap result;
        result.insert(QStringLiteral("os"), osKernel.value(QStringLiteral("os")));
        result.insert(QStringLiteral("kernel"), osKernel.value(QStringLiteral("kernel")));

        result.insert(QStringLiteral("pkgMgr"), pkg.value(QStringLiteral("pkgMgr"), QStringLiteral("none")));
        result.insert(QStringLiteral("pkgCount"), pkg.value(QStringLiteral("count"), 0));
        result.insert(QStringLiteral("pkgItems"), pkg.value(QStringLiteral("items"), QVariantList{}));

        result.insert(QStringLiteral("flatpakAvailable"), flatpak.value(QStringLiteral("available"), false));
        result.insert(QStringLiteral("flatpakCount"), flatpak.value(QStringLiteral("count"), 0));
        result.insert(QStringLiteral("flatpakItems"), flatpak.value(QStringLiteral("items"), QVariantList{}));

        result.insert(QStringLiteral("lerpVersion"), lerp.value(QStringLiteral("lerpVersion")));
        result.insert(QStringLiteral("lerpAvailable"), lerp.value(QStringLiteral("lerpAvailable"), false));
        result.insert(QStringLiteral("lerpMode"), lerp.value(QStringLiteral("lerpMode"), QStringLiteral("none")));
        result.insert(QStringLiteral("lerpInstallMode"), lerp.value(QStringLiteral("lerpInstallMode"), QStringLiteral("none")));
        result.insert(QStringLiteral("lerpChannel"), lerp.value(QStringLiteral("lerpChannel")));
        result.insert(QStringLiteral("lerpCanSwitchChannel"), lerp.value(QStringLiteral("lerpCanSwitchChannel"), false));
        result.insert(QStringLiteral("lerpUpdateCommand"), lerp.value(QStringLiteral("lerpUpdateCommand")));
        result.insert(QStringLiteral("lerpStatus"), lerp.value(QStringLiteral("lerpStatus")));
        result.insert(QStringLiteral("lerpBehind"), lerp.value(QStringLiteral("lerpBehind"), false));

        result.insert(QStringLiteral("systemdOk"), systemd.value(QStringLiteral("systemdOk"), false));
        result.insert(QStringLiteral("autoUnit"), systemd.value(QStringLiteral("autoUnit")));
        result.insert(QStringLiteral("autoEnabled"), systemd.value(QStringLiteral("autoEnabled"), false));

        std::lock_guard<std::mutex> lock(guard->mutex);
        if (!guard->alive)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, result]() {
                if (!self)
                    return;
                emit self->checkFinished(result);
            },
            Qt::QueuedConnection);
    });

    m_workers.append(thread);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    connect(thread, &QThread::finished, this, [this, thread]() {
        m_workers.removeAll(thread);
    });
    thread->start();
}

void UpdatesBridge::checkDesktop()
{
    QPointer<UpdatesBridge> self(this);
    const std::shared_ptr<ShutdownGuard> guard = m_shutdown;

    QThread *thread = QThread::create([self, guard]() {
        const QVariantMap result = queryLerpStatus(&guard->cancelled);

        std::lock_guard<std::mutex> lock(guard->mutex);
        if (!guard->alive)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, result]() {
                if (!self)
                    return;
                emit self->desktopCheckFinished(result);
            },
            Qt::QueuedConnection);
    });

    m_workers.append(thread);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    connect(thread, &QThread::finished, this, [this, thread]() {
        m_workers.removeAll(thread);
    });
    thread->start();
}
