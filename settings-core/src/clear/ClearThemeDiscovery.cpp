#include "clear/ClearThemeDiscovery.h"

#include "FileUtils.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSaveFile>
#include <QStandardPaths>

#include <utility>

namespace ClearIconBuilder::detail {

QString findBaseTheme(const QString &baseName, const QString &variant, const QString &explicitPath)
{
    if (!explicitPath.isEmpty())
        return QFileInfo(explicitPath).isDir() ? explicitPath : QString();
    const QString theme = baseName + QLatin1Char('-') + variant;
    const QString home = QDir::homePath();
    for (const QString &root : {
             home + QStringLiteral("/.local/share/icons"),
             home + QStringLiteral("/.icons"),
             QStringLiteral("/usr/share/icons"),
         }) {
        const QString cand = root + QLatin1Char('/') + theme;
        if (QFileInfo(cand).isDir())
            return cand;
    }
    return QString();
}

bool excludedAppStem(const QString &stem)
{
    return stem.isEmpty() || stem.startsWith(QLatin1String("folder")) ||
           stem.startsWith(QLatin1String("user-trash")) || stem.endsWith(QLatin1String("-symbolic"));
}

QSet<QString> installedAppIconNames()
{
    const QString home = QDir::homePath();
    const QStringList appDirs{
        home + QStringLiteral("/.local/share/applications"),
        QStringLiteral("/usr/share/applications"),
        home + QStringLiteral("/.local/share/flatpak/exports/share/applications"),
        QStringLiteral("/var/lib/flatpak/exports/share/applications"),
        QStringLiteral("/var/lib/snapd/desktop/applications"),
    };

    QSet<QString> names;
    for (const QString &dirPath : appDirs) {
        QDir dir(dirPath);
        if (!dir.exists())
            continue;
        const QStringList files = dir.entryList({QStringLiteral("*.desktop")}, QDir::Files | QDir::Readable);
        for (const QString &fn : files) {
            const QString icon = FileUtils::readIniSection(dir.filePath(fn), QStringLiteral("[Desktop Entry]"))
                                     .value(QStringLiteral("Icon"))
                                     .trimmed();
            if (!icon.isEmpty() && !icon.contains(QLatin1Char('/')) && !excludedAppStem(icon))
                names.insert(icon);
        }
    }
    return names;
}

bool findAppIconSource(const QString &name, const QString &darkThemeDir, QString &outPath, bool &outIsSvg)
{
    const QString home = QDir::homePath();
    const QStringList hicolorRoots{
        home + QStringLiteral("/.local/share/icons/hicolor"),
        home + QStringLiteral("/.local/share/flatpak/exports/share/icons/hicolor"),
        QStringLiteral("/var/lib/flatpak/exports/share/icons/hicolor"),
        QStringLiteral("/usr/share/icons/hicolor"),
    };
    const QStringList pixmapDirs{
        QStringLiteral("/usr/share/pixmaps"),
        home + QStringLiteral("/.local/share/pixmaps"),
    };

    for (const QString &root : hicolorRoots) {
        const QString p = root + QStringLiteral("/scalable/apps/") + name + QStringLiteral(".svg");
        if (QFileInfo(p).isFile()) {
            outPath = p;
            outIsSvg = true;
            return true;
        }
    }
    for (const QString &pdir : pixmapDirs) {
        const QString p = pdir + QLatin1Char('/') + name + QStringLiteral(".svg");
        if (QFileInfo(p).isFile()) {
            outPath = p;
            outIsSvg = true;
            return true;
        }
    }
    if (!darkThemeDir.isEmpty()) {
        const QString p = darkThemeDir + QStringLiteral("/apps/scalable/") + name + QStringLiteral(".svg");
        if (QFileInfo(p).isFile()) {
            outPath = p;
            outIsSvg = true;
            return true;
        }
    }

    for (const QLatin1String sz : {QLatin1String("512x512"), QLatin1String("256x256"), QLatin1String("192x192"),
                                   QLatin1String("128x128"), QLatin1String("96x96"), QLatin1String("64x64"),
                                   QLatin1String("48x48"), QLatin1String("scalable")}) {
        for (const QString &root : hicolorRoots) {
            const QString p = root + QLatin1Char('/') + sz + QStringLiteral("/apps/") + name + QStringLiteral(".png");
            if (QFileInfo(p).isFile()) {
                outPath = p;
                outIsSvg = false;
                return true;
            }
        }
    }
    for (const QString &pdir : pixmapDirs) {
        const QString p = pdir + QLatin1Char('/') + name + QStringLiteral(".png");
        if (QFileInfo(p).isFile()) {
            outPath = p;
            outIsSvg = false;
            return true;
        }
    }
    for (const QLatin1String sz : {QLatin1String("64"), QLatin1String("48"), QLatin1String("32")}) {
        const QString p = QStringLiteral("/usr/share/icons/breeze/apps/") + sz + QLatin1Char('/') + name + QStringLiteral(".svg");
        if (QFileInfo(p).isFile()) {
            outPath = p;
            outIsSvg = true;
            return true;
        }
    }
    return false;
}

void collectBaseTasks(const QString &baseDir, const QString &lightRoot, const QString &darkRoot,
                      std::vector<IconTask> &tasks, std::vector<SymlinkSpec> &symlinks, QSet<QString> &seenStems)
{
    const QDir scalable(baseDir + QStringLiteral("/apps/scalable"));
    if (scalable.exists()) {
        const QFileInfoList entries = scalable.entryInfoList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo &fi : entries) {
            if (fi.suffix().compare(QLatin1String("svg"), Qt::CaseInsensitive) != 0)
                continue;
            const QString stem = fi.completeBaseName();
            if (excludedAppStem(stem))
                continue;
            if (fi.isSymLink()) {
                const QString resolved = fi.canonicalFilePath();
                if (resolved.isEmpty())
                    continue;
                const QString targetStem = QFileInfo(resolved).completeBaseName();
                if (targetStem != stem && !excludedAppStem(targetStem)) {
                    symlinks.push_back({stem + QStringLiteral(".png"), targetStem + QStringLiteral(".png")});
                    seenStems.insert(stem);
                }
                continue;
            }
            seenStems.insert(stem);
            tasks.push_back({
                fi.absoluteFilePath(),
                lightRoot + QStringLiteral("/apps/192/") + stem + QStringLiteral(".png"),
                darkRoot + QStringLiteral("/apps/192/") + stem + QStringLiteral(".png"),
                true,
                false,
            });
        }
    }

