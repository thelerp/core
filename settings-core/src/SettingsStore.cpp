#include "SettingsStore.h"

#include "Defaults.h"
#include "Json.h"
#include "Schema.h"
#include "SettingsFile.h"
#include "SettingsMigration.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonValue>
#include <QMetaType>
#include <QRegularExpression>

namespace SettingsCore {
namespace {

QString xdgConfigHome()
{
    const QByteArray fromEnv = qgetenv("XDG_CONFIG_HOME");
    if (!fromEnv.isEmpty())
        return QString::fromLocal8Bit(fromEnv);
    return QDir::homePath() + QStringLiteral("/.config");
}

} // namespace

SettingsStore::SettingsStore(QObject *parent)
    : QObject(parent)
    , m_configHome(xdgConfigHome())
    , m_path(m_configHome + QStringLiteral("/lerp/config.json"))
    , m_readOnly(qgetenv("LERP_SETTINGS_READ_ONLY") == "1")
{
    m_retryTimer.setSingleShot(true);
    m_retryTimer.setInterval(500);
    connect(&m_retryTimer, &QTimer::timeout, this, [this]() { loadFromDisk(false); });
    connect(&m_overlayWatcher, &QFileSystemWatcher::fileChanged,
            this, &SettingsStore::overlayChanged);
    connect(&m_overlayWatcher, &QFileSystemWatcher::directoryChanged,
            this, &SettingsStore::overlayChanged);

    m_file = new SettingsFile(m_path, this);
    connect(m_file, &SettingsFile::externalChange, this, [this]() { loadFromDisk(false); });
    connect(m_file, &SettingsFile::saveFinished, this,
            [this](bool ok, const QString &message) {
                if (ok) {
                    m_dirtyKeys.clear();
                    m_resetSections.clear();
                } else {
                    addDiagnostic(QStringLiteral("config.save"), m_path, message);
                }
            });

    resetToDefaults();
    loadFromDisk(true);
}

SettingsStore::~SettingsStore() = default;

QVariantMap SettingsStore::appearance() const { return m_values.value(QStringLiteral("appearance")); }
QVariantMap SettingsStore::glass() const { return m_values.value(QStringLiteral("glass")); }
QVariantMap SettingsStore::bar() const { return m_values.value(QStringLiteral("bar")); }
QVariantMap SettingsStore::dock() const { return m_values.value(QStringLiteral("dock")); }
QVariantMap SettingsStore::widgets() const { return m_values.value(QStringLiteral("widgets")); }
QVariantMap SettingsStore::tokens() const { return m_values.value(QStringLiteral("tokens")); }
QVariantMap SettingsStore::plugins() const { return m_values.value(QStringLiteral("plugins")); }
QVariantMap SettingsStore::titlebars() const { return m_values.value(QStringLiteral("titlebars")); }

QString SettingsStore::configHome() const { return m_configHome; }
QString SettingsStore::path() const { return m_path; }
bool SettingsStore::ready() const { return m_ready; }
int SettingsStore::generation() const { return m_generation; }
int SettingsStore::schemaVersion() const { return Defaults::instance().schemaVersion(); }
QVariantList SettingsStore::diagnostics() const { return m_diagnostics; }

QVariant SettingsStore::get(const QString &section, const QString &key) const
{
    if (!knownSection(section))
        return {};
    if (const QVariantMap values = m_values.value(section); values.contains(key))
        return values.value(key);
    return m_quarantineSections.value(section).value(key);
}

bool SettingsStore::set(const QString &section, const QString &key,
                        const QVariant &value)
{
    return knownSection(section) && patch(section, {{key, value}});
}

bool SettingsStore::patch(const QString &section, const QVariantMap &values)
{
    if (m_readOnly || !knownSection(section) || values.isEmpty())
        return false;

    bool accepted = false;
    QVariantMap &current = m_values[section];
    const QVariantMap defaults = Defaults::instance().section(section);

    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        const QString key = it.key();
        if (!Schema::instance().knows(section, key)) {
            m_quarantineSections[section].insert(key, it.value());
            m_dirtyKeys[section].insert(key);
            accepted = true;
            continue;
        }

        const QVariant fallback =
            current.contains(key) ? current.value(key) : defaults.value(key);
        bool ok = true;
        bool normalized = false;
        QString code;
        QString message;
        const QVariant value = coerceValue(section, key, it.value(), fallback,
                                           &ok, &normalized, &code, &message);
        if (!ok || (normalized && !code.isEmpty()))
            addDiagnostic(code, section + QLatin1Char('.') + key, message);
        if (!ok)
            continue;

        current.insert(key, value);
        m_dirtyKeys[section].insert(key);
        accepted = true;
    }

