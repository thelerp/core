#include "SettingsStore.h"

#include "Defaults.h"
#include "Json.h"
#include "Schema.h"
#include "SchemaKeys.h"
#include "SettingsFile.h"

#include <QDBusAbstractAdaptor>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusServiceWatcher>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QJsonValue>
#include <QMetaType>
#include <QRegularExpression>

namespace SettingsCore {
namespace {

constexpr auto kDBusPath = "/org/lerp/Settings";
constexpr auto kDBusInterface = "org.lerp.Settings";

QString xdgConfigHome()
{
    const QByteArray fromEnv = qgetenv("XDG_CONFIG_HOME");
    if (!fromEnv.isEmpty())
        return QString::fromLocal8Bit(fromEnv);
    return QDir::homePath() + QStringLiteral("/.config");
}

QString resolveSystemConfigPath()
{
    const QString fromEnv = qEnvironmentVariable("LERP_SYSTEM_CONFIG").trimmed();
    if (!fromEnv.isEmpty())
        return fromEnv;
    return QStringLiteral("/etc/lerp/config.json");
}

QString resolveLocksFilePath()
{
    const QString fromEnv = qEnvironmentVariable("LERP_LOCKS_FILE").trimmed();
    if (!fromEnv.isEmpty())
        return fromEnv;
    return QStringLiteral("/etc/lerp/locks.json");
}

QString resolveDBusServiceName()
{
    const QByteArray override = qgetenv("LERP_SETTINGS_DBUS_SERVICE");
    if (!override.isEmpty()) {
        const QString name = QString::fromLocal8Bit(override).trimmed();
        if (name == QLatin1String("none") || name == QLatin1String("0"))
            return {};
        return name;
    }
    return QStringLiteral("org.lerp.Settings");
}

QString encodeJsonObject(const QJsonObject &obj)
{
    return QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

QString encodeJsonValue(const QVariant &value)
{
    const QByteArray wrapped =
        QJsonDocument(QJsonArray{QJsonValue::fromVariant(value)}).toJson(QJsonDocument::Compact);
    if (wrapped.size() >= 2 && wrapped.front() == '[' && wrapped.back() == ']')
        return QString::fromUtf8(wrapped.mid(1, wrapped.size() - 2));
    return QStringLiteral("null");
}

QVariant decodeJsonValue(const QString &json, bool *ok)
{
    QJsonParseError error;
    const QByteArray wrapped = QByteArrayLiteral("[") + json.toUtf8() + QByteArrayLiteral("]");
    const QJsonDocument doc = QJsonDocument::fromJson(wrapped, &error);
    if (error.error != QJsonParseError::NoError || !doc.isArray() || doc.array().size() != 1) {
        if (ok)
            *ok = false;
        return {};
    }
    if (ok)
        *ok = true;
    return doc.array().at(0).toVariant();
}

QJsonObject decodeJsonObject(const QString &json, bool *ok)
{
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) {
        if (ok)
            *ok = false;
        return {};
    }
    if (ok)
        *ok = true;
    return doc.object();
}

bool variantValuesEqual(const QVariant &a, const QVariant &b)
{
    return QJsonValue::fromVariant(a) == QJsonValue::fromVariant(b);
}

QStringList diffSectionMaps(const QVariantMap &oldValues, const QVariantMap &newValues,
                            const QVariantMap &oldQuarantine, const QVariantMap &newQuarantine)
{
    QStringList keys;
    auto collectDiff = [&keys](const QVariantMap &before, const QVariantMap &after) {
        for (auto it = after.cbegin(); it != after.cend(); ++it) {
            if (!before.contains(it.key()) || !variantValuesEqual(before.value(it.key()), it.value()))
                keys.append(it.key());
        }
        for (auto it = before.cbegin(); it != before.cend(); ++it) {
            if (!after.contains(it.key()))
                keys.append(it.key());
        }
    };
    collectDiff(oldValues, newValues);
    collectDiff(oldQuarantine, newQuarantine);
    keys.removeDuplicates();
    return keys;
}

} // namespace

class SettingsDBusAdaptor : public QDBusAbstractAdaptor
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.lerp.Settings")

public:
    explicit SettingsDBusAdaptor(SettingsStore *store)
        : QDBusAbstractAdaptor(store)
        , m_store(store)
    {
    }

public slots:
    QString Get(const QString &section, const QString &key) const
    {
        return encodeJsonValue(m_store->get(section, key));
    }

    QString GetSection(const QString &section) const
    {
        if (!m_store->knownSection(section))
            return QStringLiteral("{}");
        return encodeJsonObject(m_store->buildSectionObject(section));
    }

