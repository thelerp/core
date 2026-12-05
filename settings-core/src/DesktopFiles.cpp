#include "DesktopFiles.h"

#include "FileUtils.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QProcess>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <cerrno>
#include <sys/stat.h>

namespace {

bool pathOccupied(const QString &path)
{
    struct stat st{};
    const QByteArray native = QFile::encodeName(path);
    return ::lstat(native.constData(), &st) == 0 || errno != ENOENT;
}

bool isFieldCodeChar(QChar c)
{
    switch (c.unicode()) {
    case 'f':
    case 'F':
    case 'u':
    case 'U':
    case 'd':
    case 'D':
    case 'n':
    case 'N':
    case 'i':
    case 'c':
    case 'k':
    case 'v':
    case 'm':
        return true;
    default:
        return false;
    }
}

QString stripFieldCodes(const QString &token, bool *strippedAny)
{
    QString out;
    out.reserve(token.size());
    for (int i = 0; i < token.size(); ++i) {
        const QChar c = token.at(i);
        if (c == QLatin1Char('%') && i + 1 < token.size()) {
            const QChar next = token.at(i + 1);
            if (next == QLatin1Char('%')) {
                out += QLatin1Char('%');
                ++i;
                continue;
            }
            if (isFieldCodeChar(next)) {
                if (strippedAny)
                    *strippedAny = true;
                ++i;
                continue;
            }
        }
        out += c;
    }
    return out;
}

QString findTerminalExecutable(QString *execFlag)
{
    QStringList candidates;
    const QString envTerm = qEnvironmentVariable("TERMINAL").trimmed();
    if (!envTerm.isEmpty())
        candidates << envTerm;
    candidates << QStringLiteral("x-terminal-emulator")
               << QStringLiteral("kitty")
               << QStringLiteral("foot")
               << QStringLiteral("alacritty")
               << QStringLiteral("wezterm")
               << QStringLiteral("ghostty")
               << QStringLiteral("konsole")
               << QStringLiteral("xfce4-terminal")
               << QStringLiteral("xterm");

    for (const QString &candidate : candidates) {
        QString resolved;
        if (candidate.contains(QLatin1Char('/'))) {
            const QFileInfo fi(candidate);
            if (fi.isFile() && fi.isExecutable())
                resolved = fi.absoluteFilePath();
        } else {
            resolved = QStandardPaths::findExecutable(candidate);
        }
        if (!resolved.isEmpty()) {
            const QString base = QFileInfo(resolved).fileName();
            if (execFlag)
                *execFlag = (base == QLatin1String("xfce4-terminal"))
                    ? QStringLiteral("-x")
                    : QStringLiteral("-e");
            return resolved;
        }
    }
    return {};
}

} // namespace

DesktopFiles::DesktopFiles(QObject *parent)
    : QObject(parent)
{
    m_watcher = new QFileSystemWatcher(this);
    m_debounce = new QTimer(this);
    m_debounce->setSingleShot(true);
    m_debounce->setInterval(60);
    connect(m_debounce, &QTimer::timeout, this, &DesktopFiles::refresh);
    connect(m_watcher, &QFileSystemWatcher::directoryChanged, this,
            [this] { m_debounce->start(); });
}

void DesktopFiles::setPath(const QString &path)
{
    const QString clean = QDir::cleanPath(path);
    if (clean == m_path)
        return;
    m_path = clean;
    emit pathChanged();
    if (m_path.isEmpty())
        return;
    QDir().mkpath(m_path);
    refresh();
}

void DesktopFiles::watch()
{
    if (m_path.isEmpty())
        return;
    bool watching = false;
    for (const QString &path : m_watcher->directories()) {
        if (path == m_path)
            watching = true;
        else
            m_watcher->removePath(path);
    }
    if (!watching)
        m_watcher->addPath(m_path);
}

void DesktopFiles::refresh()
{
    scan();
    watch();
}

