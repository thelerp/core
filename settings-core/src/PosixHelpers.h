#pragma once

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QString>

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <functional>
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

} // namespace LerpPosix