    bool Set(const QString &section, const QString &key, const QString &valueJson)
    {
        bool ok = false;
        const QVariant value = decodeJsonValue(valueJson, &ok);
        return ok && m_store->set(section, key, value);
    }

    bool Patch(const QString &section, const QString &valuesJson)
    {
        bool ok = false;
        const QJsonObject obj = decodeJsonObject(valuesJson, &ok);
        return ok && m_store->patch(section, obj.toVariantMap());
    }

    bool PatchBatch(const QString &patchesJson)
    {
        bool ok = false;
        const QJsonObject obj = decodeJsonObject(patchesJson, &ok);
        return ok && m_store->patchBatch(obj.toVariantMap());
    }

    bool Reset(const QString &section)
    {
        return m_store->reset(section);
    }

    bool SetForScreen(const QString &section, const QString &screenName,
                      const QString &key, const QString &valueJson)
    {
        bool ok = false;
        const QVariant value = decodeJsonValue(valueJson, &ok);
        return ok && m_store->setForScreen(section, screenName, key, value);
    }

    void Flush()
    {
        m_store->flush();
    }

signals:
    void SectionChanged(const QString &section, const QString &json);
    void KeyChanged(const QString &section, const QString &key, const QString &json);

private:
    SettingsStore *m_store = nullptr;
};

SettingsStore::SettingsStore(QObject *parent)
    : QObject(parent)
    , m_configHome(xdgConfigHome())
    , m_path(m_configHome + QStringLiteral("/lerp/config.json"))
    , m_systemConfigPath(resolveSystemConfigPath())
    , m_locksFilePath(resolveLocksFilePath())
    , m_readOnly(qgetenv("LERP_SETTINGS_READ_ONLY") == "1")
    , m_dbusService(resolveDBusServiceName())
{
    m_retryTimer.setSingleShot(true);
    m_retryTimer.setInterval(500);
    connect(&m_retryTimer, &QTimer::timeout, this, [this]() { loadFromDisk(false, true); });
    connect(&m_overlayWatcher, &QFileSystemWatcher::fileChanged,
            this, &SettingsStore::overlayChanged);
    connect(&m_overlayWatcher, &QFileSystemWatcher::directoryChanged,
            this, &SettingsStore::overlayChanged);

    m_file = new SettingsFile(m_path, this);
    connect(m_file, &SettingsFile::externalChange, this, [this]() { loadFromDisk(false, true); });
    connect(m_file, &SettingsFile::saveFinished, this,
            [this](bool ok, const QString &message) {
                if (ok) {
                    m_seenUserFile = true;
                    m_dirtyKeys.clear();
                    m_resetSections.clear();
                } else {
                    addDiagnostic(QStringLiteral("config.save"), m_path, message);
                }
            });

    loadFromDisk(true, false);
    initDBus();
}

SettingsStore::~SettingsStore()
{
    if (!m_readOnly && m_file) {
        m_file->disconnect(this);
        m_file->flush();
    }
    if (m_dbusServiceRegistered || m_dbusObjectRegistered) {
        QDBusConnection bus = QDBusConnection::sessionBus();
        if (m_dbusServiceRegistered)
            bus.unregisterService(m_dbusService);
        if (m_dbusObjectRegistered)
            bus.unregisterObject(QString::fromLatin1(kDBusPath));
    }
}

void SettingsStore::initDBus()
{
    if (m_dbusService.isEmpty())
        return;

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;

    if (!m_readOnly) {
        m_dbusAdaptor = new SettingsDBusAdaptor(this);
        if (bus.registerObject(QString::fromLatin1(kDBusPath), this,
                               QDBusConnection::ExportAdaptors)) {
            m_dbusObjectRegistered = true;
            m_dbusServiceRegistered = bus.registerService(m_dbusService);
            if (!m_dbusServiceRegistered) {
                m_dbusWatcher = new QDBusServiceWatcher(
                    m_dbusService, bus,
                    QDBusServiceWatcher::WatchForUnregistration, this);
                auto tryClaim = [this]() {
                    if (m_dbusServiceRegistered || !m_dbusObjectRegistered)
                        return;
                    QDBusConnection session = QDBusConnection::sessionBus();
                    if (!session.isConnected())
                        return;
                    if (session.registerService(m_dbusService)) {
                        m_dbusServiceRegistered = true;
                        if (m_dbusWatcher) {
                            m_dbusWatcher->deleteLater();
                            m_dbusWatcher = nullptr;
                        }
                    }
                };
                connect(m_dbusWatcher, &QDBusServiceWatcher::serviceUnregistered, this, tryClaim);
                tryClaim();
            }
        }
        return;
    }

    m_dbusWatcher = new QDBusServiceWatcher(
        m_dbusService, bus,
        QDBusServiceWatcher::WatchForRegistration | QDBusServiceWatcher::WatchForUnregistration,
        this);
    connect(m_dbusWatcher, &QDBusServiceWatcher::serviceRegistered, this, [this]() {
        m_dbusPeerPresent = true;
        m_dbusPeerKnown = true;
    });
    connect(m_dbusWatcher, &QDBusServiceWatcher::serviceUnregistered, this, [this]() {
        m_dbusPeerPresent = false;
        m_dbusPeerKnown = true;
    });

    m_dbusSubscribed = bus.connect(m_dbusService, QString::fromLatin1(kDBusPath),
                                   QString::fromLatin1(kDBusInterface),
                                   QStringLiteral("SectionChanged"),
                                   this, SLOT(onDBusSectionChanged(QString,QString)));

    QDBusMessage msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("NameHasOwner"));
    msg << m_dbusService;
    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg, 1000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ReplyMessage) {
                    m_dbusPeerPresent = reply.arguments().value(0).toBool();
                    m_dbusPeerKnown = true;
                }
            });
}

