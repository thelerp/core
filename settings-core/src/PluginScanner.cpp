#include "PluginScanner.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QMetaObject>
#include <QMutex>
#include <QSet>
#include <QStringList>
#include <QThreadPool>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <sys/stat.h>
#include <utility>

namespace {

constexpr int kWatchDebounceMs = 150;
constexpr int kMaxWatchDepth = 3;

QString nearestExistingDir(const QString &path)
{
    QString current = QDir::cleanPath(path);
    while (!current.isEmpty()) {
        const QFileInfo fi(current);
        if (fi.isDir())
            return current;
        const QString parent = fi.path();
        if (parent == current)
            break;
        current = parent;
    }
    return {};
}

bool isIgnoredPluginDir(const QString &name)
{
    return name.isEmpty() || name.startsWith(QLatin1Char('.'))
        || name == QLatin1String("node_modules")
        || name == QLatin1String("builtin");
}

bool isIgnoredPluginEntry(const QString &name)
{
    return name.isEmpty() || name.startsWith(QLatin1Char('.'))
        || name == QLatin1String("node_modules")
        || name == QLatin1String("config.json")
        || name.startsWith(QLatin1String("config.json."));
}

void appendStatSignature(const QString &path, QByteArray *snapshot)
{
    const QByteArray native = QFile::encodeName(path);
    struct stat st{};
    if (::stat(native.constData(), &st) != 0)
        return;
    snapshot->append(native);
    snapshot->append('|');
    snapshot->append(QByteArray::number(static_cast<qulonglong>(st.st_ino)));
    snapshot->append(':');
    snapshot->append(QByteArray::number(static_cast<qulonglong>(st.st_size)));
    snapshot->append(':');
    snapshot->append(QByteArray::number(static_cast<qlonglong>(st.st_mtim.tv_sec)));
    snapshot->append('.');
    snapshot->append(QByteArray::number(static_cast<qlonglong>(st.st_mtim.tv_nsec)));
    snapshot->append('\n');
}

void walkPluginTree(const QString &dirPath, int depth, QSet<QString> *dirs,
                    QSet<QString> *files, QByteArray *snapshot)
{
    dirs->insert(dirPath);
    const QDir dir(dirPath);
    QFileInfoList entries = dir.entryInfoList(
        QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System,
        QDir::NoSort);
    std::sort(entries.begin(), entries.end(),
              [](const QFileInfo &a, const QFileInfo &b) {
                  return a.fileName() < b.fileName();
              });
    for (const QFileInfo &fi : entries) {
        const QString name = fi.fileName();
        if (isIgnoredPluginEntry(name))
            continue;
        const QString full = dir.filePath(name);
        if (fi.isDir()) {
            if (depth < kMaxWatchDepth)
                walkPluginTree(full, depth + 1, dirs, files, snapshot);
        } else if (fi.isFile()) {
            if (name == QLatin1String("manifest.json"))
                files->insert(full);
            appendStatSignature(full, snapshot);
        }
    }
}

void collectRootWatch(const QString &root, QSet<QString> *dirs,
                      QSet<QString> *files, QByteArray *snapshot)
{
    if (root.isEmpty())
        return;
    const QString clean = QDir::cleanPath(root);
    if (!QFileInfo(clean).isDir()) {
        const QString ancestor = nearestExistingDir(clean);
        if (!ancestor.isEmpty())
            dirs->insert(ancestor);
        return;
    }

    dirs->insert(clean);
    const QDir dir(clean);
    QFileInfoList children = dir.entryInfoList(
        QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System,
        QDir::NoSort);
    std::sort(children.begin(), children.end(),
              [](const QFileInfo &a, const QFileInfo &b) {
                  return a.fileName() < b.fileName();
              });

    for (const QFileInfo &child : children) {
        const QString name = child.fileName();
        if (isIgnoredPluginDir(name) || !child.isDir())
            continue;
        const QString childPath = dir.filePath(name);
        dirs->insert(childPath);
        const QString manifestPath = childPath + QStringLiteral("/manifest.json");
        if (!QFileInfo(manifestPath).isFile())
            continue;
        walkPluginTree(childPath, 1, dirs, files, snapshot);
    }
}

QVariantMap readManifestRow(const QString &dirPath, const QString &manifestPath, bool builtin)
{
    QVariantMap row{
        {QStringLiteral("dir"), dirPath},
        {QStringLiteral("builtin"), builtin},
    };
    auto fail = [&](const QString &detail, const QString &fallback) {
        row.insert(QStringLiteral("error"), detail.isEmpty() ? fallback : detail);
        return row;
    };

    QFile manifest(manifestPath);
    if (!manifest.open(QIODevice::ReadOnly))
        return fail(manifest.errorString(), QStringLiteral("cannot open manifest.json"));

    const QByteArray bytes = manifest.readAll();
    if (manifest.error() != QFileDevice::NoError)
        return fail(manifest.errorString(), QStringLiteral("cannot read manifest.json"));

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError)
        return fail(parseError.errorString(), QStringLiteral("manifest is not valid JSON"));
    if (!doc.isObject() && !doc.isArray())
        return fail({}, QStringLiteral("manifest must be a JSON object or array"));