    if (!accepted)
        return false;

    scheduleSave();
    bumpGeneration();
    return true;
}

bool SettingsStore::reset(const QString &section)
{
    if (m_readOnly || !knownSection(section))
        return false;
    m_values.insert(section, Defaults::instance().section(section));
    m_quarantineSections.remove(section);
    m_resetSections.insert(section);
    m_dirtyKeys.remove(section);

    // Strip the section from per-monitor overlays so defaults take effect everywhere.
    const QString monitorsRoot = m_configHome + QStringLiteral("/lerp/monitors");
    const QStringList screens = QDir(monitorsRoot).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    bool overlaysOk = true;
    bool watchesDirty = false;
    for (const QString &screen : screens) {
        const QString path = monitorsRoot + QLatin1Char('/') + screen
            + QStringLiteral("/config.json");
        QJsonObject overlay;
        QString error;
        const bool exists = readJsonObject(path, &overlay, &error);
        if (!error.isEmpty()) {
            addDiagnostic(QStringLiteral("monitor.parse"), path, error);
            overlaysOk = false;
            continue;
        }
        if (!exists || !overlay.contains(section))
            continue;
        overlay.remove(section);
        if (overlay.isEmpty()) {
            if (!QFile::remove(path)) {
                addDiagnostic(QStringLiteral("monitor.reset"), path,
                              QStringLiteral("could not remove overlay file"));
                overlaysOk = false;
                continue;
            }
            m_overlayCache.remove(path);
            if (updateOverlayFingerprintForPath(path, QByteArrayLiteral("missing")))
                watchesDirty = true;
            continue;
        }
        if (!writeJsonObject(path, overlay, &error)) {
            addDiagnostic(QStringLiteral("monitor.reset"), path, error);
            overlaysOk = false;
            continue;
        }
        m_overlayCache.insert(path, OverlayCacheEntry{true, overlay, {}});
        if (updateOverlayFingerprintForPath(path, overlayFingerprint(path)))
            watchesDirty = true;
    }
    if (watchesDirty)
        refreshOverlayWatches();

    scheduleSave();
    bumpGeneration();
    return overlaysOk;
}

bool SettingsStore::reload()
{
    loadFromDisk(false);
    return m_ready;
}

void SettingsStore::flush()
{
    if (m_readOnly)
        return;
    m_file->flush();
}

QVariantMap SettingsStore::defaults(const QString &section) const
{
    if (!Defaults::instance().contains(section))
        return {};
    return Defaults::instance().section(section);
}

QVariantMap SettingsStore::forScreen(const QString &section,
                                     const QString &screenName)
{
    if (!knownSection(section)) {
        addDiagnostic(QStringLiteral("monitor.section"), section,
                      QStringLiteral("unknown settings section"));
        return {};
    }

    const QString cacheKey = section + QLatin1Char('\0') + screenName;
    if (const auto cached = m_forScreenCache.constFind(cacheKey);
        cached != m_forScreenCache.cend()) {
        return cached.value();
    }

    QVariantMap result = m_values.value(section);
    QVariantList globalKeys;
    for (const QString &key : Schema::instance().globalOnlyKeys(section))
        globalKeys.append(key);
    result.insert(QStringLiteral("_globalOnly"), globalKeys);
    result.insert(QStringLiteral("_screen"), screenName);
    result.insert(QStringLiteral("_overlay"), false);

    if (screenName.trimmed().isEmpty()) {
        m_forScreenCache.insert(cacheKey, result);
        return result;
    }

    const QString overlayPath = monitorPath(screenName);
    if (overlayPath.isEmpty()) {
        addDiagnostic(QStringLiteral("monitor.name"), screenName,
                      QStringLiteral("invalid monitor name"));
        return result;
    }
    watchOverlay(screenName, overlayPath);

    const OverlayCacheEntry &entry = cachedOverlay(overlayPath);
    if (!entry.error.isEmpty()) {
        addDiagnostic(QStringLiteral("monitor.parse"), overlayPath, entry.error);
        m_forScreenCache.insert(cacheKey, result);
        return result;
    }
    const QJsonValue sectionValue = entry.root.value(section);
    if (!entry.exists || !sectionValue.isObject()) {
        m_forScreenCache.insert(cacheKey, result);
        return result;
    }

    const QJsonObject overlay = sectionValue.toObject();
    bool applied = false;
    for (auto it = overlay.begin(); it != overlay.end(); ++it) {
        const QString &key = it.key();
        if (!Schema::instance().knows(section, key)
            || Schema::instance().isGlobalOnly(section, key))
            continue;

        bool ok = true;
        bool normalized = false;
        QString code;
        QString message;
        const QVariant value = coerceValue(section, key, it.value().toVariant(),
                                           result.value(key), &ok, &normalized,
                                           &code, &message);
        if (!ok || (normalized && !code.isEmpty())) {
            addDiagnostic(code, overlayPath + QLatin1Char(':') + section
                                   + QLatin1Char('.') + key,
                          message);
        }
        if (!ok)
            continue;
        result.insert(key, value);
        applied = true;
    }

    result.insert(QStringLiteral("_overlay"), applied);
    m_forScreenCache.insert(cacheKey, result);
    return result;
}