bool SettingsStore::canForwardDBus() const
{
    if (m_dbusService.isEmpty())
        return false;
    if (!QDBusConnection::sessionBus().isConnected())
        return false;
    return !m_dbusPeerKnown || m_dbusPeerPresent;
}

void SettingsStore::sendDBusAsync(const QString &method, const QVariantList &args)
{
    QDBusMessage msg = QDBusMessage::createMethodCall(
        m_dbusService, QString::fromLatin1(kDBusPath),
        QString::fromLatin1(kDBusInterface), method);
    msg.setArguments(args);
    auto *watcher = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(msg, 3000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, method](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ErrorMessage) {
                    addDiagnostic(QStringLiteral("dbus.call"), method,
                                  reply.errorMessage().isEmpty() ? reply.errorName()
                                                                 : reply.errorMessage());
                }
            });
}

void SettingsStore::onDBusSectionChanged(const QString &section, const QString &json)
{
    if (!m_readOnly || !knownSection(section))
        return;

    m_dbusPeerPresent = true;
    m_dbusPeerKnown = true;

    bool ok = false;
    const QJsonObject obj = decodeJsonObject(json, &ok);
    if (!ok)
        return;

    const QVariantMap oldSection = m_values.value(section);
    const QVariantMap oldQuarantine = m_quarantineSections.value(section);
    QVariantMap nextQuarantine;
    bool normalized = false;
    const QVariantMap nextSection = parseSection(section, obj, &nextQuarantine, &normalized);

    const QStringList changedKeys =
        diffSectionMaps(oldSection, nextSection, oldQuarantine, nextQuarantine);

    m_values.insert(section, nextSection);
    if (nextQuarantine.isEmpty())
        m_quarantineSections.remove(section);
    else
        m_quarantineSections.insert(section, nextQuarantine);
    m_overlayCache.clear();

    QHash<QString, QStringList> keysBySection;
    if (!changedKeys.isEmpty())
        keysBySection.insert(section, changedKeys);
    bumpGeneration({section}, keysBySection, false);
}

QVariantMap SettingsStore::appearance() const { return m_values.value(LerpSchema::Appearance::Section); }
QVariantMap SettingsStore::glass() const { return m_values.value(LerpSchema::Glass::Section); }
QVariantMap SettingsStore::bar() const { return m_values.value(LerpSchema::Bar::Section); }
QVariantMap SettingsStore::dock() const { return m_values.value(LerpSchema::Dock::Section); }
QVariantMap SettingsStore::widgets() const { return m_values.value(LerpSchema::Widgets::Section); }
QVariantMap SettingsStore::tokens() const { return m_values.value(LerpSchema::Tokens::Section); }
QVariantMap SettingsStore::plugins() const { return m_values.value(LerpSchema::Plugins::Section); }
QVariantMap SettingsStore::titlebars() const { return m_values.value(LerpSchema::Titlebars::Section); }
QVariantMap SettingsStore::input() const { return m_values.value(LerpSchema::Input::Section); }
QVariantMap SettingsStore::power() const { return m_values.value(LerpSchema::Power::Section); }
QVariantMap SettingsStore::notifications() const { return m_values.value(LerpSchema::Notifications::Section); }
QVariantMap SettingsStore::spotlight() const { return m_values.value(LerpSchema::Spotlight::Section); }
QVariantMap SettingsStore::system() const { return m_values.value(LerpSchema::System::Section); }

