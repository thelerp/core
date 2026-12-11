#pragma once

#include <QByteArray>
#include <QDBusConnection>
#include <QDBusContext>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

class SysHelper : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.lerp.SysHelper")

public:
    static constexpr const char *kServiceName = "org.lerp.SysHelper";
    static constexpr const char *kObjectPath = "/org/lerp/SysHelper";
    static constexpr const char *kInterfaceName = "org.lerp.SysHelper";

    static constexpr const char *kActionChargeThreshold = "org.lerp.syshelper.charge-threshold";
    static constexpr const char *kActionFirewall = "org.lerp.syshelper.firewall";

    static constexpr int kDefaultIdleTimeoutMs = 30000;

    explicit SysHelper(QObject *parent = nullptr);
    explicit SysHelper(const QDBusConnection &bus, QObject *parent = nullptr);
    ~SysHelper() override = default;

    static QDBusConnection defaultBus();
    static bool isValidBatteryName(const QString &name);
    static QByteArray rewriteUfwBeforeRules(const QByteArray &content, bool stealth);
    static QStringList ufwDefaultIncomingArgs(bool blockAll);

    void setIdleTimeoutMs(int timeoutMs);
    void resetIdleTimer();

public Q_SLOTS:
    Q_SCRIPTABLE void SetChargeThreshold(const QString &batteryName, uint limitPercent);
    Q_SCRIPTABLE void SetUfwEnabled(bool enabled);
    Q_SCRIPTABLE void SetUfwOptions(bool blockAll, bool stealth, bool logging);

protected:
    bool checkPolkitAuth(const QString &actionId);

private:
    void initIdleTimer();

    QDBusConnection m_bus;
    QTimer m_idleTimer;
    int m_idleTimeoutMs = kDefaultIdleTimeoutMs;
};
