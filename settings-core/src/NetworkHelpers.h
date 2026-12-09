#pragma once

#include <QObject>
#include <QString>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

class QSocketNotifier;

// LerpSystem.NetworkHelpers: native IPv4 address lookup and Linux rfkill state/control.
class NetworkHelpers : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit NetworkHelpers(QObject *parent = nullptr);
    ~NetworkHelpers() override;

    Q_INVOKABLE QString ipv4Address(const QString &interfaceName = QString()) const;
    Q_INVOKABLE QVariantMap ipv4Addresses() const;
    Q_INVOKABLE bool rfkillBlocked(const QString &type = QString()) const;
    Q_INVOKABLE bool setRfkill(const QString &type, bool blocked);

    static bool rfkillBlockedInRoot(const QString &type, const QString &sysfsRoot);
    static bool setRfkillDevice(const QString &type, bool blocked, const QString &devicePath);

signals:
    void rfkillChanged();

private:
    void initRfkillWatch();
    void handleRfkillReadable();

    int m_rfkillFd = -1;
    QSocketNotifier *m_rfkillNotifier = nullptr;
};
