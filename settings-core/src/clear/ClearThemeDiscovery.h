#pragma once

#include <QSet>
#include <QString>

#include <vector>

namespace ClearIconBuilder::detail {

struct IconTask
{
    QString srcPath;
    QString outLight;
    QString outDark;
    bool isSvg = false;
    bool normalize = false;
};

struct SymlinkSpec
{
    QString linkName;
    QString targetName;
};

QString findBaseTheme(const QString &baseName, const QString &variant, const QString &explicitPath = QString());
bool excludedAppStem(const QString &stem);
QSet<QString> installedAppIconNames();
bool findAppIconSource(const QString &name, const QString &darkThemeDir, QString &outPath, bool &outIsSvg);
void collectBaseTasks(const QString &baseDir, const QString &lightRoot, const QString &darkRoot,
                      std::vector<IconTask> &tasks, std::vector<SymlinkSpec> &symlinks, QSet<QString> &seenStems);
void collectAppTasks(QSet<QString> &existingApps, const QString &lightRoot, const QString &darkRoot,
                     const QString &darkThemeDir, std::vector<IconTask> &tasks);
void writeIndexTheme(const QString &path, const QString &name, const QString &mode, const QString &base,
                     const QString &inherits);
void updateGtkCache(const QString &themeDir);
void touchFile(const QString &path);

} // namespace ClearIconBuilder::detail
