#include "Trash.h"

#include "FileUtils.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

Trash::Trash(QObject *parent)
    : QObject(parent)
{
    m_root = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
        + QStringLiteral("/Trash");
    m_files = m_root + QStringLiteral("/files");
    m_info = m_root + QStringLiteral("/info");
    QDir().mkpath(m_files);
    QDir().mkpath(m_info);

    m_watcher = new QFileSystemWatcher(this);
    m_debounce = new QTimer(this);
    m_debounce->setSingleShot(true);
    m_debounce->setInterval(60);
    connect(m_debounce, &QTimer::timeout, this, [this] {
        update();
        if (!m_watcher->directories().contains(m_files))
            m_watcher->addPath(m_files);
    });
    connect(m_watcher, &QFileSystemWatcher::directoryChanged, this,
            [this] { m_debounce->start(); });
    m_watcher->addPath(m_files);
    update();
}

void Trash::refresh() { update(); }

void Trash::update()
{
    const bool full = !QDir(m_files)
        .entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)
        .isEmpty();
    if (full == m_full)
        return;
    m_full = full;
    emit changed();
}

QString Trash::reserveInfo(const QString &base, const QString &source)
{
    const QByteArray encoded = QUrl::toPercentEncoding(source, "/");
    const QString date = QDateTime::currentDateTime().toString(
        QStringLiteral("yyyy-MM-ddTHH:mm:ss"));
    const QByteArray contents = "[Trash Info]\nPath=" + encoded
        + "\nDeletionDate=" + date.toUtf8() + "\n";

    QString name = base;
    for (int number = 1; number <= 100000; ++number) {
        const QString dest = m_files + QLatin1Char('/') + name;
        const QFileInfo destInfo(dest);
        if (!destInfo.exists() && !destInfo.isSymLink()) {
            const QString infoPath = m_info + QLatin1Char('/') + name
                + QStringLiteral(".trashinfo");
            const QByteArray native = QFile::encodeName(infoPath);
            const int fd = ::open(native.constData(),
                                  O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            if (fd >= 0) {
                qsizetype written = 0;
                bool writeOk = true;
                while (written < contents.size()) {
                    const ssize_t n = ::write(fd, contents.constData() + written,
                                              static_cast<size_t>(contents.size() - written));
                    if (n < 0) {
                        if (errno == EINTR)
                            continue;
                        writeOk = false;
                        break;
                    }
                    written += n;
                }
                const bool closeOk = (::close(fd) == 0);
                if (writeOk && closeOk)
                    return name;
                ::unlink(native.constData());
                return {};
            }
            if (errno != EEXIST)
                return {};
        }
        name = base + QLatin1Char('.') + QString::number(number);
    }
    return {};
}

bool Trash::trash(const QStringList &paths)
{
    if (paths.isEmpty())
        return true;
    QDir().mkpath(m_files);
    QDir().mkpath(m_info);
    for (const QString &path : paths) {
        QString cleaned = path;
        while (cleaned.size() > 1 && cleaned.endsWith(QLatin1Char('/')))
            cleaned.chop(1);
        if (cleaned.isEmpty() || cleaned == QLatin1String("/"))
            return false;
        const QFileInfo info(cleaned);
        if (!info.exists() && !info.isSymLink())
            return false;
        const QString src = info.absoluteFilePath();
        const QString base = info.fileName();
        if (base.isEmpty() || base == QLatin1String(".") || base == QLatin1String(".."))
            return false;
        const QString name = reserveInfo(base, src);
        if (name.isEmpty()) {
            update();
            return false;
        }
        const QString dest = m_files + QLatin1Char('/') + name;
        if (!FileUtils::movePath(src, dest)) {
            QFile::remove(m_info + QLatin1Char('/') + name + QStringLiteral(".trashinfo"));
            update();
            return false;
        }
    }
    update();
    return true;
}

bool Trash::empty()
{
    m_watcher->removePath(m_files);
    QDir files(m_files);
    QDir info(m_info);
    bool ok = true;
    if (files.exists() && !files.removeRecursively())
        ok = false;
    if (info.exists() && !info.removeRecursively())
        ok = false;
    QDir().mkpath(m_files);
    QDir().mkpath(m_info);
    m_watcher->addPath(m_files);
    update();
    return ok;
}
