#include "PathInfo.h"

#include "FileUtils.h"

#include <QColor>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QMimeDatabase>
#include <QMimeType>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QTimer>
#include <QtEndian>

#include <algorithm>
#include <fcntl.h>
#include <limits>
#include <pwd.h>
#include <sys/stat.h>
#include <zlib.h>

namespace {

constexpr int kLargeSize = 256;
constexpr int kMaxRunning = 2;
constexpr int kTimeoutMs = 20000;
constexpr qsizetype kMaxInflatedBytes = 16 * 1024 * 1024;

const char *const kSizeDirs[] = {"xx-large", "x-large", "large", "normal"};

QString cacheRoot()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation)
           + QStringLiteral("/thumbnails");
}

QString mtimeString(const QFileInfo &fi)
{
    return QString::number(fi.lastModified().toSecsSinceEpoch());
}

QByteArray inflateZlib(const QByteArray &z)
{
    if (z.isEmpty() || static_cast<quint64>(z.size()) > std::numeric_limits<uInt>::max())
        return {};

    z_stream strm{};
    strm.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(z.constData()));
    strm.avail_in = static_cast<uInt>(z.size());
    if (inflateInit(&strm) != Z_OK)
        return {};

    QByteArray out;
    char buf[16384];
    int ret = Z_OK;
    while (ret == Z_OK) {
        strm.next_out = reinterpret_cast<Bytef *>(buf);
        strm.avail_out = sizeof(buf);
        ret = inflate(&strm, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END) {
            inflateEnd(&strm);
            return {};
        }
        const qsizetype produced = static_cast<qsizetype>(sizeof(buf) - strm.avail_out);
        if (out.size() + produced > kMaxInflatedBytes) {
            inflateEnd(&strm);
            return {};
        }
        out.append(buf, produced);
    }
    inflateEnd(&strm);
    return ret == Z_STREAM_END ? out : QByteArray();
}

QStringList splitExec(const QString &exec)
{
    QStringList out;
    QString cur;
    bool any = false;
    QChar quote;
    for (int i = 0; i < exec.size(); ++i) {
        const QChar c = exec.at(i);
        if (!quote.isNull()) {
            if (c == quote) {
                quote = QChar();
            } else if (c == QLatin1Char('\\') && quote == QLatin1Char('"') && i + 1 < exec.size()) {
                cur += exec.at(++i);
            } else {
                cur += c;
            }
            continue;
        }
        if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            quote = c;
            any = true;
        } else if (c == QLatin1Char('\\') && i + 1 < exec.size()) {
            cur += exec.at(++i);
            any = true;
        } else if (c.isSpace()) {
            if (any || !cur.isEmpty())
                out << cur;
            cur.clear();
            any = false;
        } else {
            cur += c;
            any = true;
        }
    }
    if (any || !cur.isEmpty())
        out << cur;
    return out;
}

QString saveThumbnail(const QString &tmp, const QString &path, const QString &mime)
{
    QImage image(tmp);
    if (image.isNull())
        return {};
    if (image.width() > kLargeSize || image.height() > kLargeSize)
        image = image.scaled(kLargeSize, kLargeSize, Qt::KeepAspectRatio,
                             Qt::SmoothTransformation);
    const QFileInfo fi(path);
    image.setText(QStringLiteral("Thumb::URI"), PathInfo::fileUri(path));
    image.setText(QStringLiteral("Thumb::MTime"), mtimeString(fi));
    image.setText(QStringLiteral("Thumb::Size"), QString::number(fi.size()));
    image.setText(QStringLiteral("Thumb::Mimetype"), mime);
    image.setText(QStringLiteral("Software"), QStringLiteral("Lerp"));
    const QString target = cacheRoot() + QStringLiteral("/large/")
                           + PathInfo::thumbnailKey(path) + QStringLiteral(".png");
    return FileUtils::savePngAtomic(image, target) ? target : QString();
}