void DesktopFiles::scan()
{
    if (m_path.isEmpty())
        return;
    QDir dir(m_path);
    if (!dir.exists())
        return;

    QStringList names = dir.entryList(QDir::AllEntries | QDir::Hidden | QDir::System
                                      | QDir::NoDotAndDotDot, QDir::NoSort);
    names.removeIf([](const QString &name) { return name.startsWith(QLatin1Char('.')); });

    std::sort(names.begin(), names.end(), [&dir](const QString &a, const QString &b) {
        const QFileInfo left(dir.filePath(a));
        const QFileInfo right(dir.filePath(b));
        if (left.isDir() != right.isDir())
            return left.isDir();
        return QString::compare(a, b, Qt::CaseInsensitive) < 0;
    });
    if (names.size() > 200)
        names = names.mid(0, 200);

    QVariantList out;
    for (const QString &name : names) {
        const QString full = dir.filePath(name);
        const QFileInfo info(full);
        const bool isDir = info.isDir();
        const QString kind = isDir ? QStringLiteral("Folder")
            : (FileUtils::isImageSuffix(info.suffix()) ? QStringLiteral("Image") : QStringLiteral("File"));
        out << QVariantMap{
            {QStringLiteral("name"), name},
            {QStringLiteral("path"), full},
            {QStringLiteral("isDir"), isDir},
            {QStringLiteral("isApp"), name.endsWith(QLatin1String(".desktop"), Qt::CaseInsensitive)},
            {QStringLiteral("isLink"), info.isSymLink()},
            {QStringLiteral("kind"), kind},
        };
    }
    if (out == m_entries)
        return;
    m_entries = out;
    emit entriesChanged();
}

QString DesktopFiles::uniqueName(const QString &base) const
{
    const QDir dir(m_path);
    QString name = base;
    for (int n = 2; dir.exists(name); ++n)
        name = base + QLatin1Char(' ') + QString::number(n);
    return name;
}

bool DesktopFiles::isContained(const QString &candidate) const
{
    if (m_path.isEmpty() || candidate.isEmpty())
        return false;
    const QString rootCanon = QFileInfo(m_path).canonicalFilePath();
    if (rootCanon.isEmpty())
        return false;
    const QString clean = QDir::cleanPath(candidate);
    const QFileInfo fi(clean);
    if (!fi.exists() && !fi.isSymLink())
        return false;
    const QString name = fi.fileName();
    if (name.isEmpty() || name == QLatin1String(".") || name == QLatin1String(".."))
        return false;
    const QString parentCanon = QFileInfo(fi.absolutePath()).canonicalFilePath();
    if (parentCanon.isEmpty())
        return false;
    return parentCanon == rootCanon || parentCanon.startsWith(rootCanon + QLatin1Char('/'));
}

QString DesktopFiles::newFolder()
{
    if (m_path.isEmpty())
        return {};
    const QString name = uniqueName(QStringLiteral("untitled folder"));
    if (!QDir(m_path).mkdir(name))
        return {};
    refresh();
    return m_path + QLatin1Char('/') + name;
}

bool DesktopFiles::rename(const QString &oldPath, const QString &name)
{
    if (m_path.isEmpty() || !isContained(oldPath))
        return false;
    const QString clean = name.trimmed();
    if (clean.isEmpty() || clean == QLatin1String(".") || clean == QLatin1String("..")
        || clean.contains(QLatin1Char('/')) || clean.contains(QChar(0))) {
        return false;
    }
    const QString target = m_path + QLatin1Char('/') + clean;
    if (QFileInfo::exists(target) || QFileInfo(target).isSymLink())
        return false;
    if (!QFile::rename(QDir::cleanPath(oldPath), target))
        return false;
    refresh();
    return true;
}

