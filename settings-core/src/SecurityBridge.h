#pragma once

#include "AsyncTask.h"

#include <QByteArray>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <functional>

class QTimer;

// LerpSystem.SecurityBridge: native D-Bus and POSIX bridge for desktop portal
// permissions, LUKS encryption detection, UEFI Secure Boot state, fprintd
// fingerprint management, and firewalld/ufw status and control.
// LERP_SECURITY_BUS=session routes system-bus queries to the session bus for tests.
// LERP_EFIVARS_ROOT, LERP_PAM_DIR, and LERP_ETC_ROOT override filesystem paths for tests.
class SecurityBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit SecurityBridge(QObject *parent = nullptr);
    ~SecurityBridge() override;

    Q_INVOKABLE void subscribe();

    // Privacy & security facts
    Q_INVOKABLE QVariantMap privacyInfo() const;
    Q_INVOKABLE void refreshPrivacy();
    Q_INVOKABLE void revokePortalPermission(const QString &table,
                                            const QString &permId,
                                            const QString &appId);

    // Password, PAM, and fingerprint reader state
    Q_INVOKABLE QVariantMap fingerprintInfo() const;
    Q_INVOKABLE void refreshFingerprint();
    Q_INVOKABLE void deleteFingerprints(const QString &user = QString());

    // Firewall status and control (firewalld / ufw)
    Q_INVOKABLE QVariantMap firewallStatus() const;
    Q_INVOKABLE void refreshFirewall();
    Q_INVOKABLE void setFirewallEnabled(const QString &backend, bool enabled);
    Q_INVOKABLE void setFirewallOptions(const QString &backend,
                                        bool blockAll,
                                        bool stealth,
                                        bool logging);

    Q_INVOKABLE void cancelPending();

    // Pure parsing and scanning helpers exposed for unit tests.
    static QString parseSecureBootBytes(const QByteArray &data);
    static QVariantMap parseUfwConf(const QString &content);
    static bool parseDefaultUfw(const QString &content);
    static bool parseUfwBeforeRules(const QString &content);
    static bool scanPamForFprintd(const QString &pamDir = QStringLiteral("/etc/pam.d"));
    static QString mapPortalCategory(const QString &table, const QString &permId);

signals:
    void privacyChanged();
    void privacyReady(const QVariantMap &info);
    void fingerprintChanged();
    void fingerprintReady(const QVariantMap &info);
    void firewallChanged();
    void firewallReady(const QVariantMap &info);
    void operationFinished(const QString &op, bool ok, const QString &error);

private slots:
    void onSystemdJobRemoved(uint id,
                             const QDBusObjectPath &job,
                             const QString &unit,
                             const QString &result);
    void onPermissionStoreChanged(const QDBusMessage &msg);
    void onFirewallDReloaded(const QDBusMessage &msg);
    void onFirewallDDefaultZoneChanged(const QDBusMessage &msg);

private:
    struct PendingFirewallJob
    {
        QString op;
        QTimer *timeout = nullptr;
    };

    struct CompletedFirewallJob
    {
        QString jobPath;
        QString result;
    };

    void ensureSystemdJobSubscribed();
    void ensureEventsSubscribed();
    void finishFirewallJob(const QString &op, const QString &result);

    void sendInteractiveSystemCall(
        const QString &service,
        const QString &path,
        const QString &interface,
        const QString &method,
        const QVariantList &args,
        const QString &op,
        const QString &fallbackError,
        const std::function<void(const QDBusMessage &reply)> &onSuccess,
        const std::function<void(const QDBusError &err, const QString &formatted)> &onError = {});

    void runPkexec(const QStringList &args, const QString &op, const QString &fallbackError);

    LerpAsync::Runner m_async{this};
    bool m_systemdJobSubscribed = false;
    bool m_eventsSubscribed = false;
    QHash<QString, PendingFirewallJob> m_pendingFirewallJobs;
    QList<CompletedFirewallJob> m_recentCompletedJobs;
};