QString formatPerms(mode_t mode)
{
    char buf[11];
    if (S_ISDIR(mode))
        buf[0] = 'd';
    else if (S_ISLNK(mode))
        buf[0] = 'l';
    else if (S_ISCHR(mode))
        buf[0] = 'c';
    else if (S_ISBLK(mode))
        buf[0] = 'b';
    else if (S_ISFIFO(mode))
        buf[0] = 'p';
    else if (S_ISSOCK(mode))
        buf[0] = 's';
    else
        buf[0] = '-';

    buf[1] = (mode & S_IRUSR) ? 'r' : '-';
    buf[2] = (mode & S_IWUSR) ? 'w' : '-';
    buf[3] = (mode & S_ISUID) ? ((mode & S_IXUSR) ? 's' : 'S')
                              : ((mode & S_IXUSR) ? 'x' : '-');
    buf[4] = (mode & S_IRGRP) ? 'r' : '-';
    buf[5] = (mode & S_IWGRP) ? 'w' : '-';
    buf[6] = (mode & S_ISGID) ? ((mode & S_IXGRP) ? 's' : 'S')
                              : ((mode & S_IXGRP) ? 'x' : '-');
    buf[7] = (mode & S_IROTH) ? 'r' : '-';
    buf[8] = (mode & S_IWOTH) ? 'w' : '-';
    buf[9] = (mode & S_ISVTX) ? ((mode & S_IXOTH) ? 't' : 'T')
                              : ((mode & S_IXOTH) ? 'x' : '-');
    buf[10] = '\0';
    return QString::fromLatin1(buf, 10);
}

QStringList defaultApplicationDirs(bool includeFlatpak)
{
    QString dataHome = qEnvironmentVariable("XDG_DATA_HOME").trimmed();
    if (dataHome.isEmpty())
        dataHome = QDir::homePath() + QStringLiteral("/.local/share");

    QStringList dirs{
        dataHome + QStringLiteral("/applications"),
        QStringLiteral("/usr/local/share/applications"),
        QStringLiteral("/usr/share/applications"),
    };
    if (includeFlatpak) {
        dirs << QStringLiteral("/var/lib/flatpak/exports/share/applications")
             << (dataHome + QStringLiteral("/flatpak/exports/share/applications"));
    }
    return dirs;
}

} // namespace

QString PathInfo::pngText(const QString &file, const QString &key)
{
    // QImageReader::text() splits keys at ':', breaking "Thumb::URI" and "Thumb::MTime".
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly) || f.read(8) != QByteArray("\x89PNG\r\n\x1a\n", 8))
        return {};
    const QByteArray want = key.toLatin1();
    while (!f.atEnd()) {
        const QByteArray head = f.read(8);
        if (head.size() != 8)
            break;
        const quint32 len = qFromBigEndian<quint32>(head.constData());
        const QByteArray type = head.mid(4, 4);
        if (type == "IDAT" || type == "IEND" || len > (1u << 20))
            break;
        const QByteArray data = f.read(len);
        f.skip(4); // CRC
        if (data.size() != int(len))
            break;
        const int nul = data.indexOf('\0');
        if (nul <= 0 || data.left(nul) != want)
            continue;
        if (type == "tEXt")
            return QString::fromLatin1(data.mid(nul + 1));
        if (type == "zTXt" && nul + 1 < data.size() && data.at(nul + 1) == 0)
            return QString::fromLatin1(inflateZlib(data.mid(nul + 2)));
        if (type == "iTXt" && nul + 2 < data.size()) {
            // keyword \0 compression-flag method language \0 translated \0 text
            const int lang = data.indexOf('\0', nul + 3);
            const int translated = lang < 0 ? -1 : data.indexOf('\0', lang + 1);
            if (translated >= 0) {
                const QByteArray text = data.mid(translated + 1);
                return QString::fromUtf8(data.at(nul + 1) == 1 ? inflateZlib(text) : text);
            }
        }
    }
    return {};
}

PathInfo::PathInfo(QObject *parent)
    : QObject(parent)
{
}

PathInfo::~PathInfo()
{
    m_queue.clear();
    const auto active = m_activeProcesses;
    m_activeProcesses.clear();
    for (auto it = active.cbegin(); it != active.cend(); ++it) {
        QProcess *process = it.key();
        if (process) {
            process->disconnect(this);
            if (process->state() != QProcess::NotRunning) {
                process->terminate();
                if (!process->waitForFinished(500)) {
                    process->kill();
                    process->waitForFinished(1000);
                }
            }
        }
        if (!it.value().isEmpty())
            QFile::remove(it.value());
    }
}

