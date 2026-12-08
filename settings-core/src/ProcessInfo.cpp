#include "ProcessInfo.h"
#include "PosixHelpers.h"

#include <QByteArray>
#include <QFile>
#include <QMetaType>

#include <cerrno>
#include <cmath>
#include <csignal>
#include <fcntl.h>
#include <limits>
#include <unistd.h>

namespace {

qint64 systemPageSize()
{
    static const qint64 pageSize = []() -> qint64 {
        const long v = ::sysconf(_SC_PAGESIZE);
        return v > 0 ? static_cast<qint64>(v) : 4096;
    }();
    return pageSize;
}

bool parseSecondUnsigned(const char *data, qsizetype len, quint64 *out)
{
    qsizetype i = 0;
    auto isSpace = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r';
    };

    while (i < len && isSpace(data[i]))
        ++i;
    if (i >= len || data[i] < '0' || data[i] > '9')
        return false;
    while (i < len && data[i] >= '0' && data[i] <= '9')
        ++i;
    if (i >= len || !isSpace(data[i]))
        return false;
    while (i < len && isSpace(data[i]))
        ++i;
    if (i >= len || data[i] < '0' || data[i] > '9')
        return false;

    quint64 value = 0;
    while (i < len && data[i] >= '0' && data[i] <= '9') {
        const quint64 digit = static_cast<quint64>(data[i] - '0');
        if (value > (std::numeric_limits<quint64>::max() - digit) / 10)
            return false;
        value = value * 10 + digit;
        ++i;
    }
    if (i < len && !isSpace(data[i]))
        return false;
    *out = value;
    return true;
}

qint64 variantToPid(const QVariant &v)
{
    if (v.typeId() == QMetaType::Double || v.typeId() == QMetaType::Float) {
        const double d = v.toDouble();
        if (!std::isfinite(d) || d <= 0.0 || std::floor(d) != d)
            return -1;
        return static_cast<qint64>(d);
    }
    bool ok = false;
    const qint64 pid = v.toLongLong(&ok);
    return (ok && pid > 0) ? pid : -1;
}

} // namespace

ProcessInfo::ProcessInfo(QObject *parent)
    : QObject(parent)
{
}

qint64 ProcessInfo::readRssKiB(qint64 pid, const QString &procRoot)
{
    if (pid <= 0 || procRoot.isEmpty())
        return -1;

    const QString path = procRoot + QLatin1Char('/') + QString::number(pid)
        + QStringLiteral("/statm");
    const QByteArray native = QFile::encodeName(path);

    int fd = -1;
    do {
        fd = ::open(native.constData(), O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
        return -1;

    char buf[256];
    ssize_t n = 0;
    do {
        n = ::read(fd, buf, sizeof(buf));
    } while (n < 0 && errno == EINTR);
    ::close(fd);
    if (n <= 0)
        return -1;

    quint64 residentPages = 0;
    if (!parseSecondUnsigned(buf, static_cast<qsizetype>(n), &residentPages))
        return -1;

    const quint64 pageSize = static_cast<quint64>(systemPageSize());
    if (residentPages > std::numeric_limits<quint64>::max() / pageSize)
        return -1;
    return static_cast<qint64>((residentPages * pageSize) / 1024ULL);
}

QVariantMap ProcessInfo::rssKiBFromRoot(const QVariantList &pids, const QString &procRoot)
{
    QVariantMap out;
    for (const QVariant &entry : pids) {
        const qint64 pid = variantToPid(entry);
        if (pid <= 0)
            continue;
        const QString key = QString::number(pid);
        if (out.contains(key))
            continue;
        const qint64 kib = readRssKiB(pid, procRoot);
        if (kib >= 0)
            out.insert(key, kib);
    }
    return out;
}

QVariantMap ProcessInfo::rssKiB(const QVariantList &pids) const
{
    return rssKiBFromRoot(pids, QStringLiteral("/proc"));
}

bool ProcessInfo::terminatePid(qint64 pid, bool force) const
{
    if (pid <= 1 || pid > static_cast<qint64>(std::numeric_limits<pid_t>::max()))
        return false;

    const pid_t targetPid = static_cast<pid_t>(pid);
    if (targetPid == ::getpid())
        return false;

    const int sig = force ? SIGKILL : SIGTERM;
    return LerpPosix::sendSignalViaPidfd(targetPid, sig);
}
