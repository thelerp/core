#pragma once

#include <QHash>
#include <QString>

class QImage;

namespace FileUtils {

bool isImageSuffix(const QString &suffix);
bool movePath(const QString &source, const QString &target);
bool copyPath(const QString &source, const QString &target);
bool savePngAtomic(const QImage &image, const QString &targetPath, QString *error = nullptr);
QHash<QString, QString> readIniSection(const QString &filePath, const QString &sectionHeader,
                                       Qt::CaseSensitivity cs = Qt::CaseSensitive);

} // namespace FileUtils
