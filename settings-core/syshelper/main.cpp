#include "SysHelper.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusError>

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("lerp-syshelper"));
    app.setOrganizationName(QStringLiteral("Lerp"));

    QDBusConnection bus = SysHelper::defaultBus();
    if (!bus.isConnected()) {
        qCritical("lerp-syshelper: failed to connect to D-Bus: %s",
                  qPrintable(bus.lastError().message()));
        return 1;
    }

    SysHelper helper(bus);
    if (!bus.registerObject(QString::fromLatin1(SysHelper::kObjectPath),
                            &helper,
                            QDBusConnection::ExportScriptableSlots)) {
        qCritical("lerp-syshelper: failed to register object %s: %s",
                  SysHelper::kObjectPath, qPrintable(bus.lastError().message()));
        return 1;
    }

    if (!bus.registerService(QString::fromLatin1(SysHelper::kServiceName))) {
        qCritical("lerp-syshelper: failed to register service %s: %s",
                  SysHelper::kServiceName, qPrintable(bus.lastError().message()));
        return 1;
    }

    return app.exec();
}
