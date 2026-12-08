#pragma once

#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

// LerpSystem.NetworkBridge: native QtDBus client for NetworkManager and BlueZ.
// Connects lazily on first query or mutation so idle overhead is zero.
// LERP_NETWORK_BUS=session selects the session bus for tests;
// LERP_NM_SERVICE and LERP_BLUEZ_SERVICE override D-Bus service names for tests.
class NetworkBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(bool available READ available CONSTANT)

public:
    explicit NetworkBridge(QObject *parent = nullptr);
    ~NetworkBridge() override = default;

    bool available() const;

    // NetworkManager queries
    Q_INVOKABLE QVariantMap wifiState();
    Q_INVOKABLE QVariantMap wifiAdvanced();
    Q_INVOKABLE QVariantMap wifiDetails(const QString &ssid);
    Q_INVOKABLE QVariantList services();
    Q_INVOKABLE QVariantList vpnList();
    Q_INVOKABLE QVariantMap vpnDetails(const QString &nameOrUuid);

    // BlueZ queries
    Q_INVOKABLE QVariantMap btInfo(const QString &mac);

    // NetworkManager async mutations
    Q_INVOKABLE void setWifiEnabled(bool enabled);
    Q_INVOKABLE void setWifiDeviceAutoconnect(bool autoconnect);
    Q_INVOKABLE void setHotspotAutoconnect(bool autoconnect);
    Q_INVOKABLE void activateConnection(const QString &uuidOrName, bool up);
    Q_INVOKABLE void deleteConnection(const QString &uuidOrName);
    Q_INVOKABLE void setConnectionAutoconnect(const QString &uuidOrName, bool autoconnect);
    Q_INVOKABLE void setConnectionPriority(const QString &uuidOrName, int priority);
    Q_INVOKABLE void setServiceOrder(const QStringList &conNames);
    Q_INVOKABLE void addService(const QString &type, const QString &name,
                                const QString &ifname = QString());
    Q_INVOKABLE void renewWifiLease(const QString &ssid);
    Q_INVOKABLE void applyWifiDetails(const QString &uuidOrName, const QVariantMap &changes);

    // BlueZ async mutations
    Q_INVOKABLE void btSetTrusted(const QString &mac, bool trusted);

    // Pure conversion and validation helpers exposed for unit testing.
    static QString prefixToMask(int prefix);
    static int maskToPrefix(const QString &mask, bool *ok = nullptr);
    static QString securityLabel(const QString &keyMgmt);
    static QString ipv4FromNetworkOrder(quint32 addr);
    static quint32 ipv4ToNetworkOrder(const QString &addr, bool *ok = nullptr);
    static bool isValidMac(const QString &mac);
    static bool isValidIfname(const QString &ifname);
    static bool isValidPacUrl(const QString &url);

signals:
    void networkChanged();
    void bluetoothChanged();
    void operationFinished(const QString &op, bool ok, const QString &error);

private slots:
    void onNmStateChanged(uint state);
    void onNmDeviceChanged(const QDBusObjectPath &path);
    void onNmConnectionChanged(const QDBusObjectPath &path);
    void onNmConnectionUpdated();
    void onNmPropertiesChanged(const QString &interface,
                               const QVariantMap &changed,
                               const QStringList &invalidated);
    void onBluezPropertiesChanged(const QString &interface,
                                  const QVariantMap &changed,
                                  const QStringList &invalidated);
    void onBluezObjectManagerSignal(const QDBusMessage &message);

private:
    void ensureNmSubscribed();
    void ensureBluezSubscribed();

    mutable bool m_availableChecked = false;
    mutable bool m_available = false;
    bool m_nmSubscribed = false;
    bool m_bluezSubscribed = false;
};
