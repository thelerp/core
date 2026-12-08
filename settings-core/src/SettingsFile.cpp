#include "SettingsFile.h"

#include "Json.h"

#include <QFileInfo>
#include <QLoggingCategory>

#include <algorithm>

Q_LOGGING_CATEGORY(lcSettingsFile, "settingscore.file")

namespace SettingsCore {
namespace {
constexpr int kDefaultDebounceMs = 450;
}

SettingsFile::SettingsFile(QString path, QObject *parent)
    : QObject(parent)
    , m_path(std::move(path))
{
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(kDefaultDebounceMs);
    connect(&m_debounce, &QTimer::timeout, this, &SettingsFile::onDebounceTimeout);

    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this,
            &SettingsFile::onWatcherChanged);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this,
            &SettingsFile::onWatcherChanged);

    m_seenFile = exists();
    updateWatches();
}

bool SettingsFile::exists() const
{
    return QFileInfo::exists(m_path);
}

bool SettingsFile::load(QJsonObject *object, QString *error)
{
    return readJsonObject(m_path, object, error);
}

bool SettingsFile::saveNow(const QJsonObject &object, QString *error)
{
    QByteArray bytes;
    if (!writeJsonObject(m_path, object, error, &bytes)) {
        emit saveFinished(false, *error);
        return false;
    }

    m_lastWritten = bytes;
    m_pending = QJsonObject();
    m_hasPending = false;
    m_seenFile = true;
    m_debounce.stop();
    updateWatches();
    emit saveFinished(true, QString());
    return true;
}

void SettingsFile::scheduleSave(const QJsonObject &object)
{
    m_pending = object;
    m_hasPending = true;
    if (m_savePaused)
        return;
    if (m_debounce.interval() <= 0) {
        onDebounceTimeout();
        return;
    }
    m_debounce.start();
}

void SettingsFile::flush()
{
    if (!m_hasPending || m_savePaused)
        return;
    m_debounce.stop();
    onDebounceTimeout();
}

bool SettingsFile::hasPendingSave() const
{
    return m_hasPending;
}

void SettingsFile::setSavePaused(bool paused)
{
    if (m_savePaused == paused)
        return;
    m_savePaused = paused;
    if (paused) {
        m_debounce.stop();
        return;
    }
    if (!m_hasPending)
        return;
    if (m_debounce.interval() <= 0)
        onDebounceTimeout();
    else
        m_debounce.start();
}

void SettingsFile::setDebounceInterval(int milliseconds)
{
    m_debounce.setInterval(std::max(0, milliseconds));
}

QByteArray SettingsFile::lastWritten() const
{
    return m_lastWritten;
}

void SettingsFile::onDebounceTimeout()
{
    if (!m_hasPending || m_savePaused)
        return;
    QString error;
    if (!saveNow(m_pending, &error))
        qCWarning(lcSettingsFile) << "save failed:" << error;
}

void SettingsFile::onWatcherChanged()
{
    updateWatches();

    QByteArray bytes;
    bool exists = false;
    if (!readBoundedRegularFile(m_path, kMaxConfigFileBytes, false, &bytes, nullptr, &exists)) {
        if (!exists && m_seenFile) {
            m_seenFile = false;
            m_lastWritten.clear();
            emit externalChange();
        }
        return;
    }

    // Ignore self-write echo from the last atomic commit.
    const bool sameAsLastWrite = !m_lastWritten.isEmpty() && bytes == m_lastWritten;
    m_seenFile = true;
    if (sameAsLastWrite)
        return;

    // Clear after an external edit so reverting to the old bytes still notifies.
    m_lastWritten.clear();
    emit externalChange();
}

void SettingsFile::updateWatches()
{
    if (const QStringList files = m_watcher.files(); !files.isEmpty())
        m_watcher.removePaths(files);
    if (const QStringList dirs = m_watcher.directories(); !dirs.isEmpty())
        m_watcher.removePaths(dirs);

    if (QFileInfo::exists(m_path))
        m_watcher.addPath(m_path);

    const QString dir = nearestExistingDir(m_path);
    if (!dir.isEmpty())
        m_watcher.addPath(dir);
}

} // namespace SettingsCore