bool SettingsStore::setForScreen(const QString &section,
                                 const QString &screenName,
                                 const QString &key, const QVariant &value)
{
    if (m_readOnly)
        return false;
    if (!knownSection(section)) {
        addDiagnostic(QStringLiteral("monitor.section"), section,
                      QStringLiteral("unknown settings section"));
        return false;
    }
    if (!Schema::instance().knows(section, key)) {
        addDiagnostic(QStringLiteral("config.unknown-key"),
                      section + QLatin1Char('.') + key,
                      QStringLiteral("unknown settings key"));
        return false;
    }
    if (Schema::instance().isGlobalOnly(section, key))
        return set(section, key, value);

    const QString overlayPath = monitorPath(screenName);
    if (overlayPath.isEmpty()) {
        addDiagnostic(QStringLiteral("monitor.name"), screenName,
                      QStringLiteral("invalid monitor name"));
        return false;
    }

    QJsonObject root;
    QString error;
    readJsonObject(overlayPath, &root, &error);
    if (!error.isEmpty()) {
        addDiagnostic(QStringLiteral("monitor.parse"), overlayPath, error);
        return false;
    }

    const QVariant fallback = m_values.value(section).value(key);
    bool ok = true;
    bool normalized = false;
    QString code;
    QString message;
    const QVariant normalizedValue = coerceValue(section, key, value, fallback,
                                                 &ok, &normalized, &code, &message);
    if (!ok || (normalized && !code.isEmpty())) {
        addDiagnostic(code, overlayPath + QLatin1Char(':') + section
                               + QLatin1Char('.') + key,
                      message);
    }
    if (!ok)
        return false;

    if (root.contains(section) && !root.value(section).isObject()) {
        addDiagnostic(QStringLiteral("monitor.type"), overlayPath + QLatin1Char(':') + section,
                      QStringLiteral("expected an object; refusing to overwrite the section"));
        return false;
    }
    QJsonObject sectionObject = root.value(section).toObject();
    sectionObject.insert(key, QJsonValue::fromVariant(normalizedValue));
    root.insert(section, sectionObject);
    root.insert(QStringLiteral("_version"), Defaults::instance().schemaVersion());

    if (!writeJsonObject(overlayPath, root, &error)) {
        addDiagnostic(QStringLiteral("monitor.save"), overlayPath, error);
        return false;
    }

    m_overlayCache.insert(overlayPath, OverlayCacheEntry{true, root, {}});
    if (updateOverlayFingerprintForPath(overlayPath, overlayFingerprint(overlayPath)))
        refreshOverlayWatches();

    bumpGeneration();
    return true;
}

const SettingsStore::OverlayCacheEntry &SettingsStore::cachedOverlay(const QString &path)
{
    if (const auto it = m_overlayCache.constFind(path); it != m_overlayCache.cend())
        return it.value();
    OverlayCacheEntry entry;
    entry.exists = readJsonObject(path, &entry.root, &entry.error);
    return m_overlayCache.insert(path, std::move(entry)).value();
}

bool SettingsStore::updateOverlayFingerprintForPath(const QString &path,
                                                    const QByteArray &fingerprint)
{
    bool matched = false;
    for (auto it = m_overlayFingerprints.begin(); it != m_overlayFingerprints.end(); ++it) {
        if (monitorPath(it.key()) == path) {
            it.value() = fingerprint;
            matched = true;
        }
    }
    return matched;
}