QString PathInfo::fileUri(const QString &path)
{
    // Match g_filename_to_uri() escaping so cache keys match GIO/Nautilus.
    const QByteArray raw = QFile::encodeName(QFileInfo(path).absoluteFilePath());
    return QStringLiteral("file://")
           + QString::fromLatin1(raw.toPercentEncoding(QByteArrayLiteral("-._~!$&'()*+,;=:@/")));
}

QString PathInfo::thumbnailKey(const QString &path)
{
    return QString::fromLatin1(
        QCryptographicHash::hash(fileUri(path).toUtf8(), QCryptographicHash::Md5).toHex());
}

QString PathInfo::sharedThumbnail(const QString &path)
{
    const QFileInfo fi(path);
    if (!fi.isFile())
        return {};
    const QString root = cacheRoot();
    const QString name = thumbnailKey(path) + QStringLiteral(".png");
    const QString want = mtimeString(fi);
    for (const char *dir : kSizeDirs) {
        const QString candidate = root + QLatin1Char('/') + QLatin1String(dir)
                                  + QLatin1Char('/') + name;
        if (QFileInfo::exists(candidate) && pngText(candidate, QStringLiteral("Thumb::MTime")) == want)
            return candidate;
    }
    return {};
}

QList<PathInfo::Thumbnailer> PathInfo::thumbnailers()
{
    QList<Thumbnailer> out;
    QSet<QString> seen; // first directory wins for duplicate file names
    const QStringList dirs =
        QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation);
    for (const QString &base : dirs) {
        QDir dir(base + QStringLiteral("/thumbnailers"));
        const QStringList files =
            dir.entryList({QStringLiteral("*.thumbnailer")}, QDir::Files, QDir::Name);
        for (const QString &file : files) {
            if (seen.contains(file))
                continue;
            seen.insert(file);
            const QHash<QString, QString> keys =
                FileUtils::readIniSection(dir.filePath(file), QStringLiteral("[Thumbnailer Entry]"));
            const QString exec = keys.value(QStringLiteral("Exec"));
            const QString tryExec = keys.value(QStringLiteral("TryExec"));
            if (exec.isEmpty())
                continue;
            if (!tryExec.isEmpty() && QStandardPaths::findExecutable(tryExec).isEmpty()
                && !QFileInfo(tryExec).isExecutable())
                continue;
            Thumbnailer t;
            t.exec = exec;
            for (const QString &m : keys.value(QStringLiteral("MimeType")).split(QLatin1Char(';'))) {
                const QString trimmed = m.trimmed();
                if (!trimmed.isEmpty())
                    t.mimeTypes << trimmed;
            }
            out << t;
        }
    }
    return out;
}

QStringList PathInfo::expandExec(const QString &exec, const QString &input,
                                 const QString &output, int size)
{
    QStringList args = splitExec(exec);
    for (QString &arg : args) {
        QString expanded;
        for (int i = 0; i < arg.size(); ++i) {
            if (arg.at(i) != QLatin1Char('%') || i + 1 >= arg.size()) {
                expanded += arg.at(i);
                continue;
            }
            switch (arg.at(++i).unicode()) {
            case 'i': expanded += input; break;
            case 'u': expanded += fileUri(input); break;
            case 'o': expanded += output; break;
            case 's': expanded += QString::number(size); break;
            case '%': expanded += QLatin1Char('%'); break;
            }
        }
        arg = expanded;
    }
    return args;
}

QVariantMap PathInfo::info(const QString &path) const
{
    const QFileInfo fi(path);
    const QString key = path.isEmpty() ? path : fi.absoluteFilePath();
    if (!fi.exists()) {
        return {
            {QStringLiteral("path"), key},
            {QStringLiteral("kind"), QStringLiteral("x")},
        };
    }
    if (fi.isDir()) {
        return {
            {QStringLiteral("path"), key},
            {QStringLiteral("kind"), QStringLiteral("d")},
            {QStringLiteral("mime"), QStringLiteral("inode/directory")},
            {QStringLiteral("icon"), QStringLiteral("folder")},
        };
    }
    const QMimeType mime = QMimeDatabase().mimeTypeForFile(fi);
    return {
        {QStringLiteral("path"), key},
        {QStringLiteral("kind"), QStringLiteral("f")},
        {QStringLiteral("mime"), mime.name()},
        {QStringLiteral("icon"), mime.iconName()},
        {QStringLiteral("genericIcon"), mime.genericIconName()},
        {QStringLiteral("thumb"), sharedThumbnail(key)},
    };
}