QString SettingsStore::configHome() const { return m_configHome; }
QString SettingsStore::path() const { return m_path; }
QString SettingsStore::systemConfigPath() const { return m_systemConfigPath; }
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
    if (!knownSection(section))
        return false;
    if (m_lockedSections.contains(section) || isLocked(section, key)) {
        addDiagnostic(QStringLiteral("config.locked"),
                      section + QLatin1Char('.') + key,
                      QStringLiteral("setting is locked by administrator policy"));
        return false;
    }
    if (m_readOnly) {
        if (!canForwardDBus())
            return false;
        sendDBusAsync(QStringLiteral("Set"), {section, key, encodeJsonValue(value)});
        return true;
    }
    return patch(section, {{key, value}});
}

bool SettingsStore::applySectionPatch(const QString &section, const QVariantMap &values,
                                      QStringList *changedKeys)
{
    if (!knownSection(section) || values.isEmpty())
        return false;

    bool accepted = false;
    QVariantMap &current = m_values[section];
    const QVariantMap defaults = effectiveDefaults(section);

    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        const QString key = it.key();
        if (m_lockedSections.contains(section) || isLocked(section, key)) {
            addDiagnostic(QStringLiteral("config.locked"),
                          section + QLatin1Char('.') + key,
                          QStringLiteral("setting is locked by administrator policy"));
            continue;
        }
        if (!Schema::instance().knows(section, key)) {
            m_quarantineSections[section].insert(key, it.value());
            m_dirtyKeys[section].insert(key);
            if (changedKeys)
                changedKeys->append(key);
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
        if (changedKeys)
            changedKeys->append(key);
        accepted = true;
    }

    return accepted;
}

bool SettingsStore::patch(const QString &section, const QVariantMap &values)
{
    if (!knownSection(section) || values.isEmpty())
        return false;

    if (m_readOnly) {
        QVariantMap allowed;
        for (auto it = values.cbegin(); it != values.cend(); ++it) {
            if (m_lockedSections.contains(section) || isLocked(section, it.key())) {
                addDiagnostic(QStringLiteral("config.locked"),
                              section + QLatin1Char('.') + it.key(),
                              QStringLiteral("setting is locked by administrator policy"));
                continue;
            }
            allowed.insert(it.key(), it.value());
        }
        if (allowed.isEmpty() || !canForwardDBus())
            return false;
        sendDBusAsync(QStringLiteral("Patch"),
                      {section, encodeJsonObject(QJsonObject::fromVariantMap(allowed))});
        return true;
    }

    QStringList keys;
    if (!applySectionPatch(section, values, &keys))
        return false;

    scheduleSave();
    bumpGeneration({section}, {{section, keys}});
    return true;
}

bool SettingsStore::patchBatch(const QVariantMap &sectionPatches)
{
    if (sectionPatches.isEmpty())
        return false;

    if (m_readOnly) {
        QVariantMap allowedBatch;
        for (auto it = sectionPatches.cbegin(); it != sectionPatches.cend(); ++it) {
            const QString section = it.key();
            if (!knownSection(section) || it.value().typeId() != QMetaType::QVariantMap)
                continue;
            const QVariantMap patchValues = it.value().toMap();
            QVariantMap allowedSection;
            for (auto vit = patchValues.cbegin(); vit != patchValues.cend(); ++vit) {
                if (m_lockedSections.contains(section) || isLocked(section, vit.key())) {
                    addDiagnostic(QStringLiteral("config.locked"),
                                  section + QLatin1Char('.') + vit.key(),
                                  QStringLiteral("setting is locked by administrator policy"));
                    continue;
                }
                allowedSection.insert(vit.key(), vit.value());
            }
            if (!allowedSection.isEmpty())
                allowedBatch.insert(section, allowedSection);
        }
        if (allowedBatch.isEmpty() || !canForwardDBus())
            return false;
        sendDBusAsync(QStringLiteral("PatchBatch"),
                      {encodeJsonObject(QJsonObject::fromVariantMap(allowedBatch))});
        return true;
    }

    QStringList changedSections;
    QHash<QString, QStringList> changedKeys;

    for (auto it = sectionPatches.cbegin(); it != sectionPatches.cend(); ++it) {
        const QString section = it.key();
        if (!knownSection(section) || it.value().typeId() != QMetaType::QVariantMap)
            continue;
        QStringList keys;
        if (applySectionPatch(section, it.value().toMap(), &keys)) {
            changedSections.append(section);
            changedKeys.insert(section, keys);
        }
    }

    if (changedSections.isEmpty())
        return false;

    scheduleSave();
    bumpGeneration(changedSections, changedKeys);
    return true;
}