QByteArray SettingsStore::overlayFingerprint(const QString &path) const
{
    QFile file(path);
    if (!file.exists())
        return QByteArrayLiteral("missing");
    if (!file.open(QIODevice::ReadOnly))
        return QByteArrayLiteral("unreadable");
    return QByteArrayLiteral("file:") + file.readAll();
}

void SettingsStore::watchOverlay(const QString &screenName, const QString &path)
{
    if (m_overlayFingerprints.contains(screenName))
        return;
    m_overlayFingerprints.insert(screenName, overlayFingerprint(path));
    refreshOverlayWatches();
}

void SettingsStore::refreshOverlayWatches()
{
    if (const QStringList files = m_overlayWatcher.files(); !files.isEmpty())
        m_overlayWatcher.removePaths(files);
    if (const QStringList dirs = m_overlayWatcher.directories(); !dirs.isEmpty())
        m_overlayWatcher.removePaths(dirs);

    QSet<QString> paths;
    for (auto it = m_overlayFingerprints.cbegin(); it != m_overlayFingerprints.cend(); ++it) {
        const QString path = monitorPath(it.key());
        if (QFileInfo::exists(path))
            paths.insert(path);
        const QString dir = nearestExistingDir(path);
        if (!dir.isEmpty())
            paths.insert(dir);
    }
    if (!paths.isEmpty())
        m_overlayWatcher.addPaths(paths.values());
}

void SettingsStore::overlayChanged()
{
    refreshOverlayWatches();
    bool anyChanged = false;
    for (auto it = m_overlayFingerprints.begin(); it != m_overlayFingerprints.end(); ++it) {
        const QString path = monitorPath(it.key());
        const QByteArray next = overlayFingerprint(path);
        if (next == it.value())
            continue;
        it.value() = next;
        m_overlayCache.remove(path);
        anyChanged = true;
    }
    if (anyChanged)
        bumpGeneration();
}

QStringList SettingsStore::globalOnly(const QString &section) const
{
    return Schema::instance().globalOnlyKeys(section);
}