    for (const QLatin1String sz : {QLatin1String("512"), QLatin1String("256"), QLatin1String("128"),
                                   QLatin1String("96"), QLatin1String("64"), QLatin1String("48"), QLatin1String("32")}) {
        const QDir sdir(baseDir + QStringLiteral("/apps/") + sz);
        if (!sdir.exists())
            continue;
        const QFileInfoList entries = sdir.entryInfoList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo &fi : entries) {
            if (fi.isSymLink() || fi.suffix().compare(QLatin1String("png"), Qt::CaseInsensitive) != 0)
                continue;
            const QString stem = fi.completeBaseName();
            if (seenStems.contains(stem) || excludedAppStem(stem))
                continue;
            seenStems.insert(stem);
            tasks.push_back({
                fi.absoluteFilePath(),
                lightRoot + QStringLiteral("/apps/192/") + stem + QStringLiteral(".png"),
                darkRoot + QStringLiteral("/apps/192/") + stem + QStringLiteral(".png"),
                false,
                false,
            });
        }
    }
}

void collectAppTasks(QSet<QString> &existingApps, const QString &lightRoot, const QString &darkRoot,
                     const QString &darkThemeDir, std::vector<IconTask> &tasks)
{
    QStringList names = installedAppIconNames().values();
    names.sort();
    for (const QString &name : std::as_const(names)) {
        if (existingApps.contains(name))
            continue;
        QString srcPath;
        bool isSvg = false;
        if (!findAppIconSource(name, darkThemeDir, srcPath, isSvg))
            continue;
        tasks.push_back({
            srcPath,
            lightRoot + QStringLiteral("/apps/192/") + name + QStringLiteral(".png"),
            darkRoot + QStringLiteral("/apps/192/") + name + QStringLiteral(".png"),
            isSvg,
            true,
        });
        existingApps.insert(name);
    }
}

void writeIndexTheme(const QString &path, const QString &name, const QString &mode, const QString &base,
                     const QString &inherits)
{
    const QString text = QStringLiteral(
                             "[Icon Theme]\n"
                             "Name=%1\n"
                             "Comment=Clear (%2) app icons built from %3\n"
                             "Inherits=%4\n"
                             "Example=folder\n\n"
                             "DisplayDepth=32\n"
                             "DesktopDefault=48\n"
                             "DesktopSizes=16,22,32,48,64,96,128,256\n"
                             "PanelDefault=48\n"
                             "PanelSizes=16,22,32,48,64,96,128,256\n"
                             "FollowsColorScheme=true\n"
                             "KDE-Extensions=.png,.svg\n\n"
                             "Directories=apps/192\n"
                             "ScaledDirectories=apps@2x/192\n\n"
                             "[apps/192]\n"
                             "Size=192\n"
                             "Context=Applications\n"
                             "Type=Scalable\n"
                             "MinSize=16\n"
                             "MaxSize=512\n\n"
                             "[apps@2x/192]\n"
                             "Size=192\n"
                             "Scale=2\n"
                             "Context=Applications\n"
                             "Type=Scalable\n"
                             "MinSize=16\n"
                             "MaxSize=512\n")
                             .arg(name, mode, base, inherits);
    QSaveFile f(path);
    if (f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        f.write(text.toUtf8());
        f.commit();
    }
}

void updateGtkCache(const QString &themeDir)
{
    const QString bin = QStandardPaths::findExecutable(QStringLiteral("gtk-update-icon-cache"));
    if (bin.isEmpty())
        return;
    QProcess proc;
    proc.setStandardOutputFile(QProcess::nullDevice());
    proc.setStandardErrorFile(QProcess::nullDevice());
    proc.start(bin, {QStringLiteral("-f"), QStringLiteral("-t"), themeDir});
    proc.waitForFinished(15000);
}

void touchFile(const QString &path)
{
    QFile f(path);
    if (f.open(QIODevice::ReadWrite | QIODevice::ExistingOnly)) {
        f.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
        f.close();
    }
}

} // namespace ClearIconBuilder::detail
