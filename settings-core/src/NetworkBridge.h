#pragma once

#include "AsyncTask.h"
#include "KeyedListModel.h"

#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

class QTimer;

// LerpSettingsBackend.NetworkBridge: native QtDBus client for NetworkManager and BlueZ.
// Connects lazily on first query or mutation so idle overhead is zero.
// LERP_NETWORK_BUS=session selects the session bus for tests;
// LERP_NM_SERVICE and LERP_BLUEZ_SERVICE override D-Bus service names for tests.
class NetworkBridge : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(bool available READ available CONSTANT)
    Q_PROPERTY(QAbstractListModel *wifiModel READ wifiModel CONSTANT)
    Q_PROPERTY(QAbstractListModel *servicesModel READ servicesModel CONSTANT)
    Q_PROPERTY(QAbstractListModel *vpnModel READ vpnModel CONSTANT)

public:
    explicit NetworkBridge(QObject *parent = nullptr);
    ~NetworkBridge() override = default;

    bool available() const;
    QAbstractListModel *wifiModel() const { return m_wifiModel; }
    QAbstractListModel *servicesModel() const { return m_servicesModel; }
    QAbstractListModel *vpnModel() const { return m_vpnModel; }

    // NetworkManager queries
    Q_INVOKABLE QVariantMap wifiState();
    Q_INVOKABLE void refreshWifiState();
    Q_INVOKABLE QVariantMap wifiAdvanced();
    Q_INVOKABLE void refreshWifiAdvanced();
    Q_INVOKABLE QVariantMap wifiDetails(const QString &ssid);
    Q_INVOKABLE void refreshWifiDetails(const QString &ssid);
    Q_INVOKABLE QVariantList wifiAccessPoints();
    Q_INVOKABLE void refreshWifiAccessPoints();
    Q_INVOKABLE QVariantList services();
    Q_INVOKABLE void refreshServices();
    Q_INVOKABLE QVariantList vpnList();
    Q_INVOKABLE void refreshVpnList();
    Q_INVOKABLE QVariantMap vpnDetails(const QString &nameOrUuid);
    Q_INVOKABLE void refreshVpnDetails(const QString &nameOrUuid);
    Q_INVOKABLE void cancelPending();

    // BlueZ queries
    Q_INVOKABLE QVariantMap btInfo(const QString &mac);
    Q_INVOKABLE void refreshBtInfo(const QString &mac);

    // NetworkManager async mutations
    Q_INVOKABLE void setWifiEnabled(bool enabled);
    Q_INVOKABLE void requestWifiScan();
    Q_INVOKABLE void connectWifi(const QString &ssid, const QString &password = QString());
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
    static QString apSecurityLabel(quint32 flags, quint32 wpaFlags, quint32 rsnFlags);
    static QString ipv4FromNetworkOrder(quint32 addr);
    static quint32 ipv4ToNetworkOrder(const QString &addr, bool *ok = nullptr);
    static bool isValidMac(const QString &mac);
    static bool isValidIfname(const QString &ifname);
    static bool isValidPacUrl(const QString &url);
    static bool isValidWifiSsid(const QString &ssid);
    static bool isValidWifiPassphrase(const QString &password);
    static bool isValidSaePassphrase(const QString &password);

signals:
    void networkChanged();
    void wifiAccessPointsChanged();
    void wifiStateReady(const QVariantMap &state);
    void wifiAdvancedReady(const QVariantMap &info);
    void wifiDetailsReady(const QString &ssid, const QVariantMap &info);
    void servicesReady(const QVariantList &services);
    void vpnListReady(const QVariantList &vpns);
    void vpnDetailsReady(const QString &nameOrUuid, const QVariantMap &info);
    void wifiAccessPointsReady(const QVariantList &aps);
    void btInfoReady(const QString &mac, const QVariantMap &info);
    void bluetoothChanged();
    void operationFinished(const QString &op, bool ok, const QString &error);

private slots:
    void onNmStateChanged(uint state);
    void onNmDeviceChanged(const QDBusObjectPath &path);
    void onNmConnectionChanged(const QDBusObjectPath &path);
    void onNmConnectionUpdated();
    void onNmAccessPointChanged(const QDBusObjectPath &path);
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
    void scheduleWifiAccessPointsChanged();

    mutable bool m_availableChecked = false;
    mutable bool m_available = false;
    bool m_nmSubscribed = false;
    bool m_bluezSubscribed = false;
    QTimer *m_apDebounceTimer = nullptr;
    KeyedListModel *m_wifiModel = new KeyedListModel(QStringLiteral("ssid"), this);
    KeyedListModel *m_servicesModel = new KeyedListModel(QStringLiteral("uuid"), this);
    KeyedListModel *m_vpnModel = new KeyedListModel(QStringLiteral("uuid"), this);
    LerpAsync::Runner m_async{this};
};
