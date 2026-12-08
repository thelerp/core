#include "Json.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QJsonValue>
#include <QSaveFile>
#include <QStringList>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SettingsCore {
namespace {

QString formatMaxSizeError(qint64 maxBytes)
{
    constexpr qint64 kMiB = 1024 * 1024;
    if (maxBytes > 0 && (maxBytes % kMiB) == 0)
        return QStringLiteral("file exceeds maximum size of %1 MiB").arg(maxBytes / kMiB);
    return QStringLiteral("file exceeds maximum size of %1 bytes").arg(maxBytes);
}

QString encodeScalar(const QJsonValue &value)
{
    const QByteArray wrapped =
        QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact);
    // Strip the surrounding [...] from the single-element array.
    return QString::fromUtf8(wrapped.mid(1, wrapped.size() - 2));
}

void writeValue(QString &out, const QJsonValue &value, int indent, int level);

void writeObject(QString &out, const QJsonObject &object, int indent, int level)
{
    if (object.isEmpty()) {
        out += QLatin1String("{}");
        return;
    }

    out += QLatin1String("{\n");
    const QString pad(qsizetype(indent) * (level + 1), QLatin1Char(' '));
    const QStringList keys = object.keys();
    for (int i = 0; i < keys.size(); ++i) {
        out += pad;
        out += encodeScalar(keys.at(i));
        out += QLatin1String(": ");
        writeValue(out, object.value(keys.at(i)), indent, level + 1);
        if (i + 1 < keys.size())
            out += QLatin1Char(',');
        out += QLatin1Char('\n');
    }

    out += QString(qsizetype(indent) * level, QLatin1Char(' '));
    out += QLatin1Char('}');
}

void writeArray(QString &out, const QJsonArray &array, int indent, int level)
{
    if (array.isEmpty()) {
        out += QLatin1String("[]");
        return;
    }

    out += QLatin1String("[\n");
    const QString pad(qsizetype(indent) * (level + 1), QLatin1Char(' '));
    for (int i = 0; i < array.size(); ++i) {
        out += pad;
        writeValue(out, array.at(i), indent, level + 1);
        if (i + 1 < array.size())
            out += QLatin1Char(',');
        out += QLatin1Char('\n');
    }

    out += QString(qsizetype(indent) * level, QLatin1Char(' '));
    out += QLatin1Char(']');
}

void writeValue(QString &out, const QJsonValue &value, int indent, int level)
{
    if (value.isObject())
        writeObject(out, value.toObject(), indent, level);
    else if (value.isArray())
        writeArray(out, value.toArray(), indent, level);
    else
        out += encodeScalar(value);
}

} // namespace

bool readBoundedRegularFile(const QString &path, qint64 maxBytes, bool noFollow,
                            QByteArray *out, QString *error, bool *existsOut)
{
    if (out)
        out->clear();
    if (error)
        error->clear();
    if (existsOut)
        *existsOut = false;

    if (maxBytes < 0) {
        if (error)
            *error = QStringLiteral("invalid maximum file size");
        return false;
    }

    const QByteArray encoded = QFile::encodeName(path);
    int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
    if (noFollow)
        flags |= O_NOFOLLOW;

    int fd = -1;
    do {
        fd = ::open(encoded.constData(), flags);
    } while (fd < 0 && errno == EINTR);

    if (fd < 0) {
        const int err = errno;
        if (err == ENOENT || err == ENOTDIR)
            return false;
        if (existsOut)
            *existsOut = true;
        if (error)
            *error = QString::fromLocal8Bit(std::strerror(err));
        return false;
    }

    if (existsOut)
        *existsOut = true;

    struct stat st;
    if (::fstat(fd, &st) != 0) {
        const int err = errno;
        ::close(fd);
        if (error)
            *error = QString::fromLocal8Bit(std::strerror(err));
        return false;
    }

    if (!S_ISREG(st.st_mode)) {
        ::close(fd);
        if (error)
            *error = QStringLiteral("not a regular file");
        return false;
    }

    if (st.st_size > maxBytes) {
        ::close(fd);
        if (error)
            *error = formatMaxSizeError(maxBytes);
        return false;
    }

    QByteArray data;
    if (st.st_size > 0)
        data.reserve(static_cast<qsizetype>(st.st_size));

    char buf[16384];
    while (data.size() <= maxBytes) {
        const qsizetype remaining = static_cast<qsizetype>(maxBytes + 1) - data.size();
        const size_t toRead = static_cast<size_t>(
            std::min<qsizetype>(remaining, static_cast<qsizetype>(sizeof(buf))));
        ssize_t n = 0;
        do {
            n = ::read(fd, buf, toRead);
        } while (n < 0 && errno == EINTR);

        if (n < 0) {
            const int err = errno;
            ::close(fd);
            if (error)
                *error = QString::fromLocal8Bit(std::strerror(err));
            return false;
        }
        if (n == 0)
            break;
        data.append(buf, static_cast<qsizetype>(n));
    }
    ::close(fd);

    if (data.size() > maxBytes) {
        if (error)
            *error = formatMaxSizeError(maxBytes);
        return false;
    }

    if (out)
        *out = std::move(data);
    return true;
}

QString toJson(const QJsonObject &object, int indent)
{
    QString out;
    writeObject(out, object, indent < 0 ? 0 : indent, 0);
    out += QLatin1Char('\n');
    return out;
}

bool readJsonObject(const QString &filePath, QJsonObject *object, QString *error)
{
    *object = QJsonObject();
    error->clear();

    QByteArray bytes;
    if (!readBoundedRegularFile(filePath, kMaxConfigFileBytes, false, &bytes, error))
        return false;

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        *error = QStringLiteral("%1 at offset %2")
                     .arg(parseError.errorString())
                     .arg(parseError.offset);
        return false;
    }
    if (!document.isObject()) {
        *error = QStringLiteral("top-level JSON value is not an object");
        return false;
    }

    *object = document.object();
    return true;
}

bool writeJsonObject(const QString &filePath, const QJsonObject &object,
                     QString *error, QByteArray *writtenBytes)
{
    error->clear();

    const QString dir = QFileInfo(filePath).absolutePath();
    if (!QDir().mkpath(dir)) {
        *error = QStringLiteral("cannot create %1").arg(dir);
        return false;
    }

    const QByteArray bytes = toJson(object).toUtf8();
    QSaveFile file(filePath);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly)) {
        *error = file.errorString();
        return false;
    }
    if (file.write(bytes) != bytes.size()) {
        *error = file.errorString();
        file.cancelWriting();
        return false;
    }
    if (!file.commit()) {
        *error = file.errorString();
        return false;
    }

    if (writtenBytes)
        *writtenBytes = bytes;
    return true;
}

QString nearestExistingDir(const QString &filePath)
{
    QString dir = QFileInfo(filePath).absolutePath();
    while (!dir.isEmpty() && !QFileInfo::exists(dir)) {
        const QString parent = QFileInfo(dir).absolutePath();
        if (parent == dir)
            break;
        dir = parent;
    }
    return (!dir.isEmpty() && QFileInfo(dir).isDir()) ? dir : QString();
}

} // namespace SettingsCore