bool SettingsStore::reset(const QString &section)
{
    if (!knownSection(section))
        return false;
    if (isSectionFullyLocked(section)) {
        addDiagnostic(QStringLiteral("config.locked"), section,
                      QStringLiteral("section is locked by administrator policy"));
        return false;
    }
    if (m_readOnly) {
        if (!canForwardDBus())
            return false;
        sendDBusAsync(QStringLiteral("Reset"), {section});
        return true;
    }

    const QVariantMap oldValues = m_values.value(section);
    const QVariantMap oldQuarantine = m_quarantineSections.value(section);
    QVariantMap nextValues = effectiveDefaults(section);
    for (auto it = oldValues.cbegin(); it != oldValues.cend(); ++it) {
        if (isLocked(section, it.key()))
            nextValues.insert(it.key(), it.value());
    }

    m_values.insert(section, nextValues);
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

    const QStringList changedKeys = diffSectionMaps(oldValues, nextValues, oldQuarantine, {});
    QHash<QString, QStringList> keysBySection;
    if (!changedKeys.isEmpty())
        keysBySection.insert(section, changedKeys);

    scheduleSave();
    bumpGeneration({section}, keysBySection);
    return overlaysOk;
}

bool SettingsStore::reload()
{
    loadFromDisk(false, false);
    return m_ready;
}

void SettingsStore::flush()
{
    if (m_readOnly) {
        if (canForwardDBus())
            sendDBusAsync(QStringLiteral("Flush"), {});
        return;
    }
    m_file->flush();
}

QVariantMap SettingsStore::effectiveDefaults(const QString &section) const
{
    if (const auto it = m_effectiveDefaults.constFind(section);
        it != m_effectiveDefaults.cend()) {
        return it.value();
    }
    if (!Defaults::instance().contains(section))
        return {};
    return Defaults::instance().section(section);
}

QVariantMap SettingsStore::defaults(const QString &section) const
{
    return effectiveDefaults(section);
}

bool SettingsStore::isModified(const QString &section, const QString &key) const
{
    if (!knownSection(section) || isLocked(section, key))
        return false;
    const QVariantMap defs = effectiveDefaults(section);
    if (!defs.contains(key))
        return false;
    const QVariantMap current = m_values.value(section);
    if (!current.contains(key))
        return false;
    return !variantValuesEqual(current.value(key), defs.value(key));
}

QStringList SettingsStore::modifiedKeys(const QString &section) const
{
    if (!knownSection(section))
        return {};
    const QVariantMap defs = effectiveDefaults(section);
    const QVariantMap current = m_values.value(section);
    QStringList out;
    for (auto it = defs.cbegin(); it != defs.cend(); ++it) {
        if (isLocked(section, it.key()) || !current.contains(it.key()))
            continue;
        if (!variantValuesEqual(current.value(it.key()), it.value()))
            out.append(it.key());
    }
    return out;
}

QVariantMap SettingsStore::modifiedSummary() const
{
    QVariantMap summary;
    for (const QString &section : Defaults::instance().sections()) {
        const QStringList keys = modifiedKeys(section);
        if (!keys.isEmpty())
            summary.insert(section, keys);
    }
    return summary;
}

bool SettingsStore::isLocked(const QString &section, const QString &key) const
{
    if (!knownSection(section) || key.isEmpty())
        return false;
    const auto it = m_lockedKeys.constFind(section);
    if (it != m_lockedKeys.cend()) {
        if (it.value().contains(key))
            return true;
        qsizetype dot = key.lastIndexOf(QLatin1Char('.'));
        while (dot > 0) {
            if (it.value().contains(key.left(dot)))
                return true;
            dot = key.lastIndexOf(QLatin1Char('.'), dot - 1);
        }
    }
    if (m_lockedSections.contains(section) && Schema::instance().knows(section, key))
        return true;
    return false;
}

QVariantMap SettingsStore::lockedKeys() const
{
    QVariantMap result;
    for (const QString &section : Defaults::instance().sections()) {
        const auto it = m_lockedKeys.constFind(section);
        if (it == m_lockedKeys.cend() || it.value().isEmpty())
            continue;
        QStringList keys = it.value().values();
        keys.sort();
        result.insert(section, keys);
    }
    return result;
}

