#include "ClearIconBuilder.h"

#include "FileUtils.h"
#include "clear/ClearIconRenderer.h"
#include "clear/ClearThemeDiscovery.h"
#include "clear/IconLayerSplitter.h"
#include "clear/IconMaskOps.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QLockFile>
#include <QSet>
#include <QThread>
#include <QThreadPool>

#include <algorithm>
#include <atomic>
#include <vector>

namespace {

using namespace ClearIconBuilder::detail;

bool processOne(const IconTask &task)
{
    const SplitResult sr = loadAndSplitIcon(task.srcPath, task.isSvg, task.normalize, kIconSize);
    if (sr.original.isNull())
        return false;

    const QImage lightImg = renderClear(sr, false);
    const QImage darkImg = renderClear(sr, true);
    return FileUtils::savePngAtomic(lightImg, task.outLight)
        && FileUtils::savePngAtomic(darkImg, task.outDark);
}

void runTasksParallel(const std::vector<IconTask> &tasks, int jobs, int &okOut, int &failedOut)
{
    if (tasks.empty())
        return;

    // Warm glass maps on the main thread before spawning workers.
    warmGlassMaps();

    const int threads = std::max(1, std::min(jobs > 0 ? jobs : QThread::idealThreadCount(),
                                             static_cast<int>(tasks.size())));
    QThreadPool pool;
    pool.setMaxThreadCount(threads);

    std::atomic<size_t> nextIdx{0};
    std::atomic<int> ok{0};
    std::atomic<int> failed{0};

    for (int t = 0; t < threads; ++t) {
        pool.start([&] {
            while (true) {
                const size_t i = nextIdx.fetch_add(1, std::memory_order_relaxed);
                if (i >= tasks.size())
                    break;
                if (processOne(tasks[i]))
                    ok.fetch_add(1, std::memory_order_relaxed);
                else
                    failed.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    pool.waitForDone();
    okOut = ok.load();
    failedOut = failed.load();
}

QString resolvedDest(const ClearIconBuilder::Options &opts)
{
    return opts.destDir.isEmpty() ? (QDir::homePath() + QStringLiteral("/.local/share/icons")) : opts.destDir;
}

} // namespace

ClearIconBuilder::Result ClearIconBuilder::buildAll(const Options &opts)
{
    Result res;
    const QString dest = resolvedDest(opts);
    if (!QDir().mkpath(dest)) {
        res.error = QStringLiteral("cannot create destination directory: %1").arg(dest);
        return res;
    }

    QLockFile lock(dest + QStringLiteral("/.") + opts.baseName + QStringLiteral("-Clear.lock"));
    lock.setStaleLockTime(600000);
    if (!lock.tryLock(0)) {
        res.ok = true;
        res.skippedLocked = true;
        return res;
    }

    const QString sourceDir = detail::findBaseTheme(opts.baseName, QStringLiteral("Light"), opts.sourceDir);
    if (sourceDir.isEmpty()) {
        res.error = QStringLiteral("base theme not found: %1-Light").arg(opts.baseName);
        return res;
    }
    const QString darkSourceDir = detail::findBaseTheme(opts.baseName, QStringLiteral("Dark"));

    const QString lightName = opts.baseName + QStringLiteral("-Clear-Light");
    const QString darkName = opts.baseName + QStringLiteral("-Clear-Dark");
    const QString lightTmp = dest + QStringLiteral("/.") + lightName + QStringLiteral(".building");
    const QString darkTmp = dest + QStringLiteral("/.") + darkName + QStringLiteral(".building");
    const QString lightFinal = dest + QLatin1Char('/') + lightName;
    const QString darkFinal = dest + QLatin1Char('/') + darkName;

    for (const QString &tmp : {lightTmp, darkTmp}) {
        QDir(tmp).removeRecursively();
        if (!QDir().mkpath(tmp + QStringLiteral("/apps/192"))) {
            res.error = QStringLiteral("cannot create staging dir: %1").arg(tmp);
            return res;
        }
        QFile::link(QStringLiteral("apps"), tmp + QStringLiteral("/apps@2x"));
    }

    const QString baseLabel = QFileInfo(sourceDir).fileName();
    detail::writeIndexTheme(lightTmp + QStringLiteral("/index.theme"), lightName, QStringLiteral("Light"), baseLabel,
                            opts.baseName + QStringLiteral("-Light,breeze,hicolor"));
    detail::writeIndexTheme(darkTmp + QStringLiteral("/index.theme"), darkName, QStringLiteral("Dark"), baseLabel,
                            opts.baseName + QStringLiteral("-Dark,breeze,hicolor"));

    std::vector<detail::IconTask> tasks;
    std::vector<detail::SymlinkSpec> symlinks;
    QSet<QString> seenStems;
    detail::collectBaseTasks(sourceDir, lightTmp, darkTmp, tasks, symlinks, seenStems);
    if (opts.includeApps)
        detail::collectAppTasks(seenStems, lightTmp, darkTmp, darkSourceDir, tasks);

    runTasksParallel(tasks, opts.jobs, res.rendered, res.failed);

    for (const detail::SymlinkSpec &sym : symlinks) {
        for (const QString &root : {lightTmp, darkTmp}) {
            const QString dst = root + QStringLiteral("/apps/192/") + sym.linkName;
            const QString target = root + QStringLiteral("/apps/192/") + sym.targetName;
            if (!QFileInfo::exists(dst) && QFileInfo::exists(target)) {
                if (QFile::link(sym.targetName, dst) && root == lightTmp)
                    ++res.symlinks;
            }
        }
    }

    auto swapDir = [&](const QString &tmp, const QString &finalDir) {
        const QString oldDir = dest + QStringLiteral("/.") + QFileInfo(finalDir).fileName() + QStringLiteral(".old");
        QDir(oldDir).removeRecursively();
        if (QFileInfo::exists(finalDir))
            QDir().rename(finalDir, oldDir);
        if (!QDir().rename(tmp, finalDir)) {
            if (QFileInfo::exists(oldDir))
                QDir().rename(oldDir, finalDir);
            return false;
        }
        QDir(oldDir).removeRecursively();
        detail::updateGtkCache(finalDir);
        return true;
    };

    if (!swapDir(lightTmp, lightFinal) || !swapDir(darkTmp, darkFinal)) {
        res.error = QStringLiteral("failed to swap Clear icon themes into place");
        return res;
    }

    res.ok = true;
    return res;
}

ClearIconBuilder::Result ClearIconBuilder::syncInstalledApps(const Options &opts)
{
    Result res;
    const QString dest = resolvedDest(opts);
    const QString lightFinal = dest + QLatin1Char('/') + opts.baseName + QStringLiteral("-Clear-Light");
    const QString darkFinal = dest + QLatin1Char('/') + opts.baseName + QStringLiteral("-Clear-Dark");
    const QDir lightApps(lightFinal + QStringLiteral("/apps/192"));
    const QDir darkApps(darkFinal + QStringLiteral("/apps/192"));
    if (!lightApps.exists() || !darkApps.exists()) {
        res.ok = true;
        return res;
    }

    QLockFile lock(dest + QStringLiteral("/.") + opts.baseName + QStringLiteral("-Clear.lock"));
    lock.setStaleLockTime(600000);
    if (!lock.tryLock(0)) {
        res.ok = true;
        res.skippedLocked = true;
        return res;
    }

    QSet<QString> existingLight;
    for (const QFileInfo &fi : lightApps.entryInfoList(QDir::Files | QDir::NoDotAndDotDot))
        existingLight.insert(fi.completeBaseName());
    QSet<QString> existing;
    for (const QFileInfo &fi : darkApps.entryInfoList(QDir::Files | QDir::NoDotAndDotDot)) {
        const QString stem = fi.completeBaseName();
        if (existingLight.contains(stem))
            existing.insert(stem);
    }

    std::vector<detail::IconTask> tasks;
    const QString darkSourceDir = detail::findBaseTheme(opts.baseName, QStringLiteral("Dark"));
    detail::collectAppTasks(existing, lightFinal, darkFinal, darkSourceDir, tasks);
    if (tasks.empty()) {
        res.ok = true;
        return res;
    }

    runTasksParallel(tasks, opts.jobs, res.rendered, res.failed);

    if (res.rendered > 0) {
        detail::touchFile(lightFinal + QStringLiteral("/index.theme"));
        detail::touchFile(darkFinal + QStringLiteral("/index.theme"));
        detail::updateGtkCache(lightFinal);
        detail::updateGtkCache(darkFinal);
    }

    res.ok = true;
    return res;
}

ClearIconBuilder::Result ClearIconBuilder::ensureThemes(const Options &opts)
{
    const QString dest = resolvedDest(opts);
    const QString lightApps = dest + QLatin1Char('/') + opts.baseName + QStringLiteral("-Clear-Light/apps/192");
    const QString darkApps = dest + QLatin1Char('/') + opts.baseName + QStringLiteral("-Clear-Dark/apps/192");
    if (QFileInfo(lightApps).isDir() && QFileInfo(darkApps).isDir())
        return syncInstalledApps(opts);
    return buildAll(opts);
}