QVariantMap PathInfo::stat(const QString &path) const
{
    if (path.isEmpty())
        return {{QStringLiteral("ready"), false}};

    const QByteArray native = QFile::encodeName(path);
    struct stat st{};
    bool followed = true;
    if (::stat(native.constData(), &st) != 0) {
        followed = false;
        if (::lstat(native.constData(), &st) != 0)
            return {{QStringLiteral("ready"), false}};
    }

    qint64 birth = 0;
#ifdef STATX_BTIME
    struct statx stx{};
    const int stxFlags = followed ? 0 : AT_SYMLINK_NOFOLLOW;
    if (::statx(AT_FDCWD, native.constData(), stxFlags, STATX_BTIME, &stx) == 0
        && (stx.stx_mask & STATX_BTIME)) {
        birth = static_cast<qint64>(stx.stx_btime.tv_sec);
    }
#endif

    const passwd *pw = ::getpwuid(st.st_uid);
    const QString owner = pw ? QString::fromLocal8Bit(pw->pw_name)
                             : QString::number(st.st_uid);

    const QFileInfo fi(path);
    QString extra;
    if (S_ISDIR(st.st_mode)) {
        const QDir dir(path);
        extra = QString::number(dir.entryList(QDir::AllEntries | QDir::Hidden | QDir::System
                                              | QDir::NoDotAndDotDot).size());
    } else {
        extra = QMimeDatabase().mimeTypeForFile(fi).name();
    }

    QString link;
    struct stat lst{};
    if (::lstat(native.constData(), &lst) == 0 && S_ISLNK(lst.st_mode)) {
        link = fi.canonicalFilePath();
        if (link.isEmpty())
            link = fi.symLinkTarget();
    }

    return {
        {QStringLiteral("size"), static_cast<qint64>(st.st_size)},
        {QStringLiteral("birth"), birth},
        {QStringLiteral("mod"), static_cast<qint64>(st.st_mtim.tv_sec)},
        {QStringLiteral("perms"), formatPerms(st.st_mode)},
        {QStringLiteral("owner"), owner},
        {QStringLiteral("extra"), extra},
        {QStringLiteral("link"), link},
        {QStringLiteral("ready"), true},
    };
}

QVariantList PathInfo::listStack(const QString &dirPath, int limit) const
{
    QVariantList out;
    if (dirPath.isEmpty() || limit == 0)
        return out;

    const QFileInfo rootInfo(dirPath);
    if (!rootInfo.isDir())
        return out;

    const QDir dir(dirPath);
    const QStringList names = dir.entryList(QDir::AllEntries | QDir::NoDotAndDotDot, QDir::Name);
    for (const QString &name : names) {
        if (name.startsWith(QLatin1Char('.')))
            continue;
        const QString full = dir.filePath(name);
        const QFileInfo info(full);
        if (!info.exists())
            continue;
        const bool isDir = info.isDir();
        const QString suffix = info.suffix();
        const bool isImage = !isDir
            && (FileUtils::isImageSuffix(suffix)
                || suffix.compare(QLatin1String("svg"), Qt::CaseInsensitive) == 0);
        out << QVariantMap{
            {QStringLiteral("name"), name},
            {QStringLiteral("path"), full},
            {QStringLiteral("isDir"), isDir},
            {QStringLiteral("isImage"), isImage},
        };
        if (limit > 0 && out.size() >= limit)
            break;
    }
    return out;
}

