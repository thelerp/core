#include "AtomicFile.h"

#include <QDir>
#include <QFileInfo>
#include <QSaveFile>

AtomicFile::AtomicFile(QObject *parent)
    : QObject(parent) {}

bool AtomicFile::write(const QString &path, const QString &contents)
{
    if (path.isEmpty())
        return false;
    if (!QDir().mkpath(QFileInfo(path).absolutePath()))
        return false;
    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    const QByteArray data = contents.toUtf8();
    return file.open(QIODevice::WriteOnly)
        && file.write(data) == data.size()
        && file.commit();
}
