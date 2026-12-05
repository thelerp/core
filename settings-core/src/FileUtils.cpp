#include "FileUtils.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageWriter>
#include <QSaveFile>
#include <QSet>

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

bool isSameOrDescendant(const QString &srcCanon, const QString &targetPath)
{
    if (srcCanon.isEmpty())
        return false;
    QString probe = QFileInfo(targetPath).absoluteFilePath();
    while (!probe.isEmpty()) {
        const QString canon = QFileInfo(probe).canonicalFilePath();
        if (!canon.isEmpty()) {
            if (canon == srcCanon || srcCanon == QLatin1String("/"))
                return true;
            return canon.startsWith(srcCanon + QLatin1Char('/'));
        }
        const QString parent = QFileInfo(probe).path();
        if (parent == probe)
            break;
        probe = parent;
    }
    return false;
}

} // namespace

namespace FileUtils {

bool isImageSuffix(const QString &suffix)
{
    static const QSet<QString> suffixes = {
        QStringLiteral("jpg"),  QStringLiteral("jpeg"), QStringLiteral("png"),
        QStringLiteral("webp"), QStringLiteral("gif"),  QStringLiteral("bmp"),
        QStringLiteral("tif"),  QStringLiteral("tiff"), QStringLiteral("avif"),
        QStringLiteral("heic"),
    };
    return suffixes.contains(suffix.toLower());
}

bool movePath(const QString &source, const QString &target)
{
    if (source.isEmpty() || target.isEmpty())
        return false;
    const QString cleanSource = QDir::cleanPath(source);
    const QString cleanTarget = QDir::cleanPath(target);
    const QFileInfo info(cleanSource);
    if (!info.exists() && !info.isSymLink())
        return false;

    const QByteArray srcNative = QFile::encodeName(cleanSource);
    const QByteArray dstNative = QFile::encodeName(cleanTarget);

    struct stat dstStat{};
    if (::lstat(dstNative.constData(), &dstStat) == 0 || errno != ENOENT)
        return false;

    if (!info.isSymLink() && info.isDir()) {
        if (isSameOrDescendant(info.canonicalFilePath(), cleanTarget))
            return false;
    }

#ifdef RENAME_NOREPLACE
    if (::renameat2(AT_FDCWD, srcNative.constData(), AT_FDCWD, dstNative.constData(),
                    RENAME_NOREPLACE) == 0) {
        return true;
    }
    if (errno == ENOSYS || errno == EINVAL) {
        if (::lstat(dstNative.constData(), &dstStat) == 0 || errno != ENOENT)
            return false;
        if (::rename(srcNative.constData(), dstNative.constData()) == 0)
            return true;
    }
#else
    if (::rename(srcNative.constData(), dstNative.constData()) == 0)
        return true;
#endif
    if (errno != EXDEV)
        return false;

    // Check symlink before directory: a symlink to a directory must move as a link.
    if (info.isSymLink())
        return QFile::link(info.symLinkTarget(), cleanTarget) && QFile::remove(cleanSource);
    if (info.isDir()) {
        if (!QDir().mkdir(cleanTarget))
            return false;
        const QDir dir(cleanSource);
        const QStringList entries = dir.entryList(QDir::AllEntries | QDir::Hidden
                                                  | QDir::System | QDir::NoDotAndDotDot);
        for (const QString &entry : entries) {
            if (!movePath(dir.filePath(entry), cleanTarget + QLatin1Char('/') + entry))
                return false;
        }
        return QDir(cleanSource).removeRecursively();
    }
    return QFile::copy(cleanSource, cleanTarget) && QFile::remove(cleanSource);
}

bool copyPath(const QString &source, const QString &target)
{
    if (source.isEmpty() || target.isEmpty())
        return false;
    const QString cleanSource = QDir::cleanPath(source);
    const QString cleanTarget = QDir::cleanPath(target);
    const QByteArray srcNative = QFile::encodeName(cleanSource);
    const QByteArray dstNative = QFile::encodeName(cleanTarget);

    struct stat srcStat{};
    if (::lstat(srcNative.constData(), &srcStat) != 0)
        return false;

    struct stat dstStat{};
    if (::lstat(dstNative.constData(), &dstStat) == 0 || errno != ENOENT)
        return false;

    if (S_ISLNK(srcStat.st_mode)) {
        qsizetype cap = srcStat.st_size > 0 ? static_cast<qsizetype>(srcStat.st_size) + 1 : 256;
        QByteArray linkBuf(cap, '\0');
        for (;;) {
            const ssize_t len = ::readlink(srcNative.constData(), linkBuf.data(),
                                           static_cast<size_t>(linkBuf.size()));
            if (len < 0)
                return false;
            if (len < linkBuf.size()) {
                linkBuf.truncate(static_cast<qsizetype>(len));
                break;
            }
            linkBuf.resize(linkBuf.size() * 2);
        }
        return ::symlink(linkBuf.constData(), dstNative.constData()) == 0;
    }

    if (S_ISDIR(srcStat.st_mode)) {
        if (isSameOrDescendant(QFileInfo(cleanSource).canonicalFilePath(), cleanTarget))
            return false;
        if (!QDir().mkdir(cleanTarget))
            return false;
        ::chmod(dstNative.constData(), srcStat.st_mode & 07777);
        const QDir dir(cleanSource);
        const QStringList entries = dir.entryList(QDir::AllEntries | QDir::Hidden
                                                  | QDir::System | QDir::NoDotAndDotDot);
        for (const QString &entry : entries) {
            if (!copyPath(dir.filePath(entry), cleanTarget + QLatin1Char('/') + entry))
                return false;
        }
        return true;
    }

    return QFile::copy(cleanSource, cleanTarget);
}

bool savePngAtomic(const QImage &image, const QString &targetPath, QString *error)
{
    const QString dir = QFileInfo(targetPath).absolutePath();
    if (!QDir().mkpath(dir)) {
        if (error)
            *error = QStringLiteral("cannot create dir: %1").arg(dir);
        return false;
    }

    QSaveFile out(targetPath);
    out.setDirectWriteFallback(false);
    if (!out.open(QIODevice::WriteOnly)) {
        if (error)
            *error = out.errorString();
        return false;
    }

    QImageWriter writer(&out, QByteArrayLiteral("png"));
    if (!writer.write(image)) {
        const QString msg = writer.errorString();
        out.cancelWriting();
        if (error)
            *error = msg;
        return false;
    }
    if (!out.commit()) {
        if (error)
            *error = out.errorString();
        return false;
    }
    return true;
}

QHash<QString, QString> readIniSection(const QString &filePath, const QString &sectionHeader,
                                       Qt::CaseSensitivity cs)
{
    QHash<QString, QString> keys;
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return keys;

    bool inSection = false;
    while (!file.atEnd()) {
        const QString line = QString::fromUtf8(file.readLine()).trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        if (line.startsWith(QLatin1Char('['))) {
            inSection = line.compare(sectionHeader, cs) == 0;
            continue;
        }
        if (!inSection)
            continue;
        const int eq = line.indexOf(QLatin1Char('='));
        if (eq > 0) {
            QString key = line.left(eq).trimmed();
            if (cs == Qt::CaseInsensitive)
                key = key.toLower();
            keys.insert(key, line.mid(eq + 1).trimmed());
        }
    }
    return keys;
}

} // namespace FileUtils
