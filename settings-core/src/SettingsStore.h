#pragma once

#include <QHash>
#include <QFileSystemWatcher>
#include <QJsonObject>
#include <QSet>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <QtQml/qqmlregistration.h>

namespace SettingsCore {
class SettingsFile;
}

namespace SettingsCore {

// Runtime writer of $XDG_CONFIG_HOME/lerp/config.json.
// Merges embedded defaults, validates against schema.json, preserves unknown
// keys in a quarantine map, and writes atomically after a 450 ms debounce.
class SettingsStore : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(QVariantMap appearance READ appearance NOTIFY changed)
    Q_PROPERTY(QVariantMap glass READ glass NOTIFY changed)
    Q_PROPERTY(QVariantMap bar READ bar NOTIFY changed)
    Q_PROPERTY(QVariantMap dock READ dock NOTIFY changed)
    Q_PROPERTY(QVariantMap widgets READ widgets NOTIFY changed)
    Q_PROPERTY(QVariantMap tokens READ tokens NOTIFY changed)
    Q_PROPERTY(QVariantMap plugins READ plugins NOTIFY changed)
    Q_PROPERTY(QVariantMap titlebars READ titlebars NOTIFY changed)

    Q_PROPERTY(QString configHome READ configHome CONSTANT)
    Q_PROPERTY(QString path READ path CONSTANT)
    Q_PROPERTY(bool ready READ ready NOTIFY readyChanged)
    Q_PROPERTY(int generation READ generation NOTIFY generationChanged)
    Q_PROPERTY(int schemaVersion READ schemaVersion CONSTANT)
    Q_PROPERTY(QVariantList diagnostics READ diagnostics NOTIFY diagnosticsChanged)

public:
    explicit SettingsStore(QObject *parent = nullptr);
    ~SettingsStore() override;

    QVariantMap appearance() const;
    QVariantMap glass() const;
    QVariantMap bar() const;
    QVariantMap dock() const;
    QVariantMap widgets() const;
    QVariantMap tokens() const;
    QVariantMap plugins() const;
    QVariantMap titlebars() const;

    QString configHome() const;
    QString path() const;
    bool ready() const;
    int generation() const;
    int schemaVersion() const;
    QVariantList diagnostics() const;

    Q_INVOKABLE QVariant get(const QString &section, const QString &key) const;
    Q_INVOKABLE bool set(const QString &section, const QString &key,
                         const QVariant &value);
    Q_INVOKABLE bool patch(const QString &section, const QVariantMap &values);
    Q_INVOKABLE bool reset(const QString &section);
    Q_INVOKABLE bool reload();
    Q_INVOKABLE void flush();

    Q_INVOKABLE QVariantMap defaults(const QString &section) const;

    // Per-monitor overlays: global values, overridden by
    // $XDG_CONFIG_HOME/lerp/monitors/<name>/config.json. Only keys that are
    // not global-only can vary per monitor; the returned map carries
    // `_globalOnly` (list), `_screen` and `_overlay` metadata.
    Q_INVOKABLE QVariantMap forScreen(const QString &section,
                                      const QString &screenName);
    Q_INVOKABLE bool setForScreen(const QString &section,
                                  const QString &screenName,
                                  const QString &key,
                                  const QVariant &value);
    Q_INVOKABLE QStringList globalOnly(const QString &section) const;
    Q_INVOKABLE QString monitorPath(const QString &screenName) const;

signals:
    void changed();
    void readyChanged();
    void generationChanged();
    void diagnosticsChanged();

private:
    void loadFromDisk(bool initial);
    void resetToDefaults();
    void applyObject(const QJsonObject &object, bool *changed);
    QVariantMap parseSection(const QString &section, const QJsonObject &raw,
                             QVariantMap *quarantine, bool *changed);
    QVariant coerceValue(const QString &section, const QString &path,
                         const QVariant &value, const QVariant &fallback,
                         bool *ok, bool *normalized, QString *code,
                         QString *message) const;
    QVariantMap mergeNested(const QString &section, const QString &path,
                            const QVariantMap &defaults,
                            const QVariantMap &values, bool *ok,
                            bool *normalized, QString *code,
                            QString *message) const;
    QJsonObject buildObject() const;

    struct OverlayCacheEntry {
        bool exists = false;
        QJsonObject root;
        QString error;
    };

    bool knownSection(const QString &section) const;
    void scheduleSave();
    void bumpGeneration();
    void scheduleRetry();
    void watchOverlay(const QString &screenName, const QString &path);
    void refreshOverlayWatches();
    void overlayChanged();
    QByteArray overlayFingerprint(const QString &path) const;
    const OverlayCacheEntry &cachedOverlay(const QString &path);
    bool updateOverlayFingerprintForPath(const QString &path, const QByteArray &fingerprint);

    void clearDiagnostics();
    void addDiagnostic(const QString &code, const QString &path,
                       const QString &message);

    QString m_configHome;
    QString m_path;
    bool m_readOnly = false;
    QHash<QString, QVariantMap> m_values;
    QHash<QString, QVariantMap> m_quarantineSections;
    QHash<QString, QSet<QString>> m_dirtyKeys;
    QSet<QString> m_resetSections;
    QVariantMap m_topQuarantine;
    QVariantList m_diagnostics;

    SettingsFile *m_file = nullptr;
    QFileSystemWatcher m_overlayWatcher;
    QHash<QString, QByteArray> m_overlayFingerprints;
    QHash<QString, OverlayCacheEntry> m_overlayCache;
    QHash<QString, QVariantMap> m_forScreenCache;
    QTimer m_retryTimer;
    int m_retryAttempts = 0;
    bool m_ready = false;
    int m_generation = 0;
};

} // namespace SettingsCore