    if (doc.isObject()) {
        const QString canonicalRoot = QFileInfo(dirPath).canonicalFilePath();
        const QJsonObject obj = doc.object();
        const QJsonValue epsVal = obj.value(QStringLiteral("entryPoints"));
        if (!canonicalRoot.isEmpty() && epsVal.isObject()) {
            const QJsonObject eps = epsVal.toObject();
            for (auto it = eps.constBegin(); it != eps.constEnd(); ++it) {
                if (!it.value().isString())
                    continue;
                const QString rel = it.value().toString();
                if (rel.isEmpty() || rel.startsWith(QLatin1Char('/'))
                    || rel.split(QLatin1Char('/')).contains(QStringLiteral("..")))
                    continue;
                const QString target = dirPath + QLatin1Char('/') + rel;
                const QFileInfo targetInfo(target);
                if (!targetInfo.exists() && !targetInfo.isSymLink())
                    continue;
                // Check every path component inside the plugin for symlinks escaping canonicalRoot.
                QString walk = dirPath;
                bool hasInternalSymlink = false;
                for (const QString &part : rel.split(QLatin1Char('/'))) {
                    walk += QLatin1Char('/') + part;
                    if (QFileInfo(walk).isSymLink()) {
                        hasInternalSymlink = true;
                        break;
                    }
                }
                const QString canonicalTarget = targetInfo.canonicalFilePath();
                if (hasInternalSymlink || canonicalTarget.isEmpty()
                    || (canonicalTarget != canonicalRoot
                        && !canonicalTarget.startsWith(canonicalRoot + QLatin1Char('/')))) {
                    return fail(QStringLiteral("entry point escapes plugin directory: ") + rel,
                                QStringLiteral("unsafe entry point"));
                }
            }
        }
    }

    row.insert(QStringLiteral("manifest"), doc.toVariant());
    return row;
}

QString rowAsJson(const QVariantMap &row)
{
    QJsonObject obj{
        {QStringLiteral("dir"), row.value(QStringLiteral("dir")).toString()},
        {QStringLiteral("builtin"), row.value(QStringLiteral("builtin")).toBool()},
    };
    const auto manifest = row.constFind(QStringLiteral("manifest"));
    if (manifest != row.cend())
        obj.insert(QStringLiteral("manifest"), QJsonValue::fromVariant(manifest.value()));
    else
        obj.insert(QStringLiteral("error"), row.value(QStringLiteral("error")).toString());

    return QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

} // namespace

struct PluginScanner::SharedState
{
    QMutex mutex;
    PluginScanner *owner = nullptr;
    std::atomic<quint64> generation{0};
};

PluginScanner::PluginScanner(QObject *parent)
    : QObject(parent)
    , m_state(std::make_shared<SharedState>())
    , m_watcher(new QFileSystemWatcher(this))
    , m_watchDebounce(new QTimer(this))
{
    m_state->owner = this;
    m_watchDebounce->setSingleShot(true);
    m_watchDebounce->setInterval(kWatchDebounceMs);
    connect(m_watchDebounce, &QTimer::timeout, this, &PluginScanner::onWatchTick);
    connect(m_watcher, &QFileSystemWatcher::directoryChanged,
            this, [this]() { m_watchDebounce->start(); });
    connect(m_watcher, &QFileSystemWatcher::fileChanged,
            this, [this]() { m_watchDebounce->start(); });
}

PluginScanner::~PluginScanner()
{
    QMutexLocker lock(&m_state->mutex);
    m_state->owner = nullptr;
    m_state->generation.fetch_add(1, std::memory_order_acq_rel);
}

void PluginScanner::watch(const QString &userRoot, const QString &builtinRoot)
{
    m_watchUserRoot = userRoot;
    m_watchBuiltinRoot = builtinRoot;
    m_watchDebounce->stop();
    m_watchSnapshot = syncWatchers();
}

void PluginScanner::unwatch()
{
    m_watchUserRoot.clear();
    m_watchBuiltinRoot.clear();
    m_watchSnapshot.clear();
    m_watchDebounce->stop();
    if (const QStringList dirs = m_watcher->directories(); !dirs.isEmpty())
        m_watcher->removePaths(dirs);
    if (const QStringList files = m_watcher->files(); !files.isEmpty())
        m_watcher->removePaths(files);
}