bool DesktopFiles::combine(const QString &first, const QString &second)
{
    if (m_path.isEmpty() || !isContained(first) || !isContained(second))
        return false;
    const QString firstClean = QDir::cleanPath(first);
    const QString secondClean = QDir::cleanPath(second);
    if (QFileInfo(firstClean).absoluteFilePath() == QFileInfo(secondClean).absoluteFilePath())
        return false;
    const QString name = uniqueName(QStringLiteral("New Folder"));
    if (!QDir(m_path).mkdir(name))
        return false;
    const QString folder = m_path + QLatin1Char('/') + name;
    if (!FileUtils::movePath(firstClean, folder + QLatin1Char('/') + QFileInfo(firstClean).fileName())
        || !FileUtils::movePath(secondClean, folder + QLatin1Char('/') + QFileInfo(secondClean).fileName())) {
        refresh();
        return false;
    }
    refresh();
    return true;
}

bool DesktopFiles::moveInto(const QStringList &paths, const QString &folder)
{
    if (m_path.isEmpty() || folder.isEmpty())
        return false;
    const QString rootCanon = QFileInfo(m_path).canonicalFilePath();
    const QFileInfo destination(QDir::cleanPath(folder));
    const QString destCanon = destination.canonicalFilePath();
    if (rootCanon.isEmpty() || !destination.isDir() || destCanon.isEmpty())
        return false;
    if (destCanon != rootCanon && !destCanon.startsWith(rootCanon + QLatin1Char('/')))
        return false;

    for (const QString &path : paths) {
        if (!isContained(path)) {
            refresh();
            return false;
        }
        const QString clean = QDir::cleanPath(path);
        const QFileInfo info(clean);
        if (info.absoluteFilePath() == destination.absoluteFilePath())
            continue;
        const QString target = destination.absoluteFilePath() + QLatin1Char('/') + info.fileName();
        if (!FileUtils::movePath(clean, target)) {
            refresh();
            return false;
        }
    }
    refresh();
    return true;
}

bool DesktopFiles::duplicate(const QStringList &paths)
{
    if (m_path.isEmpty() || paths.isEmpty())
        return false;

    bool ok = true;
    for (const QString &path : paths) {
        if (!isContained(path)) {
            ok = false;
            continue;
        }
        const QString clean = QDir::cleanPath(path);
        const QFileInfo info(clean);
        const QString name = info.fileName();
        const QString parentDir = info.absolutePath();

        QString stem;
        QString ext;
        const int dot = name.lastIndexOf(QLatin1Char('.'));
        if ((!info.isSymLink() && info.isDir()) || dot <= 0) {
            stem = name;
        } else {
            stem = name.left(dot);
            ext = name.mid(dot);
        }

        QString target = parentDir + QLatin1Char('/') + stem + QStringLiteral(" copy") + ext;
        for (int n = 2; pathOccupied(target); ++n) {
            target = parentDir + QLatin1Char('/') + stem + QStringLiteral(" copy ")
                + QString::number(n) + ext;
        }
        if (!FileUtils::copyPath(clean, target))
            ok = false;
    }
    refresh();
    return ok;
}

bool DesktopFiles::makeAliases(const QStringList &paths)
{
    if (m_path.isEmpty() || paths.isEmpty())
        return false;

    bool ok = true;
    for (const QString &path : paths) {
        if (!isContained(path)) {
            ok = false;
            continue;
        }
        const QString clean = QDir::cleanPath(path);
        const QFileInfo info(clean);
        const QString name = info.fileName();

        QString target = m_path + QLatin1Char('/') + name + QStringLiteral(" alias");
        for (int n = 2; pathOccupied(target); ++n) {
            target = m_path + QLatin1Char('/') + name + QStringLiteral(" alias ")
                + QString::number(n);
        }
        if (!QFile::link(info.absoluteFilePath(), target))
            ok = false;
    }
    refresh();
    return ok;
}

