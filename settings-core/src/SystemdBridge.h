#pragma once

#include "AsyncTask.h"

#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <functional>

class QTimer;

// LerpSettingsBackend.SystemdBridge: native D-Bus bridge for systemd timedate1,
// hostname1, locale1, and systemd1 unit state and control.
// All privileged mutations use async D-Bus calls with interactive Polkit
// authorization enabled so the UI thread never blocks.
class SystemdBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit SystemdBridge(QObject *parent = nullptr);
    ~SystemdBridge() override;

    Q_INVOKABLE void subscribe();

    // Timedate (org.freedesktop.timedate1)
    Q_INVOKABLE QVariantMap timedateStatus();
    Q_INVOKABLE void refreshTimedate();
    Q_INVOKABLE QStringList listTimezones() const;
    Q_INVOKABLE void refreshTimezones();
    Q_INVOKABLE void setTimezone(const QString &tz);
    Q_INVOKABLE void setNtp(bool enabled);

    // Hostname (org.freedesktop.hostname1)
    Q_INVOKABLE QVariantMap hostnameInfo();
    Q_INVOKABLE void refreshHostname();
    Q_INVOKABLE void setHostname(const QString &staticName, const QString &prettyName);

    // Locale (org.freedesktop.locale1)
    Q_INVOKABLE QVariantMap localeStatus();
    Q_INVOKABLE void refreshLocale();
    Q_INVOKABLE void setLocale(const QString &lang);

    // Systemd units and sharing summary (org.freedesktop.systemd1)
    Q_INVOKABLE QVariantMap unitStatus(const QString &unit);
    Q_INVOKABLE void refreshUnitStatus(const QString &unit);
    Q_INVOKABLE void setUnitEnabled(const QString &unit, bool enabled, bool now = true);
    Q_INVOKABLE QVariantMap sharingInfo();
    Q_INVOKABLE void refreshSharing();
    Q_INVOKABLE void cancelPending();

    // Pure parsing and validation helpers exposed for unit tests.
    static bool isValidUnitName(const QString &unit);
    static bool isAllowedManagedUnit(const QString &unit);
    static bool isValidStaticHostname(const QString &hostname);
    static bool isValidPrettyHostname(const QString &hostname);
    static bool isValidLocale(const QString &locale);
    static bool isValidTimezoneName(const QString &tz);
    static QStringList parseTzDataZi(const QString &path);
    static QStringList scanZoneinfoDir(const QString &rootDir);
    static QString readLocalTimezone(const QString &localtimePath = QStringLiteral("/etc/localtime"),
                                     const QString &timezoneFile = QStringLiteral("/etc/timezone"));
    static QVariantMap parseLocaleConf(const QString &path = QStringLiteral("/etc/locale.conf"));

signals:
    void timedateChanged();
    void timedateReady(const QVariantMap &info);
    void timezonesReady(const QStringList &timezones);
    void hostnameChanged();
    void hostnameReady(const QVariantMap &info);
    void localeChanged();
    void localeReady(const QVariantMap &info);
    void sharingReady(const QVariantMap &info);
    void unitStatusReady(const QString &unit, const QVariantMap &status);
    void unitChanged(const QString &unit);
    void operationFinished(const QString &op, bool ok, const QString &error);

private slots:
    void onTimedatePropertiesChanged(const QString &interfaceName,
                                     const QVariantMap &changed,
                                     const QStringList &invalidated);
    void onHostnamePropertiesChanged(const QString &interfaceName,
                                     const QVariantMap &changed,
                                     const QStringList &invalidated);
    void onLocalePropertiesChanged(const QString &interfaceName,
                                   const QVariantMap &changed,
                                   const QStringList &invalidated);
    void onSystemdJobRemoved(uint id, const QDBusObjectPath &job,
                             const QString &unit, const QString &result);
    void onSystemdUnitFilesChanged();

private:
    struct PendingUnitJob
    {
        QString unit;
        QString op;
        QTimer *timeout = nullptr;
    };

    struct CompletedUnitJob
    {
        QString jobPath;
        QString unit;
        QString result;
    };

    void ensureSubscribed();
    void sendInteractiveCall(const QString &service, const QString &path,
                             const QString &interface, const QString &method,
                             const QVariantList &args, const QString &op,
                             const std::function<void(const QDBusMessage &reply)> &onSuccess = {},
                             const std::function<void(const QString &error)> &onError = {});
    void startOrStopUnit(const QString &unit, bool start, const QString &op);
    void finishTrackedJob(const QString &unit, const QString &op, const QString &result);

    bool m_subscribed = false;
    bool m_systemdManagerSubscribed = false;
    QHash<QString, PendingUnitJob> m_pendingJobs;
    QList<CompletedUnitJob> m_recentCompletedJobs;
    LerpAsync::Runner m_async{this};
};
