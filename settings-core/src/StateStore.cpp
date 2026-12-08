#include "StateStore.h"

#include "SettingsFile.h"

#include <QDir>
#include <QJsonObject>
#include <QJsonValue>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcStateStore, "settingscore.state")

namespace SettingsCore {
namespace {

constexpr int kStateDebounceMs = 500;

bool variantValuesEqual(const QVariant &a, const QVariant &b)
{
    return QJsonValue::fromVariant(a) == QJsonValue::fromVariant(b);
}

QStringList diffMaps(const QVariantMap &before, const QVariantMap &after)
{
    QStringList keys;
    for (auto it = after.cbegin(); it != after.cend(); ++it) {
        if (!before.contains(it.key()) || !variantValuesEqual(before.value(it.key()), it.value()))
            keys.append(it.key());
    }
    for (auto it = before.cbegin(); it != before.cend(); ++it) {
        if (!after.contains(it.key()))
            keys.append(it.key());
    }
    keys.removeDuplicates();
    return keys;
}

} // namespace

QString StateStore::defaultStateHome()
{
    const QByteArray fromEnv = qgetenv("XDG_STATE_HOME");
    if (!fromEnv.isEmpty())
        return QString::fromLocal8Bit(fromEnv);
    return QDir::homePath() + QStringLiteral("/.local/state");
}

QString StateStore::defaultStatePath()
{
    return defaultStateHome() + QStringLiteral("/lerp/state.json");
}

StateStore::StateStore(QObject *parent)
    : QObject(parent)
    , m_stateHome(defaultStateHome())
    , m_path(m_stateHome + QStringLiteral("/lerp/state.json"))
    , m_readOnly(qgetenv("LERP_SETTINGS_READ_ONLY") == "1")
{
    m_retryTimer.setSingleShot(true);
    m_retryTimer.setInterval(500);
    connect(&m_retryTimer, &QTimer::timeout, this, [this]() { loadFromDisk(false); });

    m_file = new SettingsFile(m_path, this);
    m_file->setDebounceInterval(kStateDebounceMs);
    connect(m_file, &SettingsFile::externalChange, this, [this]() { loadFromDisk(false); });
    connect(m_file, &SettingsFile::saveFinished, this,
            [this](bool ok, const QString &message) {
                if (ok)
                    m_dirtyKeys.clear();
                else
                    qCWarning(lcStateStore) << "save failed:" << message;
            });

    loadFromDisk(true);
}

StateStore::~StateStore()
{
    if (!m_readOnly && m_file) {
        m_file->disconnect(this);
        m_file->flush();
    }
}

QVariantMap StateStore::appUsage() const
{
    return m_values.value(QStringLiteral("appUsage")).toMap();
}

QString StateStore::stateHome() const { return m_stateHome; }
QString StateStore::path() const { return m_path; }
bool StateStore::ready() const { return m_ready; }
int StateStore::generation() const { return m_generation; }

QVariant StateStore::get(const QString &key) const
{
    return m_values.value(key);
}

bool StateStore::set(const QString &key, const QVariant &value)
{
    if (key.isEmpty() || m_readOnly)
        return false;
    return patch({{key, value}});
}

bool StateStore::patch(const QVariantMap &values)
{
    if (values.isEmpty() || m_readOnly)
        return false;

    QStringList changedKeys;
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        if (it.key().isEmpty())
            continue;
        if (m_values.contains(it.key())
            && variantValuesEqual(m_values.value(it.key()), it.value()))
            continue;
        m_values.insert(it.key(), it.value());
        m_dirtyKeys.insert(it.key());
        changedKeys.append(it.key());
    }

    if (changedKeys.isEmpty())
        return true;

    scheduleSave();
    bumpGeneration(changedKeys);
    return true;
}

bool StateStore::remove(const QString &key)
{
    if (key.isEmpty() || m_readOnly)
        return false;
    if (!m_values.contains(key))
        return true;

    m_values.remove(key);
    m_dirtyKeys.insert(key);
    scheduleSave();
    bumpGeneration({key});
    return true;
}

bool StateStore::reload()
{
    loadFromDisk(false);
    return m_ready;
}

void StateStore::flush()
{
    if (m_readOnly)
        return;
    m_file->flush();
}

void StateStore::loadFromDisk(bool initial)
{
    const QVariantMap oldValues = m_values;

    auto finish = [&](bool checkDiff) {
        const QStringList changedKeys =
            checkDiff ? diffMaps(oldValues, m_values) : QStringList();
        if (!m_ready) {
            m_ready = true;
            emit readyChanged();
        }
        bumpGeneration(changedKeys);
    };

    QJsonObject raw;
    QString error;
    const bool exists = m_file->load(&raw, &error);

    if (!error.isEmpty()) {
        m_file->setSavePaused(true);
        qCWarning(lcStateStore) << "malformed state.json:" << error;
        finish(!initial);
        scheduleRetry();
        return;
    }

    m_retryAttempts = 0;
    m_retryTimer.stop();

    if (!exists) {
        m_file->setSavePaused(false);
        if (initial)
            m_values.clear();
        finish(!initial);
        return;
    }

    const bool pending = m_file->hasPendingSave();
    const QVariantMap local = pending ? m_values : QVariantMap();
    m_values = raw.toVariantMap();
    if (pending && !m_dirtyKeys.isEmpty()) {
        for (const QString &key : m_dirtyKeys) {
            if (local.contains(key))
                m_values.insert(key, local.value(key));
            else
                m_values.remove(key);
        }
        scheduleSave();
    }
    m_file->setSavePaused(false);
    finish(!initial);
}

void StateStore::scheduleSave()
{
    if (m_readOnly)
        return;
    m_file->scheduleSave(QJsonObject::fromVariantMap(m_values));
}

void StateStore::bumpGeneration(const QStringList &changedKeys)
{
    ++m_generation;
    if (changedKeys.contains(QStringLiteral("appUsage")))
        emit appUsageChanged();
    for (const QString &key : changedKeys)
        emit keyChanged(key);
    emit changed();
    emit generationChanged();
}

void StateStore::scheduleRetry()
{
    if (m_retryTimer.isActive() || m_retryAttempts >= 5)
        return;
    ++m_retryAttempts;
    m_retryTimer.start();
}

} // namespace SettingsCore
