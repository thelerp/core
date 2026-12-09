#pragma once

#include "AsyncTask.h"

#include <QDBusObjectPath>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

// LerpSystem.PowerBridge: native sysfs battery inspection, UPower charge history
// and EnableChargeThreshold via QtDBus (with validated pkexec tee fallback), and
// power-profiles-daemon query/control (UPower.PowerProfiles with
// net.hadess.PowerProfiles fallback).
// Environment overrides for testing:
//   LERP_POWER_SUPPLY_ROOT - override /sys/class/power_supply
//   LERP_POWER_BUS=session - use session bus instead of system bus
class PowerBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit PowerBridge(QObject *parent = nullptr);
    ~PowerBridge() override = default;

    Q_INVOKABLE void subscribe();
    Q_INVOKABLE QVariantMap batteryInfo();
    Q_INVOKABLE void refreshBattery();
    Q_INVOKABLE QVariantMap powerProfileStatus();
    Q_INVOKABLE void refreshPowerProfile();
    Q_INVOKABLE void setPowerProfile(const QString &profile);
    Q_INVOKABLE void setChargeThreshold(int limitPercent);
    Q_INVOKABLE void cancelPending();

    // Pure parsing and validation helpers exposed for unit testing.
    static QVariantMap parseSysfsBattery(
        const QString &rootDir = QStringLiteral("/sys/class/power_supply"));
    static bool isValidPowerProfile(const QString &profile);
    static bool isValidChargeLimitPath(const QString &path);

signals:
    void batteryChanged();
    void batteryReady(const QVariantMap &info);
    void powerProfileChanged();
    void powerProfileReady(const QVariantMap &info);
    void operationFinished(const QString &op, bool ok, const QString &error);

private slots:
    void onPowerProfilePropertiesChanged(const QString &interfaceName,
                                         const QVariantMap &changed,
                                         const QStringList &invalidated);
    void onUPowerDeviceEvent(const QDBusObjectPath &devicePath);
    void onUPowerPropertiesChanged(const QString &interfaceName,
                                   const QVariantMap &changed,
                                   const QStringList &invalidated);

private:
    void ensureSubscribed();
    void sendSetPowerProfile(const QString &profile, bool useFallback);
    void runPkexecChargeThreshold(const QString &limitPath, int limitPercent, const QString &op);

    LerpAsync::Runner m_async{this};
    QString m_subscribedBusName;
    bool m_upowerSubscribed = false;
};
