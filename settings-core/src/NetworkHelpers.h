#pragma once

#include <QObject>
#include <QString>
#include <QtQml/qqmlregistration.h>

// LerpSystem.NetworkHelpers: native IPv4 address lookup and Linux rfkill state/control.
class NetworkHelpers : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit NetworkHelpers(QObject *parent = nullptr);

    Q_INVOKABLE QString ipv4Address(const QString &interfaceName = QString()) const;
    Q_INVOKABLE bool rfkillBlocked(const QString &type = QString()) const;
    Q_INVOKABLE bool setRfkill(const QString &type, bool blocked);

    static bool rfkillBlockedInRoot(const QString &type, const QString &sysfsRoot);
    static bool setRfkillDevice(const QString &type, bool blocked, const QString &devicePath);
};