QVariantList PathInfo::scanDesktopEntries(const QStringList &dirs,
                                          const QVariantMap &options) const
{
    const bool includeFlatpak = options.value(QStringLiteral("includeFlatpak")).toBool();
    const QString mimePattern = options.value(QStringLiteral("mimeRegex")).toString();
    const bool requireExec = options.value(QStringLiteral("requireExec")).toBool();
    const int limit = options.value(QStringLiteral("limit")).toInt();

    QRegularExpression mimeRx;
    if (!mimePattern.isEmpty()) {
        mimeRx = QRegularExpression(mimePattern);
        if (!mimeRx.isValid())
            return {};
    }

    const QStringList searchDirs = dirs.isEmpty() ? defaultApplicationDirs(includeFlatpak) : dirs;

    struct DesktopEntryRow {
        QString path;
        QString id;
        QString name;
        QString exec;
        QString icon;
        QString flatpak;
        QString mimeType;
    };

    QList<DesktopEntryRow> rows;
    QSet<QString> seenNames;
    for (const QString &dirPath : searchDirs) {
        if (dirPath.isEmpty() || !QFileInfo(dirPath).isDir())
            continue;
        const QDir dir(dirPath);
        const QStringList files =
            dir.entryList({QStringLiteral("*.desktop")}, QDir::Files | QDir::Readable, QDir::Name);
        for (const QString &file : files) {
            const QString full = dir.filePath(file);
            const QHash<QString, QString> entry =
                FileUtils::readIniSection(full, QStringLiteral("[Desktop Entry]"));
            if (entry.value(QStringLiteral("NoDisplay")).compare(QLatin1String("true"),
                                                                 Qt::CaseInsensitive) == 0)
                continue;
            if (entry.value(QStringLiteral("Hidden")).compare(QLatin1String("true"),
                                                              Qt::CaseInsensitive) == 0)
                continue;
            if (entry.value(QStringLiteral("Type")) != QLatin1String("Application"))
                continue;

            const QString name = entry.value(QStringLiteral("Name"));
            if (name.isEmpty())
                continue;

            const QString exec = entry.value(QStringLiteral("Exec"));
            if (requireExec && exec.isEmpty())
                continue;

            const QString mimeType = entry.value(QStringLiteral("MimeType"));
            if (!mimePattern.isEmpty() && !mimeRx.match(mimeType).hasMatch())
                continue;

            const QString lowerName = name.toLower();
            if (seenNames.contains(lowerName))
                continue;
            seenNames.insert(lowerName);

            QString id = file;
            if (id.endsWith(QLatin1String(".desktop"), Qt::CaseInsensitive))
                id.chop(8);

            rows.append(DesktopEntryRow{
                full,
                id,
                name,
                exec,
                entry.value(QStringLiteral("Icon")),
                entry.value(QStringLiteral("X-Flatpak")),
                mimeType,
            });
        }
    }

    std::sort(rows.begin(), rows.end(), [](const DesktopEntryRow &a, const DesktopEntryRow &b) {
        const int cmp = QString::compare(a.name, b.name, Qt::CaseInsensitive);
        if (cmp != 0)
            return cmp < 0;
        if (a.id != b.id)
            return a.id < b.id;
        return a.path < b.path;
    });

    if (limit > 0 && rows.size() > limit)
        rows.resize(limit);

    QVariantList out;
    out.reserve(rows.size());
    for (const DesktopEntryRow &r : rows) {
        out << QVariantMap{
            {QStringLiteral("path"), r.path},
            {QStringLiteral("id"), r.id},
            {QStringLiteral("name"), r.name},
            {QStringLiteral("exec"), r.exec},
            {QStringLiteral("icon"), r.icon},
            {QStringLiteral("flatpak"), r.flatpak},
            {QStringLiteral("mimeType"), r.mimeType},
        };
    }
    return out;
}

QString PathInfo::writeSolidColorPng(const QString &hex) const
{
    QString clean = hex;
    if (clean.startsWith(QLatin1Char('#')))
        clean.remove(0, 1);
    if (clean.size() != 6)
        return {};
    clean = clean.toLower();
    for (const QChar c : clean) {
        const ushort u = c.unicode();
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f')))
            return {};
    }

    bool ok = false;
    const uint rgb = clean.toUInt(&ok, 16);
    if (!ok)
        return {};

    QImage image(64, 64, QImage::Format_RGB888);
    image.fill(QColor(static_cast<int>((rgb >> 16) & 0xff),
                      static_cast<int>((rgb >> 8) & 0xff),
                      static_cast<int>(rgb & 0xff)));

    QString cacheBase = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
    if (cacheBase.isEmpty())
        cacheBase = QDir::homePath() + QStringLiteral("/.cache");

    const QString targetPath = cacheBase + QStringLiteral("/lerp/solid-wallpapers/solid-")
                               + clean + QStringLiteral(".png");
    if (!FileUtils::savePngAtomic(image, targetPath))
        return {};
    return targetPath;
}