bool SettingsStore::isSectionFullyLocked(const QString &section) const
{
    if (m_lockedSections.contains(section))
        return true;
    const QVariantMap defs = Defaults::instance().section(section);
    if (defs.isEmpty())
        return false;
    const auto it = m_lockedKeys.constFind(section);
    if (it == m_lockedKeys.cend())
        return false;
    for (auto defIt = defs.cbegin(); defIt != defs.cend(); ++defIt) {
        if (!it.value().contains(defIt.key()))
            return false;
    }
    return true;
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
            || Schema::instance().isGlobalOnly(section, key)
            || isLocked(section, key))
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
    if (m_lockedSections.contains(section) || isLocked(section, key)) {
        addDiagnostic(QStringLiteral("config.locked"),
                      section + QLatin1Char('.') + key,
                      QStringLiteral("setting is locked by administrator policy"));
        return false;
    }
    if (m_readOnly) {
        if (!canForwardDBus())
            return false;
        sendDBusAsync(QStringLiteral("SetForScreen"),
                      {section, screenName, key, encodeJsonValue(value)});
        return true;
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

    bumpGeneration({section}, {{section, {key}}});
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
    QByteArray bytes;
    bool exists = false;
    if (!readBoundedRegularFile(path, kMaxConfigFileBytes, false, &bytes, nullptr, &exists))
        return exists ? QByteArrayLiteral("unreadable") : QByteArrayLiteral("missing");
    return QByteArrayLiteral("file:") + bytes;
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

void SettingsStore::loadSystemBase()
{
    m_effectiveDefaults.clear();
    const Defaults &embedded = Defaults::instance();
    for (const QString &section : embedded.sections())
        m_effectiveDefaults.insert(section, embedded.section(section));

    if (m_systemConfigPath.isEmpty())
        return;

    QByteArray bytes;
    QString error;
    bool exists = false;
    if (!readBoundedRegularFile(m_systemConfigPath, kMaxConfigFileBytes, true,
                                &bytes, &error, &exists)) {
        if (exists)
            addDiagnostic(QStringLiteral("system.parse"), m_systemConfigPath, error);
        return;
    }

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        addDiagnostic(QStringLiteral("system.parse"), m_systemConfigPath,
                      QStringLiteral("%1 at offset %2")
                          .arg(parseError.errorString())
                          .arg(parseError.offset));
        return;
    }
    if (!doc.isObject()) {
        addDiagnostic(QStringLiteral("system.parse"), m_systemConfigPath,
                      QStringLiteral("top-level JSON value is not an object"));
        return;
    }
    const QJsonObject raw = doc.object();

    for (const QString &section : embedded.sections()) {
        if (!raw.contains(section))
            continue;
        const QJsonValue sectionValue = raw.value(section);
        if (!sectionValue.isObject()) {
            addDiagnostic(QStringLiteral("config.type"),
                          m_systemConfigPath + QLatin1Char(':') + section,
                          QStringLiteral("expected an object; ignoring system section"));
            continue;
        }
        const QJsonObject sectionObj = sectionValue.toObject();
        QVariantMap base = m_effectiveDefaults.value(section);
        for (auto it = sectionObj.begin(); it != sectionObj.end(); ++it) {
            const QString &key = it.key();
            if (!base.contains(key) || !Schema::instance().knows(section, key))
                continue;
            bool ok = true;
            bool normalized = false;
            QString code;
            QString message;
            const QVariant coerced = coerceValue(section, key, it.value().toVariant(),
                                                 base.value(key), &ok, &normalized,
                                                 &code, &message);
            if (!ok || (normalized && !code.isEmpty())) {
                addDiagnostic(code, m_systemConfigPath + QLatin1Char(':') + section
                                       + QLatin1Char('.') + key,
                              message);
            }
            if (ok)
                base.insert(key, coerced);
        }
        m_effectiveDefaults.insert(section, base);
    }
}