QString SettingsStore::monitorPath(const QString &screenName) const
{
    const QString name = screenName.trimmed();
    if (name.isEmpty() || name == QLatin1String(".") || name == QLatin1String("..")
        || name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\')))
        return {};

    static const QRegularExpression unsafe(QStringLiteral("[^A-Za-z0-9._-]"));
    QString safe = name;
    safe.replace(unsafe, QStringLiteral("_"));
    if (safe.isEmpty() || safe.size() > 100)
        return {};

    return m_configHome + QStringLiteral("/lerp/monitors/") + safe
        + QStringLiteral("/config.json");
}

void SettingsStore::loadFromDisk(bool initial)
{
    clearDiagnostics();
    m_overlayCache.clear();

    auto finish = [&]() {
        if (!m_ready) {
            m_ready = true;
            emit readyChanged();
        }
        bumpGeneration();
    };

    QJsonObject raw;
    QString error;
    const bool exists = m_file->load(&raw, &error);

    if (!error.isEmpty()) {
        // Pause saves until the file parses again so a partial external edit is not overwritten.
        m_file->setSavePaused(true);
        addDiagnostic(QStringLiteral("config.parse"), m_path, error);
        if (initial)
            resetToDefaults();
        finish();
        scheduleRetry();
        return;
    }

    m_retryAttempts = 0;
    m_retryTimer.stop();

    if (!exists) {
        m_file->setSavePaused(false);
        if (initial)
            resetToDefaults();
        else
            addDiagnostic(QStringLiteral("config.missing"), m_path,
                          QStringLiteral("config.json disappeared; keeping the current values"));
        finish();
        return;
    }

    const bool pending = m_file->hasPendingSave();
    const QJsonObject local = pending ? buildObject() : QJsonObject();
    bool changed = false;
    const QJsonObject working = SettingsMigration::migrateDocument(raw, &changed);
    applyObject(working, &changed);
    if (pending && (!m_dirtyKeys.isEmpty() || !m_resetSections.isEmpty())) {
        QJsonObject merged = buildObject();
        for (const QString &section : m_resetSections)
            merged.insert(section, local.value(section));
        for (auto it = m_dirtyKeys.cbegin(); it != m_dirtyKeys.cend(); ++it) {
            if (m_resetSections.contains(it.key()))
                continue;
            QJsonObject target = merged.value(it.key()).toObject();
            const QJsonObject source = local.value(it.key()).toObject();
            for (const QString &key : it.value()) {
                if (source.contains(key))
                    target.insert(key, source.value(key));
                else
                    target.remove(key);
            }
            merged.insert(it.key(), target);
        }
        applyObject(merged, &changed);
    }
    if (changed || pending)
        scheduleSave();
    m_file->setSavePaused(false);
    finish();
}

void SettingsStore::resetToDefaults()
{
    m_values.clear();
    m_quarantineSections.clear();
    m_topQuarantine.clear();
    for (const QString &section : Defaults::instance().sections())
        m_values.insert(section, Defaults::instance().section(section));
}

void SettingsStore::applyObject(const QJsonObject &object, bool *changed)
{
    QHash<QString, QVariantMap> values;
    QHash<QString, QVariantMap> quarantine;
    QVariantMap top;
    const Defaults &defaults = Defaults::instance();

    for (const QString &section : defaults.sections()) {
        if (!object.contains(section)) {
            values.insert(section, defaults.section(section));
            continue;
        }
        QVariantMap sectionQuarantine;
        const QJsonValue value = object.value(section);
        if (value.isObject()) {
            values.insert(section, parseSection(section, value.toObject(),
                                                &sectionQuarantine, changed));
        } else {
            addDiagnostic(QStringLiteral("config.type"), section,
                          QStringLiteral("expected an object; section reset to defaults"));
            values.insert(section, defaults.section(section));
            *changed = true;
        }
        if (!sectionQuarantine.isEmpty())
            quarantine.insert(section, sectionQuarantine);
    }

    for (auto it = object.begin(); it != object.end(); ++it) {
        if (it.key() == QLatin1String("_version") || defaults.contains(it.key()))
            continue;
        top.insert(it.key(), it.value().toVariant());
    }

    m_values = values;
    m_quarantineSections = quarantine;
    m_topQuarantine = top;
}

QVariantMap SettingsStore::parseSection(const QString &section,
                                        const QJsonObject &raw,
                                        QVariantMap *quarantine, bool *changed)
{
    const QVariantMap defaults = Defaults::instance().section(section);
    QVariantMap out;

    for (auto it = defaults.begin(); it != defaults.end(); ++it) {
        const QString key = it.key();
        if (!raw.contains(key)) {
            out.insert(key, it.value());
            continue;
        }

        bool ok = true;
        bool normalized = false;
        QString code;
        QString message;
        const QVariant value = coerceValue(section, key, raw.value(key).toVariant(),
                                           it.value(), &ok, &normalized, &code, &message);
        if (!ok || (normalized && !code.isEmpty()))
            addDiagnostic(code, section + QLatin1Char('.') + key, message);
        if (!ok) {
            out.insert(key, it.value());
            *changed = true;
            continue;
        }
        out.insert(key, value);
        if (normalized)
            *changed = true;
    }

    for (auto it = raw.begin(); it != raw.end(); ++it) {
        if (!defaults.contains(it.key()))
            quarantine->insert(it.key(), it.value().toVariant());
    }

    return out;
}

QVariant SettingsStore::coerceValue(const QString &section, const QString &path,
                                    const QVariant &value,
                                    const QVariant &fallback, bool *ok,
                                    bool *normalized, QString *code,
                                    QString *message) const
{
    const ValueType type = Schema::instance().typeOf(section, path, fallback);
    if (section == QLatin1String("glass") && type == ValueType::Bool) {
        bool rawIsBool = false;
        const bool result = SettingsMigration::glassBool(path, value, &rawIsBool);
        *ok = true;
        *normalized = !rawIsBool;
        code->clear();
        message->clear();
        return result;
    }

    if (type == ValueType::Object) {
        if (value.typeId() != QMetaType::QVariantMap) {
            *ok = false;
            *normalized = false;
            *code = QStringLiteral("config.type");
            *message = QStringLiteral("%1: expected object").arg(path);
            return fallback;
        }
        *ok = true;
        return mergeNested(section, path, fallback.toMap(), value.toMap(), ok,
                           normalized, code, message);
    }

    const Schema::Result result =
        Schema::instance().coerce(section, path, value, fallback);
    *ok = result.ok;
    *normalized = result.normalized;
    *code = result.code;
    *message = result.message;
    return result.value;
}

QVariantMap SettingsStore::mergeNested(const QString &section,
                                       const QString &path,
                                       const QVariantMap &defaults,
                                       const QVariantMap &values, bool *ok,
                                       bool *normalized, QString *code,
                                       QString *message) const
{
    *ok = true;
    *normalized = false;
    code->clear();
    message->clear();

    auto recordError = [&](const QString &c, const QString &m) {
        if (code->isEmpty()) {
            *code = c;
            *message = m;
        }
    };

    QVariantMap out;
    for (auto it = defaults.begin(); it != defaults.end(); ++it) {
        const QString key = it.key();
        const QString childPath =
            path.isEmpty() ? key : path + QLatin1Char('.') + key;

        if (!values.contains(key)) {
            out.insert(key, it.value());
            continue;
        }

        const QVariant raw = values.value(key);
        bool childOk = true;
        bool childNormalized = false;
        QString childCode;
        QString childMessage;

        if (it.value().typeId() == QMetaType::QVariantMap) {
            if (raw.typeId() != QMetaType::QVariantMap) {
                out.insert(key, it.value());
                *normalized = true;
                recordError(QStringLiteral("config.type"),
                            QStringLiteral("%1: expected object").arg(childPath));
                continue;
            }
            const QVariantMap merged =
                mergeNested(section, childPath, it.value().toMap(), raw.toMap(),
                            &childOk, &childNormalized, &childCode, &childMessage);
            out.insert(key, merged);
            if (childNormalized)
                *normalized = true;
            if (!childOk) {
                *ok = false;
                recordError(childCode, childMessage);
            }
            continue;
        }

        const QVariant coerced =
            coerceValue(section, childPath, raw, it.value(), &childOk,
                        &childNormalized, &childCode, &childMessage);
        if (!childOk) {
            out.insert(key, it.value());
            *normalized = true;
            recordError(childCode, childMessage);
        } else {
            out.insert(key, coerced);
            if (childNormalized) {
                *normalized = true;
                if (!childCode.isEmpty())
                    recordError(childCode, childMessage);
            }
        }
    }

    // Unknown keys inside an object survive untouched.
    for (auto it = values.begin(); it != values.end(); ++it) {
        if (!defaults.contains(it.key()))
            out.insert(it.key(), it.value());
    }

    return out;
}

QJsonObject SettingsStore::buildObject() const
{
    QJsonObject out;
    out.insert(QStringLiteral("_version"), Defaults::instance().schemaVersion());

    for (const QString &section : Defaults::instance().sections()) {
        QJsonObject sectionObject =
            QJsonObject::fromVariantMap(m_values.value(section));
        const QVariantMap quarantine = m_quarantineSections.value(section);
        for (auto it = quarantine.begin(); it != quarantine.end(); ++it) {
            if (!sectionObject.contains(it.key()))
                sectionObject.insert(it.key(), QJsonValue::fromVariant(it.value()));
        }
        out.insert(section, sectionObject);
    }

    for (auto it = m_topQuarantine.begin(); it != m_topQuarantine.end(); ++it) {
        if (!out.contains(it.key()))
            out.insert(it.key(), QJsonValue::fromVariant(it.value()));
    }

    return out;
}

bool SettingsStore::knownSection(const QString &section) const
{
    return Defaults::instance().contains(section);
}

void SettingsStore::scheduleSave()
{
    if (m_readOnly)
        return;
    m_file->scheduleSave(buildObject());
}

void SettingsStore::bumpGeneration()
{
    m_forScreenCache.clear();
    ++m_generation;
    // Emit changed() before generationChanged() so QML section bindings update
    // before generation listeners read them.
    emit changed();
    emit generationChanged();
}

void SettingsStore::scheduleRetry()
{
    if (m_retryTimer.isActive())
        return;
    if (m_retryAttempts >= 5) {
        addDiagnostic(QStringLiteral("config.retry"), m_path,
                      QStringLiteral("giving up on malformed config after 5 "
                                     "retries; edit the file or reload()"));
        return;
    }
    ++m_retryAttempts;
    m_retryTimer.start();
}

void SettingsStore::clearDiagnostics()
{
    if (m_diagnostics.isEmpty())
        return;
    m_diagnostics.clear();
    emit diagnosticsChanged();
}

void SettingsStore::addDiagnostic(const QString &code, const QString &path,
                                  const QString &message)
{
    if (code.isEmpty() && message.isEmpty())
        return;

    const QVariantMap entry = {
        {QStringLiteral("code"), code},
        {QStringLiteral("path"), path},
        {QStringLiteral("message"), message},
    };
    if (m_diagnostics.contains(entry))
        return;
    if (m_diagnostics.size() >= 128)
        m_diagnostics.removeFirst();
    m_diagnostics.append(entry);
    emit diagnosticsChanged();
}

} // namespace SettingsCore