bool DesktopFiles::linkFolder(const QString &srcPath)
{
    if (m_path.isEmpty())
        return false;
    QString src = srcPath.trimmed();
    if (src.isEmpty())
        return false;
    if (src == QLatin1String("~"))
        src = QDir::homePath();
    else if (src.startsWith(QLatin1String("~/")))
        src = QDir::homePath() + src.mid(1);
    src = QDir::cleanPath(src);
    if (!QFileInfo::exists(src))
        return false;
    if (!QDir().mkpath(m_path))
        return false;

    const QString base = (src == QLatin1String("/"))
        ? QStringLiteral("root")
        : QFileInfo(src).fileName();
    if (base.isEmpty() || base == QLatin1String(".") || base == QLatin1String(".."))
        return false;

    QString target = m_path + QLatin1Char('/') + base;
    for (int n = 2; pathOccupied(target); ++n)
        target = m_path + QLatin1Char('/') + base + QLatin1Char(' ') + QString::number(n);

    if (!QFile::link(src, target))
        return false;
    refresh();
    return true;
}

QString DesktopFiles::desktopIcon(const QString &path) const
{
    return FileUtils::readIniSection(path, QStringLiteral("[Desktop Entry]"))
        .value(QStringLiteral("Icon"));
}

QStringList DesktopFiles::parseExec(const QString &exec)
{
    QStringList out;
    QString cur;
    bool hasToken = false;
    bool sawQuotes = false;
    QChar quote;

    auto flush = [&]() {
        if (!hasToken)
            return;
        bool stripped = false;
        const QString cleaned = stripFieldCodes(cur, &stripped);
        if (!cleaned.isEmpty() || (sawQuotes && !stripped))
            out << cleaned;
        cur.clear();
        hasToken = false;
        sawQuotes = false;
    };

    for (int i = 0; i < exec.size(); ++i) {
        const QChar c = exec.at(i);
        if (quote == QLatin1Char('"')) {
            if (c == QLatin1Char('\\') && i + 1 < exec.size()) {
                const QChar next = exec.at(i + 1);
                if (next == QLatin1Char('"') || next == QLatin1Char('\\')
                    || next == QLatin1Char('$') || next == QLatin1Char('`')) {
                    cur += next;
                    ++i;
                    continue;
                }
            }
            if (c == QLatin1Char('"')) {
                quote = QChar();
                continue;
            }
            cur += c;
            continue;
        }
        if (quote == QLatin1Char('\'')) {
            if (c == QLatin1Char('\'')) {
                quote = QChar();
                continue;
            }
            cur += c;
            continue;
        }
        if (c.isSpace()) {
            flush();
            continue;
        }
        if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            quote = c;
            hasToken = true;
            sawQuotes = true;
            continue;
        }
        if (c == QLatin1Char('\\') && i + 1 < exec.size()) {
            cur += exec.at(++i);
            hasToken = true;
            continue;
        }
        cur += c;
        hasToken = true;
    }
    flush();
    return out;
}

bool DesktopFiles::launchDesktopFile(const QString &path) const
{
    const QFileInfo fi(path);
    if (!fi.isFile())
        return false;
    const QHash<QString, QString> entry =
        FileUtils::readIniSection(fi.absoluteFilePath(), QStringLiteral("[Desktop Entry]"));
    const QString execLine = entry.value(QStringLiteral("Exec"));
    const QStringList argv = parseExec(execLine);
    if (argv.isEmpty())
        return false;

    const QString rawWorkDir = entry.value(QStringLiteral("Path")).trimmed();
    const QString workDir = (!rawWorkDir.isEmpty() && QFileInfo(rawWorkDir).isDir())
        ? rawWorkDir
        : QString();

    const bool terminal =
        entry.value(QStringLiteral("Terminal")).trimmed().compare(QLatin1String("true"), Qt::CaseInsensitive) == 0;
    if (terminal) {
        QString flag;
        const QString termBin = findTerminalExecutable(&flag);
        if (termBin.isEmpty())
            return false;
        QStringList termArgs;
        termArgs << flag << argv;
        return QProcess::startDetached(termBin, termArgs, workDir);
    }

    return QProcess::startDetached(argv.first(), argv.mid(1), workDir);
}