void SettingsStore::loadLocks()
{
    QSet<QString> nextLockedSections;
    QHash<QString, QSet<QString>> nextLockedKeys;

    auto commit = [&]() {
        if (nextLockedSections != m_lockedSections || nextLockedKeys != m_lockedKeys) {
            m_lockedSections = std::move(nextLockedSections);
            m_lockedKeys = std::move(nextLockedKeys);
            emit lockedChanged();
        }
    };

    if (m_locksFilePath.isEmpty()) {
        commit();
        return;
    }

    QByteArray bytes;
    QString error;
    bool exists = false;
    if (!readBoundedRegularFile(m_locksFilePath, kMaxConfigFileBytes, true,
                                &bytes, &error, &exists)) {
        if (exists)
            addDiagnostic(QStringLiteral("locks.parse"), m_locksFilePath, error);
        commit();
        return;
    }

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        addDiagnostic(QStringLiteral("locks.parse"), m_locksFilePath,
                      QStringLiteral("%1 at offset %2")
                          .arg(parseError.errorString())
                          .arg(parseError.offset));
        commit();
        return;
    }
    if (!doc.isObject()) {
        addDiagnostic(QStringLiteral("locks.parse"), m_locksFilePath,
                      QStringLiteral("top-level JSON value is not an object"));
        commit();
        return;
    }

    const QJsonObject raw = doc.object();
    const Defaults &embedded = Defaults::instance();
    const Schema &schema = Schema::instance();

    for (const QString &section : embedded.sections()) {
        if (!raw.contains(section))
            continue;
        const QJsonValue sectionValue = raw.value(section);
        if (!sectionValue.isArray()) {
            addDiagnostic(QStringLiteral("locks.type"),
                          m_locksFilePath + QLatin1Char(':') + section,
                          QStringLiteral("expected an array of key names; ignoring lock entry"));
            continue;
        }
        QSet<QString> sectionLocks;
        const QJsonArray arr = sectionValue.toArray();
        for (const QJsonValue &entry : arr) {
            if (!entry.isString())
                continue;
            const QString key = entry.toString();
            if (key == QLatin1String("*")) {
                nextLockedSections.insert(section);
                const QVariantMap defs = embedded.section(section);
                for (auto it = defs.cbegin(); it != defs.cend(); ++it)
                    sectionLocks.insert(it.key());
            } else if (schema.knows(section, key)) {
                sectionLocks.insert(key);
            }
        }
        if (!sectionLocks.isEmpty())
            nextLockedKeys.insert(section, std::move(sectionLocks));
    }

    commit();
}

void SettingsStore::enforceLocksOnValues()
{
    if (m_lockedSections.isEmpty() && m_lockedKeys.isEmpty())
        return;

    for (const QString &section : Defaults::instance().sections()) {
        if (!m_values.contains(section))
            continue;
        if (!m_lockedSections.contains(section) && !m_lockedKeys.contains(section))
            continue;

        const QVariantMap defs = effectiveDefaults(section);
        QVariantMap &current = m_values[section];
        for (auto it = defs.cbegin(); it != defs.cend(); ++it) {
            const QString &key = it.key();
            if (isLocked(section, key)) {
                current.insert(key, it.value());
            } else if (it.value().typeId() == QMetaType::QVariantMap
                       && current.value(key).typeId() == QMetaType::QVariantMap) {
                bool ok = true;
                bool normalized = false;
                QString code;
                QString message;
                current.insert(key, mergeNested(section, key, it.value().toMap(),
                                                current.value(key).toMap(), &ok,
                                                &normalized, &code, &message));
            }
        }
    }
}