QByteArray PluginScanner::syncWatchers()
{
    QSet<QString> wantDirs;
    QSet<QString> wantFiles;
    QByteArray snapshot;

    collectRootWatch(m_watchUserRoot, &wantDirs, &wantFiles, &snapshot);
    collectRootWatch(m_watchBuiltinRoot, &wantDirs, &wantFiles, &snapshot);

    const QStringList curDirs = m_watcher->directories();
    const QSet<QString> curDirSet(curDirs.cbegin(), curDirs.cend());
    QStringList removeDirs;
    for (const QString &d : curDirs) {
        if (!wantDirs.contains(d))
            removeDirs << d;
    }
    if (!removeDirs.isEmpty())
        m_watcher->removePaths(removeDirs);

    QStringList addDirs;
    for (const QString &d : wantDirs) {
        if (!curDirSet.contains(d))
            addDirs << d;
    }
    if (!addDirs.isEmpty())
        m_watcher->addPaths(addDirs);

    const QStringList curFiles = m_watcher->files();
    const QSet<QString> curFileSet(curFiles.cbegin(), curFiles.cend());
    QStringList removeFiles;
    for (const QString &f : curFiles) {
        if (!wantFiles.contains(f))
            removeFiles << f;
    }
    if (!removeFiles.isEmpty())
        m_watcher->removePaths(removeFiles);

    QStringList addFiles;
    for (const QString &f : wantFiles) {
        if (!curFileSet.contains(f))
            addFiles << f;
    }
    if (!addFiles.isEmpty())
        m_watcher->addPaths(addFiles);

    return snapshot;
}

void PluginScanner::onWatchTick()
{
    if (m_watchUserRoot.isEmpty() && m_watchBuiltinRoot.isEmpty())
        return;
    const QByteArray next = syncWatchers();
    if (next == m_watchSnapshot)
        return;
    m_watchSnapshot = next;
    emit changed();
}

void PluginScanner::scan(const QString &userRoot, const QString &builtinRoot)
{
    const auto state = m_state;
    const quint64 generation =
        state->generation.fetch_add(1, std::memory_order_acq_rel) + 1;

    QThreadPool::globalInstance()->start([state, generation, userRoot, builtinRoot]() {
        QStringList payloads;
        try {
            const QVariantList rows = scanRoots(userRoot, builtinRoot);
            payloads.reserve(rows.size());
            for (const QVariant &row : rows)
                payloads.append(rowAsJson(row.toMap()));
        } catch (...) {
        }

        QMutexLocker lock(&state->mutex);
        if (!state->owner || state->generation.load(std::memory_order_acquire) != generation)
            return;

        QMetaObject::invokeMethod(
            state->owner,
            [state, generation, payloads = std::move(payloads)]() {
                auto liveOwner = [&]() -> PluginScanner * {
                    // Re-check each step: a slot may delete the scanner or start a new scan.
                    if (state->generation.load(std::memory_order_acquire) != generation)
                        return nullptr;
                    QMutexLocker guard(&state->mutex);
                    return state->owner;
                };

                for (const QString &payload : payloads) {
                    PluginScanner *owner = liveOwner();
                    if (!owner)
                        return;
                    emit owner->entry(payload);
                }
                if (PluginScanner *owner = liveOwner())
                    emit owner->finished();
            },
            Qt::QueuedConnection);
    });
}

QVariantList PluginScanner::scanRoots(const QString &userRoot, const QString &builtinRoot)
{
    QVariantList rows = scanRoot(userRoot, false);
    rows.append(scanRoot(builtinRoot, true));
    return rows;
}

QVariantList PluginScanner::scanRoot(const QString &root, bool builtin)
{
    QVariantList rows;
    // QDir("") resolves to cwd; an empty root must produce no entries.
    if (root.isEmpty() || !QFileInfo(root).isDir())
        return rows;

    const QDir dir(root);
    QFileInfoList children = dir.entryInfoList(
        QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System,
        QDir::NoSort);
    std::sort(children.begin(), children.end(),
              [](const QFileInfo &a, const QFileInfo &b) {
                  return a.fileName() < b.fileName();
              });

    for (const QFileInfo &child : children) {
        const QString name = child.fileName();
        if (name.isEmpty() || name.startsWith(QLatin1Char('.'))
            || name == QStringLiteral("node_modules")
            || name == QStringLiteral("builtin")
            || !child.isDir()) {
            continue;
        }

        const QString dirPath = dir.filePath(name);
        const QString manifestPath = dirPath + QStringLiteral("/manifest.json");
        // isFile() follows symlinks; missing or broken manifests are silently skipped.
        if (!QFileInfo(manifestPath).isFile())
            continue;

        rows.append(readManifestRow(dirPath, manifestPath, builtin));
    }

    return rows;
}
