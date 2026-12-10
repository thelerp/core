#pragma once

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QSaveFile>
#include <QString>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <functional>
#include <optional>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

namespace LerpPosix {

inline bool hasParentTraversalSegment(const QString &path)
{
    return path.split(QLatin1Char('/'), Qt::SkipEmptyParts).contains(QStringLiteral(".."));
}

inline int openDirNoFollow(const QString &path)
{
    if (path.isEmpty() || path.contains(QChar::Null))
        return -1;
    const QByteArray native = QFile::encodeName(QDir::cleanPath(path));
    int fd = -1;
    do {
        fd = ::open(native.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

inline int openDirNoFollow(int parentFd, const char *name)
{
    if (parentFd < 0 || !name || name[0] == '\0')
        return -1;
    int fd = -1;
    do {
        fd = ::openat(parentFd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

// Create or tighten a directory owned by the effective UID without following symlinks.
inline bool ensureOwnedDir(const QString &path, mode_t mode)
{
    if (path.isEmpty() || path.contains(QChar::Null))
        return false;
    if (!QDir::isAbsolutePath(path) || hasParentTraversalSegment(path))
        return false;

    const QString cleaned = QDir::cleanPath(path);
    if (cleaned.isEmpty() || cleaned == QLatin1String("/"))
        return false;

    const QString parent = QFileInfo(cleaned).path();
    if (!parent.isEmpty() && parent != cleaned) {
        if (!QDir().mkpath(parent))
            return false;
    }

    const mode_t dirMode = static_cast<mode_t>(mode & 0777);
    const QByteArray native = QFile::encodeName(cleaned);
    if (::mkdir(native.constData(), dirMode) != 0 && errno != EEXIST)
        return false;

    const int fd = openDirNoFollow(cleaned);
    if (fd < 0)
        return false;

    struct stat st{};
    const bool ok = (::fstat(fd, &st) == 0)
        && S_ISDIR(st.st_mode)
        && st.st_uid == ::geteuid()
        && (::fchmod(fd, dirMode) == 0);
    ::close(fd);
    return ok;
}

inline bool procDirOwnedByEffectiveUid(pid_t pid)
{
    if (pid <= 0)
        return false;
    const QString path = QStringLiteral("/proc/") + QString::number(static_cast<qint64>(pid));
    const QByteArray native = QFile::encodeName(path);
    struct stat st{};
    return ::lstat(native.constData(), &st) == 0
        && S_ISDIR(st.st_mode)
        && st.st_uid == ::geteuid();
}

// Signal a process owned by the effective UID via pidfd to avoid PID-reuse races,
// falling back to kill() when pidfd syscalls are unavailable or disallowed.
inline bool sendSignalViaPidfd(pid_t pid, int sig,
                               const std::function<bool()> &verifyAfterOpen = {})
{
    if (pid <= 1 || pid == ::getpid())
        return false;
    if (!procDirOwnedByEffectiveUid(pid))
        return false;

#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
    long pidfdLong = -1;
    do {
        pidfdLong = ::syscall(SYS_pidfd_open, pid, 0U);
    } while (pidfdLong < 0 && errno == EINTR);

    if (pidfdLong >= 0) {
        const int pidfd = static_cast<int>(pidfdLong);
        const bool verified = procDirOwnedByEffectiveUid(pid)
            && (!verifyAfterOpen || verifyAfterOpen());
        if (!verified) {
            ::close(pidfd);
            return false;
        }

        long ret = -1;
        do {
            ret = ::syscall(SYS_pidfd_send_signal, pidfd, sig, nullptr, 0U);
        } while (ret < 0 && errno == EINTR);
        const int savedErrno = errno;
        ::close(pidfd);

        if (ret == 0)
            return true;
        if (savedErrno != ENOSYS && savedErrno != EPERM)
            return false;
    } else if (errno != ENOSYS && errno != EPERM) {
        return false;
    }
#endif

    if (!procDirOwnedByEffectiveUid(pid) || (verifyAfterOpen && !verifyAfterOpen()))
        return false;
    return ::kill(pid, sig) == 0;
}

inline QString xdgDir(const char *envVar, const QString &homeSuffix)
{
    const QString fromEnv = qEnvironmentVariable(envVar).trimmed();
    if (!fromEnv.isEmpty() && QDir::isAbsolutePath(fromEnv))
        return QDir::cleanPath(fromEnv);
    return QDir::cleanPath(QDir::homePath() + QLatin1Char('/') + homeSuffix);
}

inline bool isOwnedSocketFile(const QString &path)
{
    if (path.isEmpty() || path.contains(QChar::Null))
        return false;
    const QByteArray native = QFile::encodeName(path);
    struct stat st{};
    return ::lstat(native.constData(), &st) == 0
        && S_ISSOCK(st.st_mode)
        && st.st_uid == ::geteuid();
}

// Read a regular file with bounded size without blocking on FIFOs.
inline std::optional<QByteArray> readFileBounded(const QString &path,
                                                 qsizetype maxBytes,
                                                 bool followSymlinks = false,
                                                 bool requireEffectiveUid = false)
{
    if (path.isEmpty() || path.contains(QChar::Null) || maxBytes <= 0)
        return std::nullopt;
    const QByteArray native = QFile::encodeName(path);
    const int flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC | (followSymlinks ? 0 : O_NOFOLLOW);
    int fd = -1;
    do {
        fd = ::open(native.constData(), flags);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
        return std::nullopt;

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)
        || (requireEffectiveUid && st.st_uid != ::geteuid())) {
        ::close(fd);
        return std::nullopt;
    }

    QByteArray out;
    if (st.st_size > 0)
        out.reserve(static_cast<qsizetype>(std::min<off_t>(st.st_size, static_cast<off_t>(maxBytes))));

    char buf[4096];
    while (out.size() < maxBytes) {
        const size_t chunk = static_cast<size_t>(std::min<qsizetype>(sizeof(buf), maxBytes - out.size()));
        ssize_t n = -1;
        do {
            n = ::read(fd, buf, chunk);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            ::close(fd);
            return std::nullopt;
        }
        if (n == 0)
            break;
        out.append(buf, static_cast<qsizetype>(n));
    }
    ::close(fd);
    return out;
}

// Read a regular file without following symlinks or blocking on FIFOs, capped at maxBytes.
inline std::optional<QByteArray> readFileBoundedNoFollow(const QString &path,
                                                         qsizetype maxBytes,
                                                         bool requireEffectiveUid = false)
{
    return readFileBounded(path, maxBytes, false, requireEffectiveUid);
}

// Atomically write a regular file inside a UID-owned directory without following symlinks.
inline bool writeAtomicFile(const QString &path,
                            const QByteArray &data,
                            mode_t dirMode,
                            QFileDevice::Permissions filePerms)
{
    if (path.isEmpty() || path.contains(QChar::Null)
        || !QDir::isAbsolutePath(path) || hasParentTraversalSegment(path)) {
        return false;
    }
    const QString cleaned = QDir::cleanPath(path);
    const QString dirPath = QFileInfo(cleaned).path();
    if (!ensureOwnedDir(dirPath, dirMode))
        return false;

    const QByteArray native = QFile::encodeName(cleaned);
    struct stat st{};
    if (::lstat(native.constData(), &st) == 0) {
        if (!S_ISREG(st.st_mode) || st.st_uid != ::geteuid())
            return false;
    } else if (errno != ENOENT) {
        return false;
    }

    QSaveFile save(cleaned);
    save.setDirectWriteFallback(false);
    if (!save.open(QIODevice::WriteOnly))
        return false;
    if (!save.setPermissions(filePerms) || save.write(data) != data.size()) {
        save.cancelWriting();
        return false;
    }
    return save.commit();
}

} // namespace LerpPosix
