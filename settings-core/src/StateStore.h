#pragma once

#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QVariant>
#include <QVariantMap>

#include <QtQml/qqmlregistration.h>

namespace SettingsCore {

class SettingsFile;

// Runtime store for $XDG_STATE_HOME/lerp/state.json (ephemeral state such as
// appUsage that must not dirty user-managed config.json).
class StateStore : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(QVariantMap appUsage READ appUsage NOTIFY appUsageChanged)
    Q_PROPERTY(QString stateHome READ stateHome CONSTANT)
    Q_PROPERTY(QString path READ path CONSTANT)
    Q_PROPERTY(bool ready READ ready NOTIFY readyChanged)
    Q_PROPERTY(int generation READ generation NOTIFY generationChanged)

public:
    explicit StateStore(QObject *parent = nullptr);
    ~StateStore() override;

    QVariantMap appUsage() const;
    QString stateHome() const;
    QString path() const;
    bool ready() const;
    int generation() const;

    Q_INVOKABLE QVariant get(const QString &key) const;
    Q_INVOKABLE bool set(const QString &key, const QVariant &value);
    Q_INVOKABLE bool patch(const QVariantMap &values);
    Q_INVOKABLE bool remove(const QString &key);
    Q_INVOKABLE bool reload();
    Q_INVOKABLE void flush();

    static QString defaultStateHome();
    static QString defaultStatePath();

signals:
    void appUsageChanged();
    void keyChanged(const QString &key);
    void changed();
    void readyChanged();
    void generationChanged();

private:
    void loadFromDisk(bool initial);
    void scheduleSave();
    void bumpGeneration(const QStringList &changedKeys);
    void scheduleRetry();

    QString m_stateHome;
    QString m_path;
    bool m_readOnly = false;
    QVariantMap m_values;
    QSet<QString> m_dirtyKeys;

    SettingsFile *m_file = nullptr;
    QTimer m_retryTimer;
    int m_retryAttempts = 0;
    bool m_ready = false;
    int m_generation = 0;
};

} // namespace SettingsCore
