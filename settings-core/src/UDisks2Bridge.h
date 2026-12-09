#pragma once

#include "AsyncTask.h"
#include "KeyedListModel.h"

#include <QDBusMessage>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <atomic>
#include <memory>
#include <thread>

// LerpSystem.UDisks2Bridge: native QtDBus client for org.freedesktop.UDisks2
// plus fast in-process filesystem summary and background directory breakdown.
// Connects lazily on first UDisks2 query or mutation so idle overhead is zero.
// LERP_UDISKS_BUS=session selects the session bus for tests;
// LERP_UDISKS_SERVICE overrides the D-Bus service name for tests.
class UDisks2Bridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(bool available READ available CONSTANT)
    Q_PROPERTY(QAbstractListModel *volumesModel READ volumesModel CONSTANT)

public:
    explicit UDisks2Bridge(QObject *parent = nullptr);
    ~UDisks2Bridge() override;

    bool available() const;
    QAbstractListModel *volumesModel() const { return m_volumesModel; }

    // UDisks2 block/volume queries and async mutations
    Q_INVOKABLE QVariantList volumes();
    Q_INVOKABLE void refreshVolumes();
    Q_INVOKABLE void cancelPending();
    Q_INVOKABLE void mount(const QString &objectPath, const QVariantMap &options = QVariantMap());
    Q_INVOKABLE void unmount(const QString &objectPath, bool force = false);
    Q_INVOKABLE void unlock(const QString &objectPath, const QString &passphrase);
    Q_INVOKABLE void lock(const QString &objectPath);
    Q_INVOKABLE void eject(const QString &drivePath);
    Q_INVOKABLE void powerOff(const QString &drivePath);

    // Local storage summary and async directory breakdown
    Q_INVOKABLE QVariantMap diskSummary() const;
    Q_INVOKABLE void refreshDiskSummary();
    Q_INVOKABLE void refreshBreakdown();

    // Pure parsing and validation helpers exposed for unit testing.
    static bool isValidUDisksObjectPath(const QString &path,
                                        const QString &requiredPrefix = QString());
    static QString unescapeMountField(const QString &field);
    static QVariantList parseMountsFile(const QString &mountsPath = QStringLiteral("/proc/mounts"));
    static QString resolveXdgUserDir(const QString &key, const QString &fallbackSubdir,
                                     const QString &homeDir, const QString &configHome);
    static qint64 directorySizeBytes(const QString &path,
                                     const std::atomic<bool> *cancel = nullptr,
                                     int timeoutMs = 2000);

signals:
    void volumesChanged();
    void volumesReady(const QVariantList &volumes);
    void mounted(const QString &objectPath, const QString &mountPoint);
    void unlocked(const QString &objectPath, const QString &cleartextPath);
    void operationFinished(const QString &op, const QString &target, bool ok, const QString &error);
    void diskSummaryReady(const QVariantMap &summary);
    void breakdownReady(const QVariantMap &data);

private slots:
    void onObjectManagerSignal(const QDBusMessage &message);
    void onPropertiesChanged(const QString &interface,
                             const QVariantMap &changed,
                             const QStringList &invalidated);

private:
    void ensureSubscribed();
    void stopBreakdownThread();

    mutable bool m_availableChecked = false;
    mutable bool m_available = false;
    bool m_subscribed = false;

    std::atomic<quint64> m_breakdownGen{0};
    std::shared_ptr<std::atomic<bool>> m_breakdownCancel;
    std::thread m_breakdownThread;

    KeyedListModel *m_volumesModel = new KeyedListModel(QStringLiteral("devPath"), this);
    LerpAsync::Runner m_async{this};
};