void SettingsStore::loadFromDisk(bool initial, bool fromExternalWatch)
{
    // Skip delayed inotify flushes while a live D-Bus writer broadcasts newer values.
    if (fromExternalWatch && m_readOnly && m_dbusSubscribed && m_dbusPeerPresent)
        return;

    clearDiagnostics();
    m_overlayCache.clear();
    loadSystemBase();
    loadLocks();

    const QHash<QString, QVariantMap> oldValues = m_values;
    const QHash<QString, QVariantMap> oldQuarantine = m_quarantineSections;

    auto finish = [&](bool checkDiff) {
        QStringList changedSections;
        QHash<QString, QStringList> changedKeys;
        if (checkDiff) {
            for (const QString &section : Defaults::instance().sections()) {
                const QStringList keys = diffSectionMaps(
                    oldValues.value(section), m_values.value(section),
                    oldQuarantine.value(section), m_quarantineSections.value(section));
                if (!keys.isEmpty()) {
                    changedSections.append(section);
                    changedKeys.insert(section, keys);
                }
            }
        }
        if (!m_ready) {
            m_ready = true;
            emit readyChanged();
        }
        if (fromExternalWatch && m_readOnly && m_dbusPeerPresent && changedSections.isEmpty())
            return;
        bumpGeneration(changedSections, changedKeys, !initial && !m_readOnly);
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
        else
            enforceLocksOnValues();
        finish(!initial);
        scheduleRetry();
        return;
    }

    m_retryAttempts = 0;
    m_retryTimer.stop();

    if (!exists) {
        m_file->setSavePaused(false);
        if (initial || !m_seenUserFile) {
            const bool pending = !initial && m_file->hasPendingSave();
            const QJsonObject local =
                (pending && !m_dirtyKeys.isEmpty()) ? buildObject() : QJsonObject();
            resetToDefaults();
            if (pending) {
                if (!m_dirtyKeys.isEmpty()) {
                    QJsonObject merged = buildObject();
                    for (auto it = m_dirtyKeys.cbegin(); it != m_dirtyKeys.cend(); ++it) {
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
                    bool ignored = false;
                    applyObject(merged, &ignored);
                }
                scheduleSave();
            }
        } else {
            enforceLocksOnValues();
            addDiagnostic(QStringLiteral("config.missing"), m_path,
                          QStringLiteral("config.json disappeared; keeping the current values"));
        }
        finish(!initial);
        return;
    }

    m_seenUserFile = true;

    const bool pending = m_file->hasPendingSave();
    const QJsonObject local = pending ? buildObject() : QJsonObject();
    const QJsonValue storedVersion = raw.value(QStringLiteral("_version"));
    bool changed = !storedVersion.isDouble()
        || storedVersion.toInt(0) < Defaults::instance().schemaVersion();
    applyObject(raw, &changed);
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
    finish(!initial);
}

void SettingsStore::resetToDefaults()
{
    m_values.clear();
    m_quarantineSections.clear();
    m_topQuarantine.clear();
    for (const QString &section : Defaults::instance().sections())
        m_values.insert(section, effectiveDefaults(section));
}

void SettingsStore::applyObject(const QJsonObject &object, bool *changed)
{
    QHash<QString, QVariantMap> values;
    QHash<QString, QVariantMap> quarantine;
    QVariantMap top;
    const Defaults &defaults = Defaults::instance();

    for (const QString &section : defaults.sections()) {
        if (!object.contains(section)) {
            values.insert(section, effectiveDefaults(section));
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
            values.insert(section, effectiveDefaults(section));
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
    const QVariantMap defaults = effectiveDefaults(section);
    QVariantMap out;

    for (auto it = defaults.begin(); it != defaults.end(); ++it) {
        const QString key = it.key();
        if (isLocked(section, key)) {
            out.insert(key, it.value());
            continue;
        }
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

        if (isLocked(section, childPath) || !values.contains(key)) {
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

QJsonObject SettingsStore::buildSectionObject(const QString &section) const
{
    QJsonObject sectionObject = QJsonObject::fromVariantMap(m_values.value(section));
    const QVariantMap quarantine = m_quarantineSections.value(section);
    for (auto it = quarantine.begin(); it != quarantine.end(); ++it) {
        if (!sectionObject.contains(it.key()))
            sectionObject.insert(it.key(), QJsonValue::fromVariant(it.value()));
    }
    return sectionObject;
}

QJsonObject SettingsStore::buildObject() const
{
    QJsonObject out;
    out.insert(QStringLiteral("_version"), Defaults::instance().schemaVersion());

    for (const QString &section : Defaults::instance().sections())
        out.insert(section, buildSectionObject(section));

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

void SettingsStore::emitSectionSignal(const QString &section)
{
    if (section == LerpSchema::Appearance::Section)
        emit appearanceChanged();
    else if (section == LerpSchema::Glass::Section)
        emit glassChanged();
    else if (section == LerpSchema::Bar::Section)
        emit barChanged();
    else if (section == LerpSchema::Dock::Section)
        emit dockChanged();
    else if (section == LerpSchema::Widgets::Section)
        emit widgetsChanged();
    else if (section == LerpSchema::Tokens::Section)
        emit tokensChanged();
    else if (section == LerpSchema::Plugins::Section)
        emit pluginsChanged();
    else if (section == LerpSchema::Titlebars::Section)
        emit titlebarsChanged();
    else if (section == LerpSchema::Input::Section)
        emit inputChanged();
    else if (section == LerpSchema::Power::Section)
        emit powerChanged();
    else if (section == LerpSchema::Notifications::Section)
        emit notificationsChanged();
    else if (section == LerpSchema::Spotlight::Section)
        emit spotlightChanged();
    else if (section == LerpSchema::System::Section)
        emit systemChanged();
}

void SettingsStore::scheduleSave()
{
    if (m_readOnly)
        return;
    m_file->scheduleSave(buildObject());
}

void SettingsStore::bumpGeneration(const QStringList &changedSections,
                                   const QHash<QString, QStringList> &changedKeys,
                                   bool broadcastDBus)
{
    m_forScreenCache.clear();
    ++m_generation;
    for (const QString &section : changedSections)
        emitSectionSignal(section);
    for (const QString &section : changedSections) {
        for (const QString &key : changedKeys.value(section))
            emit keyChanged(section, key);
    }
    // Emit changed() before generationChanged() so QML section bindings update
    // before generation listeners read them.
    emit changed();
    emit generationChanged();

    if (broadcastDBus && m_dbusAdaptor && m_dbusObjectRegistered) {
        for (const QString &section : changedSections) {
            emit m_dbusAdaptor->SectionChanged(
                section, encodeJsonObject(buildSectionObject(section)));
            for (const QString &key : changedKeys.value(section)) {
                emit m_dbusAdaptor->KeyChanged(
                    section, key, encodeJsonValue(get(section, key)));
            }
        }
    }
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

#include "SettingsStore.moc"