void PathInfo::requestThumbnail(const QString &path)
{
    const QFileInfo fi(path);
    const QString key = path.isEmpty() ? path : fi.absoluteFilePath();
    if (!fi.isFile()) {
        emit thumbnailFailed(key);
        return;
    }
    if (m_inFlight.contains(key))
        return;
    if (m_failed.contains(key)) {
        emit thumbnailFailed(key);
        return;
    }
    const QString existing = sharedThumbnail(key);
    if (!existing.isEmpty()) {
        emit thumbnailReady(key, existing);
        return;
    }
    const QMimeType mime = QMimeDatabase().mimeTypeForFile(fi);
    Job job;
    job.path = key;
    job.mime = mime.name();
    for (const Thumbnailer &t : thumbnailers()) {
        for (const QString &m : t.mimeTypes) {
            if (mime.inherits(m)
                || (m.endsWith(QLatin1String("/*")) && mime.name().startsWith(m.chopped(1)))) {
                job.candidates << t.exec;
                break;
            }
        }
    }
    if (job.candidates.isEmpty()) {
        m_failed.insert(key);
        emit thumbnailFailed(key);
        return;
    }
    m_inFlight.insert(key);
    m_queue << job;
    pump();
}

void PathInfo::pump()
{
    while (m_running < kMaxRunning && !m_queue.isEmpty())
        startJob(m_queue.takeFirst());
}

void PathInfo::startJob(Job job)
{
    const QString stagingDir = cacheRoot() + QStringLiteral("/.lerp-staging");
    if (!QDir().mkpath(stagingDir)) {
        finishJob(nullptr, job, {}, false);
        return;
    }
    QFile::setPermissions(stagingDir,
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);

    QTemporaryFile tempFile(stagingDir + QStringLiteral("/thumb-XXXXXX.png"));
    tempFile.setAutoRemove(false);
    if (!tempFile.open()) {
        finishJob(nullptr, job, {}, false);
        return;
    }
    const QString tmp = tempFile.fileName();
    tempFile.close();

    const QStringList argv = expandExec(job.candidates.takeFirst(), job.path, tmp, kLargeSize);
    if (argv.isEmpty()) {
        finishJob(nullptr, job, tmp, false);
        return;
    }
    auto *process = new QProcess(this);
    process->setProgram(argv.first());
    process->setArguments(argv.mid(1));
    process->setStandardOutputFile(QProcess::nullDevice());
    process->setStandardErrorFile(QProcess::nullDevice());
    ++m_running;
    m_activeProcesses.insert(process, tmp);
    auto *timeout = new QTimer(process);
    timeout->setSingleShot(true);
    connect(timeout, &QTimer::timeout, process, [process]() { process->kill(); });
    connect(process, &QProcess::finished, this,
            [this, process, job, tmp](int code, QProcess::ExitStatus status) {
                finishJob(process, job, tmp, status == QProcess::NormalExit && code == 0);
            });
    connect(process, &QProcess::errorOccurred, this,
            [this, process, job, tmp](QProcess::ProcessError error) {
                if (error == QProcess::FailedToStart)
                    finishJob(process, job, tmp, false);
            });
    timeout->start(kTimeoutMs);
    process->start();
}

void PathInfo::finishJob(QProcess *process, const Job &job, const QString &tmp, bool ok)
{
    if (process) {
        m_activeProcesses.remove(process);
        --m_running;
        process->disconnect(this);
        process->deleteLater();
    }
    const QString saved = (ok && !tmp.isEmpty()) ? saveThumbnail(tmp, job.path, job.mime) : QString();
    if (!tmp.isEmpty())
        QFile::remove(tmp);
    if (saved.isEmpty() && !job.candidates.isEmpty()) {
        startJob(job);
        return;
    }
    m_inFlight.remove(job.path);
    if (saved.isEmpty()) {
        m_failed.insert(job.path);
        emit thumbnailFailed(job.path);
    } else {
        emit thumbnailReady(job.path, saved);
    }
    pump();
}
