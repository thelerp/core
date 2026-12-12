#include "A11yBridge.h"
#include "AccountsBridge.h"
#include "AsyncTask.h"
#include "BackdropShape.h"
#include "Brightness.h"
#include "CapsLock.h"
#include "ClipboardBridge.h"
#include "GSettingsBridge.h"
#include "HyprlandRequest.h"
#include "ImeBridge.h"
#include "KeyedListModel.h"
#include "NetworkBridge.h"
#include "NetworkHelpers.h"
#include "PortalDialogs.h"
#include "PortalSettings.h"
#include "PowerBridge.h"
#include "PrintersBridge.h"
#include "ProcessInfo.h"
#include "RecorderBridge.h"
#include "SecurityBridge.h"
#include "ShortcutsBridge.h"
#include "SysHelper.h"
#include "SystemInfo.h"
#include "SystemInhibitor.h"
#include "SystemdBridge.h"
#include "ThemeSync.h"
#include "UDisks2Bridge.h"
#include "UpdatesBridge.h"

#include <QDBusAbstractAdaptor>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusContext>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusUnixFileDescriptor>
#include <QDBusVariant>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMutex>
#include <QNetworkInterface>
#include <QProcess>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <QWaitCondition>
#include <QtTest>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <linux/capability.h>
#include <linux/rfkill.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

#include <vector>

struct FakeSessionEntry
{
    QString id;
    quint32 uid = 0;
    QString user;
    QString seat;
    QDBusObjectPath path;
};
Q_DECLARE_METATYPE(FakeSessionEntry)
Q_DECLARE_METATYPE(QList<FakeSessionEntry>)

QDBusArgument &operator<<(QDBusArgument &arg, const FakeSessionEntry &e)
{
    arg.beginStructure();
    arg << e.id << e.uid << e.user << e.seat << e.path;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, FakeSessionEntry &e)
{
    arg.beginStructure();
    arg >> e.id >> e.uid >> e.user >> e.seat >> e.path;
    arg.endStructure();
    return arg;
}

class FakeLogin1 : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.login1.Manager")

public:
    QString what;
    QString who;
    QString why;
    QString mode;
    bool failNext = false;
    bool denySleep = false;
    QList<FakeSessionEntry> sessions;

public slots:
    QList<FakeSessionEntry> ListSessions() const
    {
        return sessions;
    }

    QDBusUnixFileDescriptor Inhibit(const QString &what, const QString &who,
                                    const QString &why, const QString &mode)
    {
        this->what = what;
        this->who = who;
        this->why = why;
        this->mode = mode;
        if (denySleep && what.contains(QLatin1String("sleep"))) {
            sendErrorReply(QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"),
                           QStringLiteral("Permission denied"));
            return {};
        }
        if (failNext) {
            sendErrorReply(QStringLiteral("org.freedesktop.login1.TestFailure"),
                           QStringLiteral("inhibit refused"));
            return {};
        }
        int fds[2];
        if (::pipe(fds) != 0) {
            sendErrorReply(QStringLiteral("org.freedesktop.login1.TestFailure"),
                           QStringLiteral("pipe failed"));
            return {};
        }
        ::close(fds[1]);
        return QDBusUnixFileDescriptor(fds[0]);
    }
};

class FakeLogin1Session : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.login1.Session")

public:
    QString subsystem;
    QString name;
    quint32 brightness = 0;
    bool called = false;
    bool failNext = false;

public slots:
    void SetBrightness(const QString &subsystem, const QString &name, quint32 brightness)
    {
        this->subsystem = subsystem;
        this->name = name;
        this->brightness = brightness;
        this->called = true;
        if (failNext) {
            sendErrorReply(QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"),
                           QStringLiteral("brightness denied"));
        }
    }
};

class FakeHyprSocket : public QThread
{
    Q_OBJECT

public:
    QString path;
    QString reply = QStringLiteral("ok");
    QString command;
    QMutex mutex;

    void run() override
    {
        QLocalServer server;
        QLocalServer::removeServer(path);
        if (!server.listen(path))
            return;
        connect(&server, &QLocalServer::newConnection, &server, [&] {
            while (QLocalSocket *socket = server.nextPendingConnection()) {
                connect(socket, &QLocalSocket::readyRead, socket, [&, socket] {
                    QMutexLocker lock(&mutex);
                    command += QString::fromUtf8(socket->readAll());
                    socket->write(reply.toUtf8());
                    socket->flush();
                    socket->disconnectFromServer();
                });
            }
        });
        exec();
    }
};

class FakeFileChooserPortal : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.portal.FileChooser")

public:
    QString lastParent;
    QString lastTitle;
    QVariantMap lastOptions;
    uint nextResponse = 0;
    QStringList nextUris;
    bool failNext = false;
    bool hangNext = false;

public slots:
    QDBusObjectPath OpenFile(const QString &parentWindow, const QString &title,
                             const QVariantMap &options)
    {
        lastParent = parentWindow;
        lastTitle = title;
        lastOptions = options;
        if (failNext) {
            sendErrorReply(QStringLiteral("org.freedesktop.DBus.Error.Failed"),
                           QStringLiteral("portal open failed"));
            return {};
        }

        const QString token = options.value(QStringLiteral("handle_token")).toString();
        const QString reqPath = QStringLiteral("/org/freedesktop/portal/desktop/request/test/%1")
            .arg(token.isEmpty() ? QStringLiteral("default") : token);
        if (hangNext) {
            hangNext = false;
            return QDBusObjectPath(reqPath);
        }
        const uint resp = nextResponse;
        const QStringList uris = nextUris;

        QTimer::singleShot(20, this, [reqPath, resp, uris]() {
            QVariantMap results;
            if (!uris.isEmpty())
                results.insert(QStringLiteral("uris"), uris);
            QDBusMessage sig = QDBusMessage::createSignal(
                reqPath,
                QStringLiteral("org.freedesktop.portal.Request"),
                QStringLiteral("Response"));
            sig << resp << results;
            QDBusConnection::sessionBus().send(sig);
        });
        return QDBusObjectPath(reqPath);
    }
};

class MockTimedate1 : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.timedate1")

public:
    QStringList timezones = {
        QStringLiteral("America/New_York"),
        QStringLiteral("Etc/UTC"),
        QStringLiteral("Europe/Berlin"),
        QStringLiteral("UTC"),
    };
    int listCalls = 0;
    int setTimezoneCalls = 0;
    QString lastTimezone;
    bool lastTimezoneInteractive = false;
    bool lastTimezonePolkit = false;
    int setNtpCalls = 0;
    bool lastNtp = false;
    bool lastNtpInteractive = false;
    bool lastNtpPolkit = false;

public slots:
    QStringList ListTimezones()
    {
        ++listCalls;
        return timezones;
    }

    void SetTimezone(const QString &tz, bool interactive)
    {
        ++setTimezoneCalls;
        lastTimezone = tz;
        lastTimezoneInteractive = interactive;
        lastTimezonePolkit = message().isInteractiveAuthorizationAllowed();
    }

    void SetNTP(bool enabled, bool interactive)
    {
        ++setNtpCalls;
        lastNtp = enabled;
        lastNtpInteractive = interactive;
        lastNtpPolkit = message().isInteractiveAuthorizationAllowed();
    }
};

class MockHostname1 : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.hostname1")

public:
    int setStaticCalls = 0;
    QString lastStatic;
    bool lastStaticInteractive = false;
    bool lastStaticPolkit = false;
    int setPrettyCalls = 0;
    QString lastPretty;
    bool lastPrettyInteractive = false;
    bool lastPrettyPolkit = false;

public slots:
    void SetStaticHostname(const QString &name, bool interactive)
    {
        ++setStaticCalls;
        lastStatic = name;
        lastStaticInteractive = interactive;
        lastStaticPolkit = message().isInteractiveAuthorizationAllowed();
    }

    void SetPrettyHostname(const QString &name, bool interactive)
    {
        ++setPrettyCalls;
        lastPretty = name;
        lastPrettyInteractive = interactive;
        lastPrettyPolkit = message().isInteractiveAuthorizationAllowed();
    }
};

class MockLocale1 : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.locale1")

public:
    int setLocaleCalls = 0;
    QStringList lastLocales;
    bool lastInteractive = false;
    bool lastPolkit = false;

public slots:
    void SetLocale(const QStringList &locales, bool interactive)
    {
        ++setLocaleCalls;
        lastLocales = locales;
        lastInteractive = interactive;
        lastPolkit = message().isInteractiveAuthorizationAllowed();
    }
};

class MockSystemd1 : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.systemd1.Manager")

public:
    QString busConnectionName;
    QStringList callOrder;
    QList<bool> polkitFlags;
    QStringList enabledFiles;
    bool enableRuntime = true;
    bool enableForce = false;
    QString startedUnit;
    QString startMode;

public slots:
    void Subscribe() {}
    void Unsubscribe() {}

    void EnableUnitFiles(const QStringList &files, bool runtime, bool force)
    {
        callOrder.append(QStringLiteral("EnableUnitFiles"));
        polkitFlags.append(message().isInteractiveAuthorizationAllowed());
        enabledFiles = files;
        enableRuntime = runtime;
        enableForce = force;
    }

    void Reload()
    {
        callOrder.append(QStringLiteral("Reload"));
        polkitFlags.append(message().isInteractiveAuthorizationAllowed());
    }

    QDBusObjectPath StartUnit(const QString &name, const QString &mode)
    {
        callOrder.append(QStringLiteral("StartUnit"));
        polkitFlags.append(message().isInteractiveAuthorizationAllowed());
        startedUnit = name;
        startMode = mode;

        const QDBusObjectPath jobPath(QStringLiteral("/org/freedesktop/systemd1/job/42"));
        const QString connName = busConnectionName;
        QTimer::singleShot(10, this, [connName, jobPath, name]() {
            QDBusMessage sig = QDBusMessage::createSignal(
                QStringLiteral("/org/freedesktop/systemd1"),
                QStringLiteral("org.freedesktop.systemd1.Manager"),
                QStringLiteral("JobRemoved"));
            sig << static_cast<uint>(42) << QVariant::fromValue(jobPath) << name
                << QStringLiteral("done");
            QDBusConnection(connName).send(sig);
        });
        return jobPath;
    }
};

class MockAccounts : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.Accounts")

public:
    QString userObjectPath = QStringLiteral("/org/freedesktop/Accounts/User2001");

    int createCalls = 0;
    QString createdUsername;
    QString createdFullName;
    int createdAccountType = -1;
    bool createPolkit = false;
    QString createSignature;

    int deleteCalls = 0;
    qint64 deletedUid = -1;
    bool deletedRemoveFiles = false;
    bool deletePolkit = false;
    QString deleteSignature;

    int findCalls = 0;
    qint64 lastFoundUid = -1;
    QString findSignature;

public slots:
    QList<QDBusObjectPath> ListCachedUsers() const
    {
        return {};
    }

    QDBusObjectPath CreateUser(const QString &username, const QString &fullName, int accountType)
    {
        ++createCalls;
        createdUsername = username;
        createdFullName = fullName;
        createdAccountType = accountType;
        createPolkit = message().isInteractiveAuthorizationAllowed();
        createSignature = message().signature();
        return QDBusObjectPath(userObjectPath);
    }

    void DeleteUser(qint64 uid, bool removeFiles)
    {
        ++deleteCalls;
        deletedUid = uid;
        deletedRemoveFiles = removeFiles;
        deletePolkit = message().isInteractiveAuthorizationAllowed();
        deleteSignature = message().signature();
    }

    QDBusObjectPath FindUserById(qint64 uid)
    {
        ++findCalls;
        lastFoundUid = uid;
        findSignature = message().signature();
        return QDBusObjectPath(userObjectPath);
    }
};

class MockAccountsUser : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.Accounts.User")

public:
    int setRealNameCalls = 0;
    QString lastRealName;
    bool lastRealNamePolkit = false;
    QString lastRealNameSignature;

    int setAccountTypeCalls = 0;
    int lastAccountType = -1;
    bool lastAccountTypePolkit = false;
    QString lastAccountTypeSignature;

    int setIconFileCalls = 0;
    QString lastIconFile;
    bool lastIconFilePolkit = false;
    QString lastIconFileSignature;

public slots:
    void SetRealName(const QString &name)
    {
        ++setRealNameCalls;
        lastRealName = name;
        lastRealNamePolkit = message().isInteractiveAuthorizationAllowed();
        lastRealNameSignature = message().signature();
    }

    void SetAccountType(int accountType)
    {
        ++setAccountTypeCalls;
        lastAccountType = accountType;
        lastAccountTypePolkit = message().isInteractiveAuthorizationAllowed();
        lastAccountTypeSignature = message().signature();
    }

    void SetIconFile(const QString &filename)
    {
        ++setIconFileCalls;
        lastIconFile = filename;
        lastIconFilePolkit = message().isInteractiveAuthorizationAllowed();
        lastIconFileSignature = message().signature();
    }
};

class MockNmSettings : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.NetworkManager.Settings")

public:
    QList<QDBusObjectPath> connections;

public slots:
    QList<QDBusObjectPath> ListConnections() const
    {
        return connections;
    }
};

class MockNmConnection : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.NetworkManager.Settings.Connection")

public:
    QMap<QString, QVariantMap> initialSettings;
    QMap<QString, QVariantMap> updatedSettings;
    int update2Calls = 0;
    quint32 lastFlags = 0;
    bool lastPolkit = false;

public slots:
    QMap<QString, QVariantMap> GetSettings() const
    {
        return initialSettings;
    }

    QVariantMap Update2(const QMap<QString, QVariantMap> &settings, quint32 flags,
                        const QVariantMap &args)
    {
        Q_UNUSED(args)
        ++update2Calls;
        updatedSettings = settings;
        lastFlags = flags;
        lastPolkit = message().isInteractiveAuthorizationAllowed();
        return {};
    }
};

using TestUDisksInterfaceMap = QMap<QString, QVariantMap>;
using TestUDisksManagedObjectsMap = QMap<QDBusObjectPath, TestUDisksInterfaceMap>;
Q_DECLARE_METATYPE(TestUDisksInterfaceMap)
Q_DECLARE_METATYPE(TestUDisksManagedObjectsMap)

class MockUDisksObjectManager : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.DBus.ObjectManager")

public:
    TestUDisksManagedObjectsMap objects;
    int getCalls = 0;

public slots:
    TestUDisksManagedObjectsMap GetManagedObjects()
    {
        ++getCalls;
        return objects;
    }
};

class MockUDisksFilesystem : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.UDisks2.Filesystem")

public:
    QString mountPointResult = QStringLiteral("/run/media/test/MyUSB");
    int mountCalls = 0;
    QVariantMap lastMountOptions;
    bool lastMountPolkit = false;

    int unmountCalls = 0;
    QVariantMap lastUnmountOptions;
    bool lastUnmountPolkit = false;

public slots:
    QString Mount(const QVariantMap &options)
    {
        ++mountCalls;
        lastMountOptions = options;
        lastMountPolkit = message().isInteractiveAuthorizationAllowed();
        return mountPointResult;
    }

    void Unmount(const QVariantMap &options)
    {
        ++unmountCalls;
        lastUnmountOptions = options;
        lastUnmountPolkit = message().isInteractiveAuthorizationAllowed();
    }
};

class MockUDisksEncrypted : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.UDisks2.Encrypted")

public:
    QString cleartextPath = QStringLiteral("/org/freedesktop/UDisks2/block_devices/dm_0");
    int unlockCalls = 0;
    QString lastPassphrase;
    bool lastUnlockPolkit = false;

    int lockCalls = 0;
    bool lastLockPolkit = false;

public slots:
    QDBusObjectPath Unlock(const QString &passphrase, const QVariantMap &options)
    {
        Q_UNUSED(options)
        ++unlockCalls;
        lastPassphrase = passphrase;
        lastUnlockPolkit = message().isInteractiveAuthorizationAllowed();
        return QDBusObjectPath(cleartextPath);
    }

    void Lock(const QVariantMap &options)
    {
        Q_UNUSED(options)
        ++lockCalls;
        lastLockPolkit = message().isInteractiveAuthorizationAllowed();
    }
};

class MockUDisksDrive : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.UDisks2.Drive")

public:
    int ejectCalls = 0;
    bool lastEjectPolkit = false;

    int powerOffCalls = 0;
    bool lastPowerOffPolkit = false;

public slots:
    void Eject(const QVariantMap &options)
    {
        Q_UNUSED(options)
        ++ejectCalls;
        lastEjectPolkit = message().isInteractiveAuthorizationAllowed();
    }

    void PowerOff(const QVariantMap &options)
    {
        Q_UNUSED(options)
        ++powerOffCalls;
        lastPowerOffPolkit = message().isInteractiveAuthorizationAllowed();
    }
};

class MockNmManager : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.NetworkManager")

public:
    QList<QDBusObjectPath> devices;
    int addAndActivateCalls = 0;
    QMap<QString, QVariantMap> lastAddedSettings;
    QString lastDevicePath;
    QString lastSpecificObject;
    bool lastAddAndActivatePolkit = false;

public slots:
    QList<QDBusObjectPath> GetDevices() const
    {
        return devices;
    }

    QDBusObjectPath AddAndActivateConnection(const QMap<QString, QVariantMap> &settings,
                                             const QDBusObjectPath &device,
                                             const QDBusObjectPath &specificObject)
    {
        ++addAndActivateCalls;
        lastAddedSettings = settings;
        lastDevicePath = device.path();
        lastSpecificObject = specificObject.path();
        lastAddAndActivatePolkit = message().isInteractiveAuthorizationAllowed();
        return QDBusObjectPath(QStringLiteral("/org/freedesktop/NetworkManager/ActiveConnection/9"));
    }
};

class MockNmWifiDevice : public QObject, protected QDBusContext
{
    Q_OBJECT

public:
    quint32 deviceType = 2u;
    QString iface = QStringLiteral("wlan0");
    QString hwAddress = QStringLiteral("AA:BB:CC:DD:EE:01");
    bool autoconnect = true;
    quint32 state = 100u;
    QDBusObjectPath activeConnection = QDBusObjectPath(QStringLiteral("/"));

    QString permHwAddress = QStringLiteral("AA:BB:CC:DD:EE:01");
    quint32 bitrate = 866000u;
    QDBusObjectPath activeAccessPoint = QDBusObjectPath(QStringLiteral("/"));
    QList<QDBusObjectPath> accessPoints;

    int scanCalls = 0;
    bool lastScanPolkit = false;
    QVariantMap lastScanOptions;
    QString scanErrorName;
    QString scanErrorMessage;

    bool currentCallPolkit() const
    {
        return message().isInteractiveAuthorizationAllowed();
    }

    void replyScanError(const QString &name, const QString &msg) const
    {
        sendErrorReply(name, msg);
    }
};

class MockNmDeviceAdaptor : public QDBusAbstractAdaptor
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.NetworkManager.Device")
    Q_PROPERTY(quint32 DeviceType READ deviceType)
    Q_PROPERTY(QString Interface READ interface)
    Q_PROPERTY(QString HwAddress READ hwAddress)
    Q_PROPERTY(bool Autoconnect READ autoconnect)
    Q_PROPERTY(quint32 State READ state)
    Q_PROPERTY(QDBusObjectPath ActiveConnection READ activeConnection)

public:
    explicit MockNmDeviceAdaptor(MockNmWifiDevice *parent)
        : QDBusAbstractAdaptor(parent)
        , m_dev(parent)
    {
    }

    quint32 deviceType() const { return m_dev->deviceType; }
    QString interface() const { return m_dev->iface; }
    QString hwAddress() const { return m_dev->hwAddress; }
    bool autoconnect() const { return m_dev->autoconnect; }
    quint32 state() const { return m_dev->state; }
    QDBusObjectPath activeConnection() const { return m_dev->activeConnection; }

private:
    MockNmWifiDevice *m_dev = nullptr;
};

class MockNmWirelessAdaptor : public QDBusAbstractAdaptor
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.NetworkManager.Device.Wireless")
    Q_PROPERTY(QString PermHwAddress READ permHwAddress)
    Q_PROPERTY(quint32 Bitrate READ bitrate)
    Q_PROPERTY(QDBusObjectPath ActiveAccessPoint READ activeAccessPoint)

public:
    explicit MockNmWirelessAdaptor(MockNmWifiDevice *parent)
        : QDBusAbstractAdaptor(parent)
        , m_dev(parent)
    {
    }

    QString permHwAddress() const { return m_dev->permHwAddress; }
    quint32 bitrate() const { return m_dev->bitrate; }
    QDBusObjectPath activeAccessPoint() const { return m_dev->activeAccessPoint; }

public slots:
    QList<QDBusObjectPath> GetAllAccessPoints() const
    {
        return m_dev->accessPoints;
    }

    void RequestScan(const QVariantMap &options)
    {
        ++m_dev->scanCalls;
        m_dev->lastScanOptions = options;
        m_dev->lastScanPolkit = m_dev->currentCallPolkit();
        if (!m_dev->scanErrorName.isEmpty())
            m_dev->replyScanError(m_dev->scanErrorName, m_dev->scanErrorMessage);
    }

private:
    MockNmWifiDevice *m_dev = nullptr;
};

class MockNmAccessPoint : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.NetworkManager.AccessPoint")
    Q_PROPERTY(QByteArray Ssid READ ssid)
    Q_PROPERTY(uchar Strength READ strength)
    Q_PROPERTY(quint32 Flags READ flags)
    Q_PROPERTY(quint32 WpaFlags READ wpaFlags)
    Q_PROPERTY(quint32 RsnFlags READ rsnFlags)
    Q_PROPERTY(QString HwAddress READ hwAddress)
    Q_PROPERTY(quint32 Frequency READ frequency)

public:
    QByteArray apSsid;
    uchar apStrength = 0;
    quint32 apFlags = 0;
    quint32 apWpaFlags = 0;
    quint32 apRsnFlags = 0;
    QString apHwAddress;
    quint32 apFrequency = 2412;

    QByteArray ssid() const { return apSsid; }
    uchar strength() const { return apStrength; }
    quint32 flags() const { return apFlags; }
    quint32 wpaFlags() const { return apWpaFlags; }
    quint32 rsnFlags() const { return apRsnFlags; }
    QString hwAddress() const { return apHwAddress; }
    quint32 frequency() const { return apFrequency; }
};

class MockFcitxController : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.fcitx.Fcitx.Controller1")

public:
    QString currentIm = QStringLiteral("keyboard-us");
    int currentCalls = 0;
    int toggleCalls = 0;
    int setCalls = 0;
    QString lastSetIm;

public slots:
    QString CurrentInputMethod()
    {
        ++currentCalls;
        return currentIm;
    }

    void Toggle()
    {
        ++toggleCalls;
        currentIm = (currentIm == QLatin1String("keyboard-us"))
            ? QStringLiteral("mozc")
            : QStringLiteral("keyboard-us");
    }

    void SetCurrentIM(const QString &im)
    {
        ++setCalls;
        lastSetIm = im;
        currentIm = im;
    }
};

using TestPermissionMap = QMap<QString, QStringList>;
Q_DECLARE_METATYPE(TestPermissionMap)

class MockPermissionStore : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.impl.portal.PermissionStore")

public:
    QMap<QString, QMap<QString, TestPermissionMap>> store;
    int listCalls = 0;
    int lookupCalls = 0;
    int deleteCalls = 0;
    QString lastDeletedTable;
    QString lastDeletedId;
    QString lastDeletedApp;

public slots:
    QStringList List(const QString &table)
    {
        ++listCalls;
        return store.value(table).keys();
    }

    TestPermissionMap Lookup(const QString &table, const QString &id, QDBusVariant &data)
    {
        ++lookupCalls;
        data = QDBusVariant(QVariant(QString()));
        return store.value(table).value(id);
    }

    void DeletePermission(const QString &table, const QString &id, const QString &app)
    {
        ++deleteCalls;
        lastDeletedTable = table;
        lastDeletedId = id;
        lastDeletedApp = app;
        if (store.contains(table) && store[table].contains(id)) {
            store[table][id].remove(app);
            if (store[table][id].isEmpty())
                store[table].remove(id);
        }
    }
};

using TestPowerProfileList = QList<QVariantMap>;
Q_DECLARE_METATYPE(TestPowerProfileList)

class MockPowerProfiles : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.UPower.PowerProfiles")
    Q_PROPERTY(QString ActiveProfile READ activeProfile WRITE setActiveProfile)
    Q_PROPERTY(TestPowerProfileList Profiles READ profiles)

public:
    QString currentProfile = QStringLiteral("balanced");
    TestPowerProfileList availableProfiles = {
        QVariantMap{{QStringLiteral("Profile"), QStringLiteral("power-saver")},
                    {QStringLiteral("Driver"), QStringLiteral("platform_profile")}},
        QVariantMap{{QStringLiteral("Profile"), QStringLiteral("balanced")},
                    {QStringLiteral("Driver"), QStringLiteral("platform_profile")}},
        QVariantMap{{QStringLiteral("Profile"), QStringLiteral("performance")},
                    {QStringLiteral("Driver"), QStringLiteral("platform_profile")}},
    };
    int setCalls = 0;
    QString lastSetProfile;
    bool lastSetPolkit = false;
    bool lastSetCalledFromDBus = false;

    QString activeProfile() const { return currentProfile; }
    void setActiveProfile(const QString &profile)
    {
        ++setCalls;
        lastSetProfile = profile;
        lastSetCalledFromDBus = calledFromDBus();
        if (lastSetCalledFromDBus)
            lastSetPolkit = message().isInteractiveAuthorizationAllowed();
        currentProfile = profile;
    }

    TestPowerProfileList profiles() const { return availableProfiles; }
};

struct TestUPowerHistoryItem
{
    quint32 ts = 0;
    double pct = 0.0;
    quint32 state = 0;
};
Q_DECLARE_METATYPE(TestUPowerHistoryItem)
Q_DECLARE_METATYPE(QList<TestUPowerHistoryItem>)

QDBusArgument &operator<<(QDBusArgument &arg, const TestUPowerHistoryItem &item)
{
    arg.beginStructure();
    arg << item.ts << item.pct << item.state;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, TestUPowerHistoryItem &item)
{
    arg.beginStructure();
    arg >> item.ts >> item.pct >> item.state;
    arg.endStructure();
    return arg;
}

class MockUPowerDevice : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.UPower.Device")
    Q_PROPERTY(bool ChargeThresholdSupported READ chargeThresholdSupported)
    Q_PROPERTY(bool ChargeThresholdEnabled READ chargeThresholdEnabled)
    Q_PROPERTY(quint32 ChargeStartThreshold READ chargeStartThreshold)
    Q_PROPERTY(quint32 ChargeEndThreshold READ chargeEndThreshold)

public:
    QList<TestUPowerHistoryItem> historyItems;
    int getHistoryCalls = 0;
    QString lastType;
    quint32 lastTimespan = 0;
    quint32 lastResolution = 0;

    bool thresholdSupported = true;
    bool thresholdEnabled = false;
    quint32 startThreshold = 75U;
    quint32 endThreshold = 80U;
    int enableThresholdCalls = 0;
    bool lastEnableThreshold = false;
    bool lastEnableThresholdPolkit = false;

    bool chargeThresholdSupported() const { return thresholdSupported; }
    bool chargeThresholdEnabled() const { return thresholdEnabled; }
    quint32 chargeStartThreshold() const { return startThreshold; }
    quint32 chargeEndThreshold() const { return endThreshold; }

public slots:
    QList<TestUPowerHistoryItem> GetHistory(const QString &type,
                                            quint32 timespan,
                                            quint32 resolution)
    {
        ++getHistoryCalls;
        lastType = type;
        lastTimespan = timespan;
        lastResolution = resolution;
        return historyItems;
    }

    void EnableChargeThreshold(bool enabled)
    {
        ++enableThresholdCalls;
        lastEnableThreshold = enabled;
        if (calledFromDBus())
            lastEnableThresholdPolkit = message().isInteractiveAuthorizationAllowed();
        thresholdEnabled = enabled;
    }
};

class MockA11yHyprServer : public QThread
{
    Q_OBJECT

public:
    QString path;
    QHash<QString, QByteArray> replies;
    QByteArray defaultReply = QByteArrayLiteral("ok");
    QStringList receivedCommands;
    QMutex mutex;

    QMutex readyMutex;
    QWaitCondition readyCond;
    bool initialized = false;
    bool ready = false;

    void run() override
    {
        QLocalServer server;
        QLocalServer::removeServer(path);
        const bool ok = server.listen(path);

        if (ok) {
            connect(&server, &QLocalServer::newConnection, &server, [&]() {
                while (QLocalSocket *socket = server.nextPendingConnection()) {
                    connect(socket, &QLocalSocket::readyRead, socket, [&, socket]() {
                        const QString cmd = QString::fromUtf8(socket->readAll());
                        QByteArray resp;
                        {
                            QMutexLocker lock(&mutex);
                            receivedCommands.append(cmd);
                            resp = replies.value(cmd, defaultReply);
                        }
                        socket->write(resp);
                        socket->flush();
                        socket->disconnectFromServer();
                    });
                    connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
                }
            });
        }

        {
            QMutexLocker lock(&readyMutex);
            ready = ok;
            initialized = true;
            readyCond.wakeAll();
        }

        if (ok)
            exec();
    }
};

class MockSsipServer : public QThread
{
    Q_OBJECT

public:
    QString path;
    QStringList receivedCommands;
    QList<QByteArray> receivedData;
    QMutex mutex;

    QMutex readyMutex;
    QWaitCondition readyCond;
    bool initialized = false;
    bool ready = false;

    void run() override
    {
        QLocalServer server;
        QLocalServer::removeServer(path);
        const bool ok = server.listen(path);

        if (ok) {
            connect(&server, &QLocalServer::newConnection, &server, [&]() {
                while (QLocalSocket *socket = server.nextPendingConnection()) {
                    struct ConnState
                    {
                        QByteArray buffer;
                        bool inDataMode = false;
                        QByteArray dataAccum;
                    };
                    auto state = std::make_shared<ConnState>();
                    connect(socket, &QLocalSocket::readyRead, socket, [&, socket, state]() {
                        state->buffer.append(socket->readAll());
                        while (true) {
                            const qsizetype nl = state->buffer.indexOf('\n');
                            if (nl < 0)
                                break;
                            QByteArray line = state->buffer.left(nl);
                            state->buffer.remove(0, nl + 1);
                            if (line.endsWith('\r'))
                                line.chop(1);

                            if (state->inDataMode) {
                                if (line == ".") {
                                    {
                                        QMutexLocker lock(&mutex);
                                        receivedData.append(state->dataAccum);
                                    }
                                    state->dataAccum.clear();
                                    state->inDataMode = false;
                                    socket->write("225 OK\r\n");
                                    socket->flush();
                                } else {
                                    if (!state->dataAccum.isEmpty())
                                        state->dataAccum.append("\r\n");
                                    state->dataAccum.append(line);
                                }
                                continue;
                            }

                            {
                                QMutexLocker lock(&mutex);
                                receivedCommands.append(QString::fromUtf8(line));
                            }

                            if (line.startsWith("SET SELF CLIENT_NAME ")) {
                                socket->write("208 OK\r\n");
                            } else if (line == "LIST SYNTHESIS_VOICES") {
                                socket->write("249-en-us\ten\tnone\r\n"
                                              "249-en-gb\ten\tnone\r\n"
                                              "249 OK\r\n");
                            } else if (line.startsWith("SET SELF RATE ")) {
                                socket->write("203 OK\r\n");
                            } else if (line.startsWith("SET SELF SYNTHESIS_VOICE ")) {
                                socket->write("209 OK\r\n");
                            } else if (line == "SPEAK") {
                                state->inDataMode = true;
                                state->dataAccum.clear();
                                socket->write("230 OK\r\n");
                            } else if (line == "QUIT") {
                                socket->write("231 OK\r\n");
                            } else {
                                socket->write("300 ERR UNKNOWN\r\n");
                            }
                            socket->flush();
                        }
                    });
                    connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
                }
            });
        }

        {
            QMutexLocker lock(&readyMutex);
            ready = ok;
            initialized = true;
            readyCond.wakeAll();
        }

        if (ok)
            exec();
    }
};

struct TestPolkitSubject
{
    QString kind;
    QVariantMap details;
};
Q_DECLARE_METATYPE(TestPolkitSubject)

struct TestPolkitAuthResult
{
    bool isAuthorized = false;
    bool isChallenge = false;
    QMap<QString, QString> details;
};
Q_DECLARE_METATYPE(TestPolkitAuthResult)

QDBusArgument &operator<<(QDBusArgument &arg, const TestPolkitSubject &subject)
{
    arg.beginStructure();
    arg << subject.kind << subject.details;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, TestPolkitSubject &subject)
{
    arg.beginStructure();
    arg >> subject.kind >> subject.details;
    arg.endStructure();
    return arg;
}

QDBusArgument &operator<<(QDBusArgument &arg, const TestPolkitAuthResult &result)
{
    arg.beginStructure();
    arg << result.isAuthorized << result.isChallenge << result.details;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, TestPolkitAuthResult &result)
{
    arg.beginStructure();
    arg >> result.isAuthorized >> result.isChallenge >> result.details;
    arg.endStructure();
    return arg;
}

class MockPolkitAuthority : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.PolicyKit1.Authority")

public:
    bool authorizeNext = false;
    int callCount = 0;
    QString lastActionId;
    QString lastSubjectKind;
    QString lastCallerName;
    quint32 lastFlags = 0;

public slots:
    TestPolkitAuthResult CheckAuthorization(const TestPolkitSubject &subject,
                                            const QString &actionId,
                                            const QMap<QString, QString> &details,
                                            quint32 flags,
                                            const QString &cancellationId)
    {
        Q_UNUSED(details)
        Q_UNUSED(cancellationId)
        ++callCount;
        lastActionId = actionId;
        lastSubjectKind = subject.kind;
        lastCallerName = subject.details.value(QStringLiteral("name")).toString();
        lastFlags = flags;
        return TestPolkitAuthResult{authorizeNext, false, {}};
    }
};

class MockSysHelper : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.lerp.SysHelper")

public:
    bool denyNext = false;
    int chargeThresholdCalls = 0;
    QString lastBatteryName;
    uint lastLimitPercent = 0;
    int ufwEnabledCalls = 0;
    bool lastUfwEnabled = false;
    int ufwOptionsCalls = 0;
    bool lastBlockAll = false;
    bool lastStealth = false;
    bool lastLogging = false;
    bool lastPolkit = false;

public slots:
    Q_SCRIPTABLE void SetChargeThreshold(const QString &batteryName, uint limitPercent)
    {
        ++chargeThresholdCalls;
        lastBatteryName = batteryName;
        lastLimitPercent = limitPercent;
        if (calledFromDBus())
            lastPolkit = message().isInteractiveAuthorizationAllowed();
        if (denyNext) {
            sendErrorReply(QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"),
                           QStringLiteral("Not authorized."));
        }
    }

    Q_SCRIPTABLE void SetUfwEnabled(bool enabled)
    {
        ++ufwEnabledCalls;
        lastUfwEnabled = enabled;
        if (calledFromDBus())
            lastPolkit = message().isInteractiveAuthorizationAllowed();
        if (denyNext) {
            sendErrorReply(QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"),
                           QStringLiteral("Not authorized."));
        }
    }

    Q_SCRIPTABLE void SetUfwOptions(bool blockAll, bool stealth, bool logging)
    {
        ++ufwOptionsCalls;
        lastBlockAll = blockAll;
        lastStealth = stealth;
        lastLogging = logging;
        if (calledFromDBus())
            lastPolkit = message().isInteractiveAuthorizationAllowed();
        if (denyNext) {
            sendErrorReply(QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"),
                           QStringLiteral("Not authorized."));
        }
    }
};

class MockRichNmManager : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.NetworkManager")
    Q_PROPERTY(QList<QDBusObjectPath> ActiveConnections READ activeConnections)

public:
    QList<QDBusObjectPath> devices;
    QList<QDBusObjectPath> activeCons;

    QList<QDBusObjectPath> activeConnections() const { return activeCons; }

public slots:
    QList<QDBusObjectPath> GetDevices() const { return devices; }
};

class MockRichAccounts : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.Accounts")

public:
    QList<QDBusObjectPath> cachedUsers;

public slots:
    QList<QDBusObjectPath> ListCachedUsers() const { return cachedUsers; }
};

class MockRichAccountsUser : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.Accounts.User")
    Q_PROPERTY(QString UserName READ userName)
    Q_PROPERTY(quint64 Uid READ uid)
    Q_PROPERTY(bool SystemAccount READ systemAccount)
    Q_PROPERTY(int AccountType READ accountType)
    Q_PROPERTY(QString RealName READ realName)
    Q_PROPERTY(QString HomeDirectory READ homeDirectory)
    Q_PROPERTY(QString Shell READ shell)
    Q_PROPERTY(QString IconFile READ iconFile)
    Q_PROPERTY(bool Locked READ locked)
    Q_PROPERTY(bool AutomaticLogin READ automaticLogin)

public:
    QString propUserName;
    quint64 propUid = 1000;
    bool propSystemAccount = false;
    int propAccountType = 0;
    QString propRealName;
    QString propHomeDirectory;
    QString propShell = QStringLiteral("/bin/bash");
    QString propIconFile;
    bool propLocked = false;
    bool propAutomaticLogin = false;

    QString userName() const { return propUserName; }
    quint64 uid() const { return propUid; }
    bool systemAccount() const { return propSystemAccount; }
    int accountType() const { return propAccountType; }
    QString realName() const { return propRealName; }
    QString homeDirectory() const { return propHomeDirectory; }
    QString shell() const { return propShell; }
    QString iconFile() const { return propIconFile; }
    bool locked() const { return propLocked; }
    bool automaticLogin() const { return propAutomaticLogin; }
};

class MockRichSystemd : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.systemd1.Manager")

public:
    QString unitFileState = QStringLiteral("enabled");
    QDBusObjectPath unitPath = QDBusObjectPath(QStringLiteral("/org/freedesktop/systemd1/unit/sshd_2eservice"));

public slots:
    void Subscribe() {}
    void Unsubscribe() {}

    QString GetUnitFileState(const QString &unit) const
    {
        Q_UNUSED(unit)
        return unitFileState;
    }

    QDBusObjectPath LoadUnit(const QString &unit) const
    {
        Q_UNUSED(unit)
        return unitPath;
    }
};

class MockRichSystemdUnit : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.systemd1.Unit")
    Q_PROPERTY(QString LoadState READ loadState)
    Q_PROPERTY(QString ActiveState READ activeState)
    Q_PROPERTY(QString SubState READ subState)
    Q_PROPERTY(QString UnitFileState READ unitFileState)

public:
    QString propLoadState = QStringLiteral("loaded");
    QString propActiveState = QStringLiteral("active");
    QString propSubState = QStringLiteral("running");
    QString propUnitFileState = QStringLiteral("enabled");

    QString loadState() const { return propLoadState; }
    QString activeState() const { return propActiveState; }
    QString subState() const { return propSubState; }
    QString unitFileState() const { return propUnitFileState; }
};

class MockSignalEmitter : public QObject
{
    Q_OBJECT
};

class TestSystem : public QObject
{
    Q_OBJECT

private slots:
    void portalSchemeParsing();
    void backlightNetlinkAndUeventFilter();
    void backlightReadsAndRefreshes();
    void backlightMissing();
    void backlightPrefersActualBrightness();
    void backlightFallsBackToBrightness();
    void backlightRejectsBadActualContents();
    void backlightSelectsFirstDeviceLexically();
    void backlightSkipsUnusableCandidates();
    void backlightRoundsHalfAwayFromZero();
    void backlightClampsAndStaysQuiet();
    void backlightHandlesZeroAndNegativeLevels();
    void backlightRecoversFromUnavailable();
    void backlightEmitsOnlyForExposedChanges();
    void backlightDoesNotModifyFiles();
    void backlightInstancesAreIndependent();
    void backlightValidatesWhitespaceAndJunk();
    void backlightFollowsSymlinkedDevice();
    void backlightIgnoresNonDirectories();
    void backlightEmptyOverrideUsesDefaultRoot();
    void backlightSetBrightnessViaLogind();
    void backlightSetBrightnessFailureSignal();
    void backlightPrioritizesRawOverPlatformAndFirmware();
    void backlightResolvesSessionSysfsAndWake();
    void logindInhibitor();
    void logindInhibitorFailure();
    void logindInhibitorAccessDeniedFallback();
    void hyprlandRequest();
    void hyprlandRequestMissingSocket();
    void hyprlandRequestAsync();
    void processInfoRssKiB();
    void capsLockOffscreenAndMask();
    void backdropShapeOffscreenAndProperties();
    void networkHelpersIpv4AndRfkill();
    void themeSyncAtomicIniPreservation();
    void portalDialogsParsingAndDbus();
    void gsettingsBridgeHelpersAndStatus();
    void systemInfoHelpersAndReadOnlyQueries();
    void systemdBridgeHelpersAndReadOnlyQueries();
    void accountsBridgeHelpersAndReadOnlyQueries();
    void networkBridgeHelpersAndReadOnlyQueries();
    void securityValidatorsAndRejectionGuards();
    void mockDBusWritePathsAndPolkitAuth();
    void clipboardBridgeHelpersAndPersistence();
    void udisks2BridgeHelpersAndMockDBus();
    void networkBridgeWifiMockDBus();
    void imeBridgeAndProcessTerminate();
    void securityBridgeHelpersAndMockDBus();
    void powerBridgeHelpersAndMockDBus();
    void printersBridgeHelpersAndPaperSize();
    void printersBridgeSaneScanners();
    void a11yBridgeHelpersStateAndHyprSocket();
    void a11yBridgeSsipSpeech();
    void evdevLayoutsKbdBacklightAndIpv4();
    void updatesBridgeHelpersAndNativeProbes();
    void shortcutsBridgePersistenceAndHyprSocket();
    void recorderBridgeHelpersAndEncoderProbe();
    void keyedListModelSurgicalDiff();
    void asyncRunnerGenerationCancellation();
    void sysHelperValidatorsAndPolkitAuth();
    void liveDbusSignalSubscriptions();
    void asyncRefreshAndReactiveModels();
    void nativeOpenPathAndA11yLuaBinds();
};

void TestSystem::portalSchemeParsing()
{
    QCOMPARE(PortalSettings::schemeFromVariant(QVariant(0u)), 0);
    QCOMPARE(PortalSettings::schemeFromVariant(QVariant(1u)), 1);
    QCOMPARE(PortalSettings::schemeFromVariant(QVariant(2u)), 2);
    QCOMPARE(PortalSettings::schemeFromVariant(QVariant(3u)), -1);
    QCOMPARE(PortalSettings::schemeFromVariant(QVariant(QStringLiteral("dark"))), -1);
    QCOMPARE(PortalSettings::schemeFromVariant(QVariant::fromValue(QDBusVariant(QVariant(2u)))), 2);
}

void TestSystem::backlightNetlinkAndUeventFilter()
{
    const QByteArray matchPacket = QByteArrayLiteral(
        "change@/devices/pci0000:00/backlight/intel_backlight\0ACTION=change\0SUBSYSTEM=backlight\0");
    const QByteArray otherSubsystem = QByteArrayLiteral(
        "change@/devices/virtual/power_supply/BAT0\0ACTION=change\0SUBSYSTEM=power_supply\0");
    const QByteArray partialMatch = QByteArrayLiteral(
        "change@/devices/backlight\0SUBSYSTEM=backlight_extra\0");

    QVERIFY(Brightness::isBacklightUevent(matchPacket));
    QVERIFY(!Brightness::isBacklightUevent(otherSubsystem));
    QVERIFY(!Brightness::isBacklightUevent(partialMatch));
    QVERIFY(!Brightness::isBacklightUevent(QByteArrayView()));

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("LERP_BACKLIGHT_ROOT", temp.path().toUtf8());
    Brightness first;
    Brightness second;
    // Both instances should initialize identically (netlink active or clean fallback).
    QCOMPARE(first.isNetlinkActive(), second.isNetlinkActive());
    qunsetenv("LERP_BACKLIGHT_ROOT");
}

static void writeFile(const QString &path, const QByteArray &data)
{
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(data);
}

void TestSystem::backlightReadsAndRefreshes()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString device = temp.filePath(QStringLiteral("intel_backlight"));
    QVERIFY(QDir().mkpath(device));
    writeFile(device + QStringLiteral("/max_brightness"), "1000\n");
    writeFile(device + QStringLiteral("/brightness"), "400\n");
    writeFile(device + QStringLiteral("/actual_brightness"), "400\n");

    qputenv("LERP_BACKLIGHT_ROOT", temp.path().toUtf8());
    Brightness brightness;
    QVERIFY(brightness.available());
    QCOMPARE(brightness.device(), QStringLiteral("intel_backlight"));
    QCOMPARE(brightness.percent(), 40);
    QCOMPARE(brightness.value(), 0.4);

    QSignalSpy spy(&brightness, &Brightness::changed);
    writeFile(device + QStringLiteral("/actual_brightness"), "750\n");
    brightness.refresh();
    QCOMPARE(brightness.percent(), 75);
    QVERIFY(spy.count() >= 1);
    qunsetenv("LERP_BACKLIGHT_ROOT");
}

void TestSystem::backlightMissing()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("LERP_BACKLIGHT_ROOT", temp.path().toUtf8());
    Brightness brightness;
    QVERIFY(!brightness.available());
    QCOMPARE(brightness.percent(), 0);
    qunsetenv("LERP_BACKLIGHT_ROOT");
}

namespace {

class ScopedBacklightRoot
{
public:
    explicit ScopedBacklightRoot(const QString &root)
    {
        qputenv("LERP_BACKLIGHT_ROOT", root.toUtf8());
    }

    ~ScopedBacklightRoot()
    {
        qunsetenv("LERP_BACKLIGHT_ROOT");
    }

    ScopedBacklightRoot(const ScopedBacklightRoot &) = delete;
    ScopedBacklightRoot &operator=(const ScopedBacklightRoot &) = delete;
};

bool writeBytes(const QString &path, const QByteArray &data)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    return file.write(data) == data.size();
}

bool makeDevice(const QString &root, const QString &name)
{
    return QDir().mkpath(root + QLatin1Char('/') + name);
}

bool writeAttribute(const QString &root, const QString &name,
                    const QString &attribute, const QByteArray &data)
{
    return writeBytes(root + QLatin1Char('/') + name + QLatin1Char('/') + attribute, data);
}

struct FileSnapshot
{
    QByteArray contents;
    qint64 size = 0;
    qint64 modifiedSeconds = 0;
    qint64 modifiedNanoseconds = 0;
    quint64 inode = 0;
};

bool snapshotFile(const QString &path, FileSnapshot *snapshot)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    snapshot->contents = file.readAll();
    file.close();

    struct stat info = {};
    const QByteArray nativePath = QFile::encodeName(path);
    if (::stat(nativePath.constData(), &info) != 0)
        return false;

    snapshot->size = static_cast<qint64>(info.st_size);
    snapshot->modifiedSeconds = static_cast<qint64>(info.st_mtim.tv_sec);
    snapshot->modifiedNanoseconds = static_cast<qint64>(info.st_mtim.tv_nsec);
    snapshot->inode = static_cast<quint64>(info.st_ino);
    return true;
}

} // namespace

void TestSystem::backlightPrefersActualBrightness()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(makeDevice(temp.path(), QStringLiteral("panel")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("brightness"), "10\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("actual_brightness"), "90\n"));

    ScopedBacklightRoot root(temp.path());
    Brightness brightness;
    QVERIFY(brightness.available());
    QCOMPARE(brightness.device(), QStringLiteral("panel"));
    QCOMPARE(brightness.percent(), 90);
    QCOMPARE(brightness.value(), 0.9);
}

void TestSystem::backlightFallsBackToBrightness()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(makeDevice(temp.path(), QStringLiteral("panel")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("brightness"), "25\n"));

    ScopedBacklightRoot root(temp.path());
    Brightness brightness;
    QVERIFY(brightness.available());
    QCOMPARE(brightness.device(), QStringLiteral("panel"));
    QCOMPARE(brightness.percent(), 25);
    QCOMPARE(brightness.value(), 0.25);
}

void TestSystem::backlightRejectsBadActualContents()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(makeDevice(temp.path(), QStringLiteral("panel")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("actual_brightness"), "garbage\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("brightness"), "25\n"));

    ScopedBacklightRoot root(temp.path());
    Brightness brightness;
    QVERIFY(!brightness.available());
    QCOMPARE(brightness.device(), QString());
    QCOMPARE(brightness.percent(), 0);
    QCOMPARE(brightness.value(), 0.0);
}

void TestSystem::backlightSelectsFirstDeviceLexically()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(makeDevice(temp.path(), QStringLiteral("aaa")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("aaa"),
                           QStringLiteral("max_brightness"), "10\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("aaa"),
                           QStringLiteral("actual_brightness"), "5\n"));
    QVERIFY(makeDevice(temp.path(), QStringLiteral("bbb")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("bbb"),
                           QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("bbb"),
                           QStringLiteral("actual_brightness"), "50\n"));

    ScopedBacklightRoot root(temp.path());
    Brightness brightness;
    QVERIFY(brightness.available());
    QCOMPARE(brightness.device(), QStringLiteral("aaa"));
    QCOMPARE(brightness.percent(), 50);
    QCOMPARE(brightness.value(), 0.5);
}

void TestSystem::backlightSkipsUnusableCandidates()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    // Missing max_brightness.
    QVERIFY(makeDevice(temp.path(), QStringLiteral("aaa")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("aaa"),
                           QStringLiteral("actual_brightness"), "5\n"));

    // Zero maximum.
    QVERIFY(makeDevice(temp.path(), QStringLiteral("aab")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("aab"),
                           QStringLiteral("max_brightness"), "0\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("aab"),
                           QStringLiteral("actual_brightness"), "5\n"));

    // Negative maximum.
    QVERIFY(makeDevice(temp.path(), QStringLiteral("aac")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("aac"),
                           QStringLiteral("max_brightness"), "-10\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("aac"),
                           QStringLiteral("actual_brightness"), "5\n"));

    QVERIFY(makeDevice(temp.path(), QStringLiteral("bbb")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("bbb"),
                           QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("bbb"),
                           QStringLiteral("actual_brightness"), "25\n"));

    ScopedBacklightRoot root(temp.path());
    Brightness brightness;
    QVERIFY(brightness.available());
    QCOMPARE(brightness.device(), QStringLiteral("bbb"));
    QCOMPARE(brightness.percent(), 25);
    QCOMPARE(brightness.value(), 0.25);
}

void TestSystem::backlightRoundsHalfAwayFromZero()
{
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QVERIFY(makeDevice(temp.path(), QStringLiteral("panel")));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                               QStringLiteral("max_brightness"), "8\n"));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                               QStringLiteral("actual_brightness"), "1\n"));

        ScopedBacklightRoot root(temp.path());
        Brightness brightness;
        QCOMPARE(brightness.percent(), 13);
        QCOMPARE(brightness.value(), 0.13);
        QCOMPARE(brightness.value(), brightness.percent() / 100.0);
    }
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QVERIFY(makeDevice(temp.path(), QStringLiteral("panel")));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                               QStringLiteral("max_brightness"), "3\n"));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                               QStringLiteral("actual_brightness"), "1\n"));

        ScopedBacklightRoot root(temp.path());
        Brightness brightness;
        QCOMPARE(brightness.percent(), 33);
        QCOMPARE(brightness.value(), 0.33);
        QCOMPARE(brightness.value(), brightness.percent() / 100.0);
    }
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QVERIFY(makeDevice(temp.path(), QStringLiteral("panel")));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                               QStringLiteral("max_brightness"), "1000\n"));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                               QStringLiteral("actual_brightness"), "999\n"));

        ScopedBacklightRoot root(temp.path());
        Brightness brightness;
        QCOMPARE(brightness.percent(), 100);
        QCOMPARE(brightness.value(), 1.0);
        QCOMPARE(brightness.value(), brightness.percent() / 100.0);
    }
}

void TestSystem::backlightClampsAndStaysQuiet()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(makeDevice(temp.path(), QStringLiteral("panel")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("actual_brightness"), "150\n"));

    ScopedBacklightRoot root(temp.path());
    Brightness brightness;
    QVERIFY(brightness.available());
    QCOMPARE(brightness.percent(), 100);
    QCOMPARE(brightness.value(), 1.0);

    QSignalSpy spy(&brightness, &Brightness::changed);
    brightness.refresh();
    QCOMPARE(spy.count(), 0);

    // The raw ratio changes but the exposed percentage does not.
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("actual_brightness"), "200\n"));
    brightness.refresh();
    QCOMPARE(brightness.percent(), 100);
    QCOMPARE(brightness.value(), 1.0);
    QCOMPARE(spy.count(), 0);
}

void TestSystem::backlightHandlesZeroAndNegativeLevels()
{
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QVERIFY(makeDevice(temp.path(), QStringLiteral("panel")));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                               QStringLiteral("max_brightness"), "100\n"));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                               QStringLiteral("actual_brightness"), "0\n"));

        ScopedBacklightRoot root(temp.path());
        Brightness brightness;
        QVERIFY(brightness.available());
        QCOMPARE(brightness.percent(), 0);
        QCOMPARE(brightness.value(), 0.0);
    }
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QVERIFY(makeDevice(temp.path(), QStringLiteral("bad")));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("bad"),
                               QStringLiteral("max_brightness"), "100\n"));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("bad"),
                               QStringLiteral("actual_brightness"), "-5\n"));

        ScopedBacklightRoot root(temp.path());
        Brightness brightness;
        QVERIFY(!brightness.available());
        QCOMPARE(brightness.device(), QString());
        QCOMPARE(brightness.percent(), 0);
        QCOMPARE(brightness.value(), 0.0);
    }
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QVERIFY(makeDevice(temp.path(), QStringLiteral("aaa")));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("aaa"),
                               QStringLiteral("max_brightness"), "100\n"));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("aaa"),
                               QStringLiteral("actual_brightness"), "-5\n"));
        QVERIFY(makeDevice(temp.path(), QStringLiteral("bbb")));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("bbb"),
                               QStringLiteral("max_brightness"), "100\n"));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("bbb"),
                               QStringLiteral("actual_brightness"), "50\n"));

        ScopedBacklightRoot root(temp.path());
        Brightness brightness;
        QVERIFY(brightness.available());
        QCOMPARE(brightness.device(), QStringLiteral("bbb"));
        QCOMPARE(brightness.percent(), 50);
        QCOMPARE(brightness.value(), 0.5);
    }
}

void TestSystem::backlightRecoversFromUnavailable()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    ScopedBacklightRoot root(temp.path());
    Brightness brightness;
    QVERIFY(!brightness.available());
    QCOMPARE(brightness.device(), QString());
    QCOMPARE(brightness.percent(), 0);
    QCOMPARE(brightness.value(), 0.0);

    QSignalSpy spy(&brightness, &Brightness::changed);
    brightness.refresh();
    brightness.refresh();
    QCOMPARE(spy.count(), 0);

    QVERIFY(makeDevice(temp.path(), QStringLiteral("panel")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("actual_brightness"), "30\n"));
    brightness.refresh();
    QVERIFY(brightness.available());
    QCOMPARE(brightness.device(), QStringLiteral("panel"));
    QCOMPARE(brightness.percent(), 30);
    QCOMPARE(brightness.value(), 0.3);
    QCOMPARE(spy.count(), 1);
}

void TestSystem::backlightEmitsOnlyForExposedChanges()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(makeDevice(temp.path(), QStringLiteral("one")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("one"),
                           QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("one"),
                           QStringLiteral("actual_brightness"), "40\n"));

    ScopedBacklightRoot root(temp.path());
    Brightness brightness;
    QVERIFY(brightness.available());
    QCOMPARE(brightness.device(), QStringLiteral("one"));

    QSignalSpy spy(&brightness, &Brightness::changed);
    brightness.refresh();
    QCOMPARE(spy.count(), 0);

    // Same percentage, lexically earlier device: only the name changes.
    QVERIFY(makeDevice(temp.path(), QStringLiteral("aaa")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("aaa"),
                           QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("aaa"),
                           QStringLiteral("actual_brightness"), "40\n"));
    brightness.refresh();
    QCOMPARE(brightness.device(), QStringLiteral("aaa"));
    QCOMPARE(brightness.percent(), 40);
    QCOMPARE(spy.count(), 1);

    QVERIFY(writeAttribute(temp.path(), QStringLiteral("aaa"),
                           QStringLiteral("actual_brightness"), "60\n"));
    brightness.refresh();
    QCOMPARE(brightness.percent(), 60);
    QCOMPARE(brightness.value(), 0.6);
    QCOMPARE(spy.count(), 2);
}

void TestSystem::backlightDoesNotModifyFiles()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(makeDevice(temp.path(), QStringLiteral("panel")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("brightness"), "40\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                           QStringLiteral("actual_brightness"), "40\n"));

    const QStringList paths = {
        temp.filePath(QStringLiteral("panel/max_brightness")),
        temp.filePath(QStringLiteral("panel/brightness")),
        temp.filePath(QStringLiteral("panel/actual_brightness")),
    };
    for (const QString &path : paths) {
        QVERIFY(QFile::setPermissions(path, QFile::ReadOwner | QFile::ReadGroup
                                                | QFile::ReadOther));
    }

    std::vector<FileSnapshot> before(paths.size());
    for (int i = 0; i < paths.size(); ++i)
        QVERIFY(snapshotFile(paths.at(i), &before[static_cast<std::size_t>(i)]));

    ScopedBacklightRoot root(temp.path());
    Brightness brightness;
    QVERIFY(brightness.available());
    brightness.refresh();

    for (int i = 0; i < paths.size(); ++i) {
        FileSnapshot after;
        QVERIFY(snapshotFile(paths.at(i), &after));
        const FileSnapshot &original = before[static_cast<std::size_t>(i)];
        QCOMPARE(after.contents, original.contents);
        QCOMPARE(after.size, original.size);
        QCOMPARE(after.modifiedSeconds, original.modifiedSeconds);
        QCOMPARE(after.modifiedNanoseconds, original.modifiedNanoseconds);
        QCOMPARE(after.inode, original.inode);
    }
}

void TestSystem::backlightInstancesAreIndependent()
{
    QTemporaryDir firstTemp;
    QVERIFY(firstTemp.isValid());
    QVERIFY(makeDevice(firstTemp.path(), QStringLiteral("alpha")));
    QVERIFY(writeAttribute(firstTemp.path(), QStringLiteral("alpha"),
                           QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(firstTemp.path(), QStringLiteral("alpha"),
                           QStringLiteral("actual_brightness"), "10\n"));

    QTemporaryDir secondTemp;
    QVERIFY(secondTemp.isValid());
    QVERIFY(makeDevice(secondTemp.path(), QStringLiteral("beta")));
    QVERIFY(writeAttribute(secondTemp.path(), QStringLiteral("beta"),
                           QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(secondTemp.path(), QStringLiteral("beta"),
                           QStringLiteral("actual_brightness"), "80\n"));

    ScopedBacklightRoot firstRoot(firstTemp.path());
    Brightness first;
    QCOMPARE(first.device(), QStringLiteral("alpha"));
    QCOMPARE(first.percent(), 10);

    qputenv("LERP_BACKLIGHT_ROOT", secondTemp.path().toUtf8());
    Brightness second;
    QCOMPARE(second.device(), QStringLiteral("beta"));
    QCOMPARE(second.percent(), 80);

    // The second construction did not disturb the first instance.
    QCOMPARE(first.device(), QStringLiteral("alpha"));
    QCOMPARE(first.percent(), 10);
    QCOMPARE(first.value(), 0.1);
}

void TestSystem::backlightValidatesWhitespaceAndJunk()
{
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QVERIFY(makeDevice(temp.path(), QStringLiteral("panel")));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                               QStringLiteral("max_brightness"), "  1000 \n"));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                               QStringLiteral("actual_brightness"), " 400 \n"));

        ScopedBacklightRoot root(temp.path());
        Brightness brightness;
        QVERIFY(brightness.available());
        QCOMPARE(brightness.percent(), 40);
        QCOMPARE(brightness.value(), 0.4);
    }
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QVERIFY(makeDevice(temp.path(), QStringLiteral("aaa")));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("aaa"),
                               QStringLiteral("max_brightness"), "12x\n"));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("aaa"),
                               QStringLiteral("actual_brightness"), "50\n"));

        QVERIFY(makeDevice(temp.path(), QStringLiteral("aab")));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("aab"),
                               QStringLiteral("max_brightness"), QByteArray()));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("aab"),
                               QStringLiteral("actual_brightness"), "50\n"));

        QVERIFY(makeDevice(temp.path(), QStringLiteral("bbb")));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("bbb"),
                               QStringLiteral("max_brightness"), "100\n"));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("bbb"),
                               QStringLiteral("actual_brightness"), "25\n"));

        ScopedBacklightRoot root(temp.path());
        Brightness brightness;
        QVERIFY(brightness.available());
        QCOMPARE(brightness.device(), QStringLiteral("bbb"));
        QCOMPARE(brightness.percent(), 25);
    }
}

void TestSystem::backlightFollowsSymlinkedDevice()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString realDevice = temp.filePath(QStringLiteral("real/panel"));
    QVERIFY(QDir().mkpath(realDevice));
    QVERIFY(writeBytes(realDevice + QStringLiteral("/max_brightness"), "100\n"));
    QVERIFY(writeBytes(realDevice + QStringLiteral("/actual_brightness"), "42\n"));

    const QString rootPath = temp.filePath(QStringLiteral("root"));
    QVERIFY(QDir().mkpath(rootPath));
    const QString linkPath = rootPath + QStringLiteral("/linked_backlight");
    QVERIFY(QFile::link(realDevice, linkPath));
    QVERIFY(QFileInfo(linkPath).isSymLink());
    QVERIFY(QFileInfo(linkPath).isDir());

    ScopedBacklightRoot root(rootPath);
    Brightness brightness;
    QVERIFY(brightness.available());
    QCOMPARE(brightness.device(), QStringLiteral("linked_backlight"));
    QCOMPARE(brightness.percent(), 42);
    QCOMPARE(brightness.value(), 0.42);
}

void TestSystem::backlightIgnoresNonDirectories()
{
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QVERIFY(writeBytes(temp.filePath(QStringLiteral("notes.txt")),
                           "not a backlight\n"));
        QVERIFY(QDir().mkpath(temp.filePath(QStringLiteral(".hidden"))));
        QVERIFY(writeBytes(temp.filePath(QStringLiteral(".hidden/max_brightness")),
                           "100\n"));
        QVERIFY(writeBytes(temp.filePath(QStringLiteral(".hidden/actual_brightness")),
                           "10\n"));
        QVERIFY(makeDevice(temp.path(), QStringLiteral("panel")));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                               QStringLiteral("max_brightness"), "100\n"));
        QVERIFY(writeAttribute(temp.path(), QStringLiteral("panel"),
                               QStringLiteral("actual_brightness"), "60\n"));

        ScopedBacklightRoot root(temp.path());
        Brightness brightness;
        QVERIFY(brightness.available());
        QCOMPARE(brightness.device(), QStringLiteral("panel"));
        QCOMPARE(brightness.percent(), 60);
    }
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString rootFile = temp.filePath(QStringLiteral("backlight-root"));
        QVERIFY(writeBytes(rootFile, "not a directory\n"));

        ScopedBacklightRoot root(rootFile);
        Brightness brightness;
        QVERIFY(!brightness.available());
        QCOMPARE(brightness.device(), QString());
        QCOMPARE(brightness.percent(), 0);
        QCOMPARE(brightness.value(), 0.0);
    }
}

void TestSystem::backlightEmptyOverrideUsesDefaultRoot()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString fixtureName =
        QStringLiteral("lerp_tst_override_%1").arg(QCoreApplication::applicationPid());
    QVERIFY(makeDevice(temp.path(), fixtureName));
    QVERIFY(writeAttribute(temp.path(), fixtureName,
                           QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), fixtureName,
                           QStringLiteral("actual_brightness"), "10\n"));

    {
        ScopedBacklightRoot root(temp.path());
        Brightness fixture;
        QVERIFY(fixture.available());
        QCOMPARE(fixture.device(), fixtureName);
    }

    qputenv("LERP_BACKLIGHT_ROOT", QByteArray());
    Brightness fallback;
    QVERIFY(fallback.device() != fixtureName);
    fallback.refresh();
    QVERIFY(fallback.device() != fixtureName);
    if (fallback.available()) {
        QVERIFY(fallback.percent() >= 0);
        QVERIFY(fallback.percent() <= 100);
        QCOMPARE(fallback.value(), fallback.percent() / 100.0);
    } else {
        QCOMPARE(fallback.device(), QString());
        QCOMPARE(fallback.percent(), 0);
        QCOMPARE(fallback.value(), 0.0);
    }
    qunsetenv("LERP_BACKLIGHT_ROOT");
}

namespace {

struct LogindFixture
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    FakeLogin1 fake;
    FakeLogin1Session fakeSession;
    bool object = false;
    bool sessionObject = false;
    bool service = false;

    LogindFixture()
    {
        if (!bus.isConnected())
            return;
        object = bus.registerObject(QStringLiteral("/org/freedesktop/login1"), &fake,
                                    QDBusConnection::ExportAllSlots);
        sessionObject = bus.registerObject(QStringLiteral("/org/freedesktop/login1/session/auto"),
                                           &fakeSession, QDBusConnection::ExportAllSlots);
        service = object && sessionObject
            && bus.registerService(QStringLiteral("org.freedesktop.login1"));
        qputenv("LERP_LOGIND_BUS", "session");
    }

    ~LogindFixture()
    {
        if (service)
            bus.unregisterService(QStringLiteral("org.freedesktop.login1"));
        if (sessionObject)
            bus.unregisterObject(QStringLiteral("/org/freedesktop/login1/session/auto"));
        if (object)
            bus.unregisterObject(QStringLiteral("/org/freedesktop/login1"));
        qunsetenv("LERP_LOGIND_BUS");
    }

    bool ready() const { return service; }
};

} // namespace

void TestSystem::backlightSetBrightnessViaLogind()
{
    LogindFixture logind;
    if (!logind.ready())
        QSKIP("session bus or fake login1 service is unavailable");

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(makeDevice(temp.path(), QStringLiteral("intel_backlight")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("intel_backlight"),
                           QStringLiteral("max_brightness"), "1000\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("intel_backlight"),
                           QStringLiteral("actual_brightness"), "500\n"));

    ScopedBacklightRoot root(temp.path());
    Brightness brightness;
    QVERIFY(brightness.available());

    QSignalSpy failSpy(&brightness, &Brightness::setBrightnessFailed);
    brightness.setBrightness(75);
    QTRY_VERIFY_WITH_TIMEOUT(logind.fakeSession.called, 2000);
    QCOMPARE(logind.fakeSession.subsystem, QStringLiteral("backlight"));
    QCOMPARE(logind.fakeSession.name, QStringLiteral("intel_backlight"));
    QCOMPARE(logind.fakeSession.brightness, 750u);
    QCOMPARE(failSpy.count(), 0);
}

void TestSystem::backlightSetBrightnessFailureSignal()
{
    LogindFixture logind;
    if (!logind.ready())
        QSKIP("session bus or fake login1 service is unavailable");

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(makeDevice(temp.path(), QStringLiteral("intel_backlight")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("intel_backlight"),
                           QStringLiteral("max_brightness"), "1000\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("intel_backlight"),
                           QStringLiteral("actual_brightness"), "500\n"));

    ScopedBacklightRoot root(temp.path());
    Brightness brightness;
    QVERIFY(brightness.available());

    logind.fakeSession.failNext = true;
    QSignalSpy failSpy(&brightness, &Brightness::setBrightnessFailed);
    brightness.setBrightness(60);
    QTRY_COMPARE_WITH_TIMEOUT(failSpy.count(), 1, 2000);
    QCOMPARE(failSpy.at(0).at(0).toInt(), 60);
    QVERIFY(!failSpy.at(0).at(1).toString().isEmpty());
}

void TestSystem::backlightPrioritizesRawOverPlatformAndFirmware()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QVERIFY(makeDevice(temp.path(), QStringLiteral("acpi_video0")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("acpi_video0"), QStringLiteral("type"), "firmware\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("acpi_video0"), QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("acpi_video0"), QStringLiteral("actual_brightness"), "20\n"));

    QVERIFY(makeDevice(temp.path(), QStringLiteral("thinkpad_screen")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("thinkpad_screen"), QStringLiteral("type"), "platform\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("thinkpad_screen"), QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("thinkpad_screen"), QStringLiteral("actual_brightness"), "40\n"));

    QVERIFY(makeDevice(temp.path(), QStringLiteral("intel_backlight")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("intel_backlight"), QStringLiteral("type"), "raw\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("intel_backlight"), QStringLiteral("max_brightness"), "100\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("intel_backlight"), QStringLiteral("actual_brightness"), "80\n"));

    ScopedBacklightRoot root(temp.path());
    Brightness brightness;
    QVERIFY(brightness.available());
    QCOMPARE(brightness.device(), QStringLiteral("intel_backlight"));
    QCOMPARE(brightness.percent(), 80);

    // Removing the raw device falls back to platform before firmware even though acpi_video0 sorts earlier.
    QVERIFY(QDir(temp.filePath(QStringLiteral("intel_backlight"))).removeRecursively());
    brightness.refresh();
    QCOMPARE(brightness.device(), QStringLiteral("thinkpad_screen"));
    QCOMPARE(brightness.percent(), 40);
}

void TestSystem::backlightResolvesSessionSysfsAndWake()
{
    qDBusRegisterMetaType<FakeSessionEntry>();
    qDBusRegisterMetaType<QList<FakeSessionEntry>>();

    LogindFixture logind;
    if (!logind.ready())
        QSKIP("session bus or fake login1 service is unavailable");

    FakeLogin1Session resolvedSession;
    const QString resolvedPath = QStringLiteral("/org/freedesktop/login1/session/c2");
    QVERIFY(logind.bus.registerObject(resolvedPath, &resolvedSession, QDBusConnection::ExportAllSlots));
    auto unregisterResolved = qScopeGuard([&]() { logind.bus.unregisterObject(resolvedPath); });

    logind.fake.sessions = {
        FakeSessionEntry{QStringLiteral("c1"), static_cast<quint32>(::getuid()),
                         QStringLiteral("user"), QString(),
                         QDBusObjectPath(QStringLiteral("/org/freedesktop/login1/session/c1"))},
        FakeSessionEntry{QStringLiteral("c2"), static_cast<quint32>(::getuid()),
                         QStringLiteral("user"), QStringLiteral("seat0"),
                         QDBusObjectPath(resolvedPath)},
    };
    logind.fakeSession.failNext = true;

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(makeDevice(temp.path(), QStringLiteral("amdgpu_bl0")));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("amdgpu_bl0"), QStringLiteral("type"), "raw\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("amdgpu_bl0"), QStringLiteral("max_brightness"), "1000\n"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("amdgpu_bl0"), QStringLiteral("actual_brightness"), "500\n"));

    ScopedBacklightRoot root(temp.path());
    Brightness brightness;
    QVERIFY(brightness.available());
    QCOMPARE(brightness.percent(), 50);

    QSignalSpy failSpy(&brightness, &Brightness::setBrightnessFailed);
    brightness.setBrightness(70);
    QTRY_VERIFY_WITH_TIMEOUT(resolvedSession.called, 2000);
    QCOMPARE(resolvedSession.name, QStringLiteral("amdgpu_bl0"));
    QCOMPARE(resolvedSession.brightness, 700u);
    QCOMPARE(failSpy.count(), 0);

    // Direct sysfs brightness fallback when both /session/auto and resolved session fail.
    resolvedSession.failNext = true;
    const QString brightnessPath = temp.filePath(QStringLiteral("amdgpu_bl0/brightness"));
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("amdgpu_bl0"), QStringLiteral("brightness"), "500\n"));
    brightness.setBrightness(35);
    QTRY_COMPARE_WITH_TIMEOUT([&]() {
        QFile f(brightnessPath);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).trimmed() : QString();
    }(), QStringLiteral("350"), 2000);
    QCOMPARE(failSpy.count(), 0);

    // PrepareForSleep(false) re-reads hardware brightness on wake.
    QSignalSpy changedSpy(&brightness, &Brightness::changed);
    QVERIFY(writeAttribute(temp.path(), QStringLiteral("amdgpu_bl0"), QStringLiteral("actual_brightness"), "900\n"));
    QDBusMessage wake = QDBusMessage::createSignal(
        QStringLiteral("/org/freedesktop/login1"),
        QStringLiteral("org.freedesktop.login1.Manager"),
        QStringLiteral("PrepareForSleep"));
    wake << false;
    QVERIFY(logind.bus.send(wake));
    QTRY_COMPARE_WITH_TIMEOUT(brightness.percent(), 90, 2000);
    QVERIFY(changedSpy.count() >= 1);
}

void TestSystem::logindInhibitor()
{
    LogindFixture fixture;
    if (!fixture.ready())
        QSKIP("session bus or fake login1 service is unavailable");

    SystemInhibitor inhibitor;
    QCOMPARE(inhibitor.isActive(), false);
    QCOMPARE(inhibitor.fileDescriptor(), -1);

    inhibitor.setActive(true);
    QTRY_COMPARE_WITH_TIMEOUT(inhibitor.isActive(), true, 2000);
    QCOMPARE(inhibitor.error(), QString());
    QVERIFY(inhibitor.fileDescriptor() >= 0);
    QCOMPARE(fixture.fake.what, QStringLiteral("idle:sleep"));
    QCOMPARE(fixture.fake.who, QStringLiteral("Lerp"));
    QCOMPARE(fixture.fake.why, QStringLiteral("Keep Awake"));
    QCOMPARE(fixture.fake.mode, QStringLiteral("block"));

    const int fd = inhibitor.fileDescriptor();
    inhibitor.setActive(false);
    QCOMPARE(inhibitor.isActive(), false);
    QCOMPARE(inhibitor.fileDescriptor(), -1);
    QCOMPARE(::fcntl(fd, F_GETFD), -1);
}

void TestSystem::logindInhibitorFailure()
{
    LogindFixture fixture;
    if (!fixture.ready())
        QSKIP("session bus or fake login1 service is unavailable");

    fixture.fake.failNext = true;
    SystemInhibitor inhibitor;
    inhibitor.setActive(true);
    QTRY_VERIFY_WITH_TIMEOUT(!inhibitor.error().isEmpty(), 2000);
    QCOMPARE(inhibitor.isActive(), false);
    QCOMPARE(inhibitor.fileDescriptor(), -1);
}

void TestSystem::logindInhibitorAccessDeniedFallback()
{
    LogindFixture fixture;
    if (!fixture.ready())
        QSKIP("session bus or fake login1 service is unavailable");

    fixture.fake.denySleep = true;
    SystemInhibitor inhibitor;
    inhibitor.setActive(true);
    QTRY_COMPARE_WITH_TIMEOUT(inhibitor.isActive(), true, 2000);
    QCOMPARE(inhibitor.error(), QString());
    QVERIFY(inhibitor.fileDescriptor() >= 0);
    QCOMPARE(fixture.fake.what, QStringLiteral("idle"));
    QCOMPARE(fixture.fake.mode, QStringLiteral("block"));

    inhibitor.setActive(false);
    QCOMPARE(inhibitor.isActive(), false);
    QCOMPARE(inhibitor.fileDescriptor(), -1);
}

void TestSystem::hyprlandRequest()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    FakeHyprSocket server;
    server.path = temp.filePath(QStringLiteral("hypr.sock"));
    server.start();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(server.path), 2000);

    HyprlandRequest request;
    const QString reply = request.request(server.path, QStringLiteral("j/activewindow"));
    QCOMPARE(reply, QStringLiteral("ok"));

    QMutexLocker lock(&server.mutex);
    QCOMPARE(server.command, QStringLiteral("j/activewindow"));
    lock.unlock();

    server.quit();
    QVERIFY(server.wait(2000));
}

void TestSystem::hyprlandRequestMissingSocket()
{
    HyprlandRequest request;
    const QString reply = request.request(QStringLiteral("/tmp/lerp-no-such-hypr-socket"),
                                          QStringLiteral("j/activewindow"));
    QVERIFY(reply.isEmpty());
}

void TestSystem::hyprlandRequestAsync()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    FakeHyprSocket server;
    server.path = temp.filePath(QStringLiteral("hypr-async.sock"));
    server.reply = QStringLiteral("{\"clients\":[]}\n");
    server.start();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(server.path), 2000);

    HyprlandRequest request;
    QSignalSpy spy(&request, &HyprlandRequest::finished);

    const int okId = request.requestAsync(server.path, QStringLiteral("j/clients"));
    QVERIFY(okId > 0);
    QCOMPARE(spy.count(), 0);
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 2000);
    QCOMPARE(spy.at(0).at(0).toInt(), okId);
    QCOMPARE(spy.at(0).at(1).toString(), QStringLiteral("{\"clients\":[]}"));
    QCOMPARE(spy.at(0).at(2).toBool(), true);

    spy.clear();
    const int emptyId = request.requestAsync(QString(), QStringLiteral("j/clients"));
    QVERIFY(emptyId > okId);
    QCOMPARE(spy.count(), 0);
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 2000);
    QCOMPARE(spy.at(0).at(0).toInt(), emptyId);
    QCOMPARE(spy.at(0).at(1).toString(), QString());
    QCOMPARE(spy.at(0).at(2).toBool(), false);

    // Missing socket must not emit finished() synchronously before requestAsync() returns.
    spy.clear();
    int seenIdBeforeReturn = -1;
    auto conn = connect(&request, &HyprlandRequest::finished, this,
                        [&seenIdBeforeReturn](int id, const QString &, bool) {
                            seenIdBeforeReturn = id;
                        });
    const int missingId = request.requestAsync(temp.filePath(QStringLiteral("missing.sock")),
                                               QStringLiteral("j/clients"));
    QCOMPARE(seenIdBeforeReturn, -1);
    QCOMPARE(spy.count(), 0);
    QObject::disconnect(conn);
    QVERIFY(missingId > emptyId);
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 2000);
    QCOMPARE(spy.at(0).at(0).toInt(), missingId);
    QCOMPARE(spy.at(0).at(2).toBool(), false);

    // Cancelling an immediate-error request before the 0ms timer fires suppresses finished().
    spy.clear();
    const int cancelMissingId = request.requestAsync(temp.filePath(QStringLiteral("missing2.sock")),
                                                     QStringLiteral("j/clients"));
    QCOMPARE(spy.count(), 0);
    request.cancel(cancelMissingId);
    QTest::qWait(50);
    QCOMPARE(spy.count(), 0);

    spy.clear();
    const int cancelId = request.requestAsync(server.path, QStringLiteral("j/clients"));
    request.cancel(cancelId);
    QTest::qWait(150);
    QCOMPARE(spy.count(), 0);

    server.quit();
    QVERIFY(server.wait(2000));
}

void TestSystem::processInfoRssKiB()
{
    ProcessInfo procInfo;
    const qint64 selfPid = QCoreApplication::applicationPid();
    const QVariantMap live = procInfo.rssKiB({selfPid, -5, 0, QStringLiteral("bad")});
    const QString selfKey = QString::number(selfPid);
    QVERIFY(live.contains(selfKey));
    QVERIFY(live.value(selfKey).toLongLong() > 0);
    QCOMPARE(live.size(), 1);

    QTemporaryDir fakeProc;
    QVERIFY(fakeProc.isValid());
    QVERIFY(QDir().mkpath(fakeProc.filePath(QStringLiteral("101"))));
    QVERIFY(QDir().mkpath(fakeProc.filePath(QStringLiteral("102"))));
    QVERIFY(QDir().mkpath(fakeProc.filePath(QStringLiteral("103"))));
    writeFile(fakeProc.filePath(QStringLiteral("101/statm")), "5000 256 128 10 0 200 0\n");
    writeFile(fakeProc.filePath(QStringLiteral("102/statm")), "malformed\n");
    writeFile(fakeProc.filePath(QStringLiteral("103/statm")), "");

    const long pageSize = ::sysconf(_SC_PAGESIZE) > 0 ? ::sysconf(_SC_PAGESIZE) : 4096;
    const qint64 expectedKiB = (256LL * pageSize) / 1024LL;

    const QVariantMap synthetic = ProcessInfo::rssKiBFromRoot(
        {101, 101, QStringLiteral("102"), 103, 99999, 101.5}, fakeProc.path());
    QCOMPARE(synthetic.size(), 1);
    QCOMPARE(synthetic.value(QStringLiteral("101")).toLongLong(), expectedKiB);
}

void TestSystem::capsLockOffscreenAndMask()
{
    QVERIFY(!CapsLock::isCapsLocked(0u));
    QVERIFY(!CapsLock::isCapsLocked(1u << 0));
    QVERIFY(CapsLock::isCapsLocked(1u << 1));
    QVERIFY(CapsLock::isCapsLocked((1u << 1) | (1u << 4)));
    QVERIFY(!CapsLock::isCapsLocked(1u << 2));

    CapsLock caps;
    if (QGuiApplication::platformName() == QLatin1String("offscreen")) {
        QVERIFY(!caps.isAvailable());
        QVERIFY(!caps.isActive());
    }
}

void TestSystem::backdropShapeOffscreenAndProperties()
{
    BackdropShape shape;
    if (QGuiApplication::platformName() == QLatin1String("offscreen"))
        QVERIFY(!shape.isAvailable());

    QVERIFY(shape.active());
    QCOMPARE(shape.radius(), 0.0);

    QSignalSpy activeSpy(&shape, &BackdropShape::activeChanged);
    QSignalSpy radiusSpy(&shape, &BackdropShape::radiusChanged);

    shape.setActive(false);
    QVERIFY(!shape.active());
    QCOMPARE(activeSpy.count(), 1);
    shape.setActive(false);
    QCOMPARE(activeSpy.count(), 1);

    shape.setRadius(-5.0);
    QCOMPARE(shape.radius(), 0.0);
    QCOMPARE(radiusSpy.count(), 0);

    shape.setRadius(18.5);
    QCOMPARE(shape.radius(), 18.5);
    QCOMPARE(radiusSpy.count(), 1);
    shape.setRadius(18.5);
    QCOMPARE(radiusSpy.count(), 1);

    QSignalSpy variantSpy(&shape, &BackdropShape::variantChanged);
    QSignalSpy strengthSpy(&shape, &BackdropShape::strengthChanged);
    QCOMPARE(shape.variant(), QStringLiteral("default"));
    QCOMPARE(shape.strength(), 1.0);

    shape.setVariant(QStringLiteral("frost"));
    QCOMPARE(shape.variant(), QStringLiteral("frost"));
    QCOMPARE(variantSpy.count(), 1);
    shape.setVariant(QStringLiteral("frost"));
    QCOMPARE(variantSpy.count(), 1);

    shape.setStrength(1.5);
    QCOMPARE(shape.strength(), 1.0);
    QCOMPARE(strengthSpy.count(), 0);

    shape.setStrength(0.4);
    QCOMPARE(shape.strength(), 0.4);
    QCOMPARE(strengthSpy.count(), 1);
    shape.setStrength(-0.2);
    QCOMPARE(shape.strength(), 0.0);
    QCOMPARE(strengthSpy.count(), 2);
}

namespace {

class ScopedEnvVar
{
public:
    ScopedEnvVar(const char *name, const QByteArray &value)
        : m_name(name)
        , m_hadOld(qEnvironmentVariableIsSet(name))
        , m_old(qgetenv(name))
    {
        qputenv(m_name, value);
    }

    ~ScopedEnvVar()
    {
        if (m_hadOld)
            qputenv(m_name, m_old);
        else
            qunsetenv(m_name);
    }

private:
    const char *m_name;
    bool m_hadOld;
    QByteArray m_old;
};

QString readTextFile(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(f.readAll());
}

} // namespace

void TestSystem::networkHelpersIpv4AndRfkill()
{
    NetworkHelpers net;
    QCOMPARE(net.ipv4Address(QStringLiteral("lo")), QString());
    QCOMPARE(net.ipv4Address(QStringLiteral("lerp-nonexistent-iface-0")), QString());

    const QString anyIpv4 = net.ipv4Address(QString());
    if (!anyIpv4.isEmpty()) {
        QVERIFY(!anyIpv4.startsWith(QLatin1String("127.")));
    }

    // Verify named lookup matches a live non-loopback IPv4 interface when present.
    for (const QNetworkInterface &iface : QNetworkInterface::allInterfaces()) {
        if (iface.flags().testFlag(QNetworkInterface::IsLoopBack))
            continue;
        for (const QNetworkAddressEntry &entry : iface.addressEntries()) {
            const QHostAddress ip = entry.ip();
            if (ip.protocol() == QAbstractSocket::IPv4Protocol && !ip.isLoopback()
                && !ip.isLinkLocal()) {
                QCOMPARE(net.ipv4Address(iface.name()), ip.toString());
                break;
            }
        }
    }

    QTemporaryDir rfkillRoot;
    QVERIFY(rfkillRoot.isValid());
    QVERIFY(QDir().mkpath(rfkillRoot.filePath(QStringLiteral("rfkill0"))));
    QVERIFY(QDir().mkpath(rfkillRoot.filePath(QStringLiteral("rfkill1"))));
    QVERIFY(QDir().mkpath(rfkillRoot.filePath(QStringLiteral("rfkill2"))));

    writeFile(rfkillRoot.filePath(QStringLiteral("rfkill0/type")), "wlan\n");
    writeFile(rfkillRoot.filePath(QStringLiteral("rfkill0/soft")), "0\n");
    writeFile(rfkillRoot.filePath(QStringLiteral("rfkill0/hard")), "0\n");

    writeFile(rfkillRoot.filePath(QStringLiteral("rfkill1/type")), "bluetooth\n");
    writeFile(rfkillRoot.filePath(QStringLiteral("rfkill1/soft")), "1\n");
    writeFile(rfkillRoot.filePath(QStringLiteral("rfkill1/hard")), "0\n");

    writeFile(rfkillRoot.filePath(QStringLiteral("rfkill2/type")), "wwan\n");
    writeFile(rfkillRoot.filePath(QStringLiteral("rfkill2/soft")), "0\n");
    writeFile(rfkillRoot.filePath(QStringLiteral("rfkill2/hard")), "1\n");

    ScopedEnvVar envRoot("LERP_RFKILL_ROOT", rfkillRoot.path().toUtf8());
    QCOMPARE(net.rfkillBlocked(QStringLiteral("wlan")), false);
    QCOMPARE(net.rfkillBlocked(QStringLiteral("wifi")), false);
    QCOMPARE(net.rfkillBlocked(QStringLiteral("bluetooth")), true);
    QCOMPARE(net.rfkillBlocked(QStringLiteral("wwan")), true);
    QCOMPARE(net.rfkillBlocked(QStringLiteral("all")), true);
    QCOMPARE(net.rfkillBlocked(QString()), true);
    QCOMPARE(net.rfkillBlocked(QStringLiteral("unknown-radio")), false);

    // Verify setRfkillDevice writes exact packed rfkill_event payload.
    const QString fakeDev = rfkillRoot.filePath(QStringLiteral("dev-rfkill"));
    writeFile(fakeDev, QByteArray());
    QVERIFY(NetworkHelpers::setRfkillDevice(QStringLiteral("wlan"), true, fakeDev));
    QFile devFile(fakeDev);
    QVERIFY(devFile.open(QIODevice::ReadOnly));
    const QByteArray written = devFile.readAll();
    devFile.close();
    QCOMPARE(written.size(), static_cast<qsizetype>(sizeof(rfkill_event)));
    rfkill_event ev{};
    std::memcpy(&ev, written.constData(), sizeof(ev));
    QCOMPARE(ev.idx, 0u);
    QCOMPARE(ev.type, static_cast<__u8>(RFKILL_TYPE_WLAN));
    QCOMPARE(ev.op, static_cast<__u8>(RFKILL_OP_CHANGE_ALL));
    QCOMPARE(ev.soft, static_cast<__u8>(1));
    QCOMPARE(ev.hard, static_cast<__u8>(0));

    QVERIFY(!NetworkHelpers::setRfkillDevice(QStringLiteral("invalid"), true, fakeDev));
    QVERIFY(!NetworkHelpers::setRfkillDevice(
        QStringLiteral("all"), false, rfkillRoot.filePath(QStringLiteral("missing-dev"))));

    // Verify live rfkill watcher emits rfkillChanged when an event arrives on the rfkill device.
    const QString fifoPath = rfkillRoot.filePath(QStringLiteral("rfkill-fifo"));
    QCOMPARE(::mkfifo(QFile::encodeName(fifoPath).constData(), 0600), 0);
    // Open dummy write end first so watcher's O_RDONLY|O_NONBLOCK open does not hit EOF immediately.
    const int writeFd = ::open(QFile::encodeName(fifoPath).constData(), O_RDWR | O_CLOEXEC);
    QVERIFY(writeFd >= 0);
    auto closeFifo = qScopeGuard([&]() { ::close(writeFd); });

    ScopedEnvVar envDev("LERP_RFKILL_DEV", fifoPath.toUtf8());
    NetworkHelpers watcher;
    QSignalSpy rfkillSpy(&watcher, &NetworkHelpers::rfkillChanged);
    rfkill_event liveEv{};
    liveEv.idx = 0;
    liveEv.type = RFKILL_TYPE_WLAN;
    liveEv.op = RFKILL_OP_CHANGE;
    liveEv.soft = 1;
    QCOMPARE(::write(writeFd, &liveEv, sizeof(liveEv)), static_cast<ssize_t>(sizeof(liveEv)));
    QTRY_COMPARE_WITH_TIMEOUT(rfkillSpy.count(), 1, 2000);
}

void TestSystem::themeSyncAtomicIniPreservation()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString cfgDir = temp.filePath(QStringLiteral("config"));
    const QString dataDir = temp.filePath(QStringLiteral("data"));
    QVERIFY(QDir().mkpath(cfgDir + QStringLiteral("/gtk-3.0")));
    QVERIFY(QDir().mkpath(cfgDir + QStringLiteral("/qt6ct")));
    QVERIFY(QDir().mkpath(dataDir));

    const QString gtk3Path = cfgDir + QStringLiteral("/gtk-3.0/settings.ini");
    const QString gtk4Path = cfgDir + QStringLiteral("/gtk-4.0/settings.ini");
    const QString qt6Path = cfgDir + QStringLiteral("/qt6ct/qt6ct.conf");
    const QString qt5Path = cfgDir + QStringLiteral("/qt5ct/qt5ct.conf");

    writeFile(gtk3Path,
              "# user gtk3 config\n"
              "[Settings]\n"
              "gtk-cursor-theme-name=Adwaita\n"
              "gtk-application-prefer-dark-theme=0\n"
              "gtk-application-prefer-dark-theme=0\n"
              "gtk-enable-animations=1\n"
              "\n"
              "[Other]\n"
              "custom-key=keep-me\n");

    writeFile(qt6Path,
              "[Appearance]\n"
              "style=Fusion\n"
              "icon_theme=OldTheme\n"
              "\n"
              "[Fonts]\n"
              "general=\"Inter,11,-1,5,400,0,0,0,0,0\"\n");

    ScopedEnvVar envCfg("XDG_CONFIG_HOME", cfgDir.toUtf8());
    ScopedEnvVar envData("XDG_DATA_HOME", dataDir.toUtf8());
    ScopedEnvVar envSkip("LERP_SKIP_GSETTINGS", "1");

    ThemeSync sync;
    QVERIFY(sync.syncDesktopTheme(true, QString(), QStringLiteral("Papirus-Dark"), QString()));

    const QString gtk3Dark = readTextFile(gtk3Path);
    QVERIFY(gtk3Dark.contains(QLatin1String("# user gtk3 config\n")));
    QVERIFY(gtk3Dark.contains(QLatin1String("gtk-cursor-theme-name=Adwaita\n")));
    QVERIFY(gtk3Dark.contains(QLatin1String("gtk-enable-animations=1\n")));
    QVERIFY(gtk3Dark.contains(QLatin1String("[Other]\ncustom-key=keep-me\n")));
    QCOMPARE(gtk3Dark.count(QLatin1String("gtk-application-prefer-dark-theme=")), 1);
    QVERIFY(gtk3Dark.contains(QLatin1String("gtk-application-prefer-dark-theme=1\n")));
    QVERIFY(gtk3Dark.contains(QLatin1String("gtk-icon-theme-name=Papirus-Dark\n")));
    const QString expectedResolvedDark = ThemeSync::resolveGtkTheme(true, QString());
    QVERIFY(gtk3Dark.contains(QStringLiteral("gtk-theme-name=%1\n").arg(expectedResolvedDark)));

    const QString gtk4Dark = readTextFile(gtk4Path);
    QVERIFY(gtk4Dark.contains(QLatin1String("[Settings]\n")));
    QVERIFY(gtk4Dark.contains(QLatin1String("gtk-application-prefer-dark-theme=1\n")));
    QVERIFY(gtk4Dark.contains(QLatin1String("gtk-icon-theme-name=Papirus-Dark\n")));

    const QString qt6Dark = readTextFile(qt6Path);
    QVERIFY(qt6Dark.contains(QLatin1String("style=Fusion\n")));
    QVERIFY(qt6Dark.contains(QLatin1String("icon_theme=Papirus-Dark\n")));
    QVERIFY(qt6Dark.contains(QLatin1String("[Fonts]\ngeneral=\"Inter,11,-1,5,400,0,0,0,0,0\"\n")));
    QVERIFY(!QFileInfo::exists(qt5Path));

    QVERIFY(sync.syncDesktopTheme(false, QStringLiteral("adw-gtk3"),
                                  QStringLiteral("Papirus-Light"), QStringLiteral("Inter 11")));
    const QString gtk3Light = readTextFile(gtk3Path);
    QVERIFY(gtk3Light.contains(QLatin1String("gtk-application-prefer-dark-theme=0\n")));
    QVERIFY(gtk3Light.contains(QLatin1String("gtk-theme-name=adw-gtk3\n")));
    QVERIFY(gtk3Light.contains(QLatin1String("gtk-icon-theme-name=Papirus-Light\n")));
    QVERIFY(gtk3Light.contains(QLatin1String("gtk-font-name=Inter 11\n")));
    QVERIFY(gtk3Light.contains(QLatin1String("custom-key=keep-me\n")));

    const QString gtk4Light = readTextFile(gtk4Path);
    QVERIFY(gtk4Light.contains(QLatin1String("gtk-application-prefer-dark-theme=0\n")));
    QVERIFY(gtk4Light.contains(QLatin1String("gtk-icon-theme-name=Papirus-Light\n")));
    QVERIFY(gtk4Light.contains(QLatin1String("gtk-font-name=Inter 11\n")));
    QVERIFY(!gtk4Light.contains(QLatin1String("gtk-theme-name=")));

    // "hicolor" icon theme should be ignored so existing icon_theme stays intact.
    QVERIFY(sync.syncDesktopTheme(false, QString(), QStringLiteral("hicolor"), QString()));
    QVERIFY(readTextFile(qt6Path).contains(QLatin1String("icon_theme=Papirus-Light\n")));
}

void TestSystem::portalDialogsParsingAndDbus()
{
    bool ok = false;
    QVariantMap okResults;
    okResults.insert(QStringLiteral("uris"),
                     QStringList{QStringLiteral("file:///tmp/my%20folder")});
    QCOMPARE(PortalDialogs::localPathFromPortalResults(0, okResults, &ok),
             QStringLiteral("/tmp/my folder"));
    QVERIFY(ok);

    QCOMPARE(PortalDialogs::localPathFromPortalResults(1, okResults, &ok), QString());
    QVERIFY(!ok);

    QCOMPARE(PortalDialogs::localPathFromPortalResults(0, QVariantMap(), &ok), QString());
    QVERIFY(!ok);

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        QSKIP("session bus is unavailable");

    const QString serviceName =
        QStringLiteral("org.lerp.TestPortal.p%1").arg(QCoreApplication::applicationPid());
    FakeFileChooserPortal fakePortal;
    const bool objRegistered = bus.registerObject(
        QStringLiteral("/org/freedesktop/portal/desktop"), &fakePortal,
        QDBusConnection::ExportAllSlots);
    const bool svcRegistered = objRegistered && bus.registerService(serviceName);
    if (!svcRegistered) {
        if (objRegistered)
            bus.unregisterObject(QStringLiteral("/org/freedesktop/portal/desktop"));
        QSKIP("could not register fake portal service on session bus");
    }

    auto cleanup = qScopeGuard([&]() {
        bus.unregisterService(serviceName);
        bus.unregisterObject(QStringLiteral("/org/freedesktop/portal/desktop"));
    });

    ScopedEnvVar envService("LERP_PORTAL_SERVICE", serviceName.toUtf8());

    PortalDialogs dialogs;
    QSignalSpy spy(&dialogs, &PortalDialogs::folderPicked);

    fakePortal.nextResponse = 0;
    fakePortal.nextUris = {QStringLiteral("file:///tmp/Picked%20Dir")};
    const int req1 = dialogs.pickFolder(QStringLiteral("Select Folder"), QStringLiteral("/tmp"));
    QVERIFY(req1 > 0);
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 2000);
    QCOMPARE(spy.at(0).at(0).toInt(), req1);
    QCOMPARE(spy.at(0).at(1).toString(), QStringLiteral("/tmp/Picked Dir"));
    QCOMPARE(spy.at(0).at(2).toBool(), true);
    QCOMPARE(fakePortal.lastTitle, QStringLiteral("Select Folder"));
    QCOMPARE(fakePortal.lastOptions.value(QStringLiteral("directory")).toBool(), true);
    QCOMPARE(fakePortal.lastOptions.value(QStringLiteral("current_folder")).toByteArray(),
             QByteArray("/tmp\0", 5));

    spy.clear();
    fakePortal.nextResponse = 1;
    fakePortal.nextUris.clear();
    const int req2 = dialogs.pickFolder(QStringLiteral("Cancel Folder"));
    QVERIFY(req2 > req1);
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 2000);
    QCOMPARE(spy.at(0).at(0).toInt(), req2);
    QCOMPARE(spy.at(0).at(1).toString(), QString());
    QCOMPARE(spy.at(0).at(2).toBool(), false);

    spy.clear();
    fakePortal.failNext = true;
    const int req3 = dialogs.pickFolder(QStringLiteral("Error Folder"));
    QVERIFY(req3 > req2);
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 2000);
    QCOMPARE(spy.at(0).at(0).toInt(), req3);
    QCOMPARE(spy.at(0).at(1).toString(), QString());
    QCOMPARE(spy.at(0).at(2).toBool(), false);

    // Portal daemon disappearing mid-request must cleanly fail pending dialogs.
    spy.clear();
    fakePortal.failNext = false;
    fakePortal.hangNext = true;
    const int req4 = dialogs.pickFolder(QStringLiteral("Orphan Folder"));
    QVERIFY(req4 > req3);
    QTest::qWait(50);
    QCOMPARE(spy.count(), 0);
    bus.unregisterService(serviceName);
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 2000);
    QCOMPARE(spy.at(0).at(0).toInt(), req4);
    QCOMPARE(spy.at(0).at(1).toString(), QString());
    QCOMPARE(spy.at(0).at(2).toBool(), false);
}

void TestSystem::gsettingsBridgeHelpersAndStatus()
{
    GSettingsBridge bridge;

    QCOMPARE(bridge.hasSchema(QStringLiteral("org.lerp.nonexistent.schema")), false);
    QCOMPARE(bridge.hasSchema(QString()), false);
    QCOMPARE(bridge.hasKey(QStringLiteral("org.lerp.nonexistent.schema"), QStringLiteral("key")),
             false);

    QCOMPARE(bridge.get(QStringLiteral("org.lerp.nonexistent.schema"), QStringLiteral("str"),
                        QStringLiteral("fallback"))
                 .toString(),
             QStringLiteral("fallback"));
    QCOMPARE(bridge.get(QStringLiteral("org.lerp.nonexistent.schema"), QStringLiteral("num"), 42)
                 .toInt(),
             42);
    QCOMPARE(bridge.get(QStringLiteral("org.lerp.nonexistent.schema"), QStringLiteral("flag"), true)
                 .toBool(),
             true);
    QCOMPARE(
        bridge.get(QStringLiteral("org.lerp.nonexistent.schema"), QStringLiteral("scale"), 1.25)
            .toDouble(),
        1.25);

    const QVariantMap status = bridge.a11yStatus();
    const QStringList flagKeys = {
        QStringLiteral("gsettings"),
        QStringLiteral("cursor_blink"),
        QStringLiteral("toolkit_a11y"),
        QStringLiteral("show_status_shapes"),
        QStringLiteral("reduced_motion"),
        QStringLiteral("high_contrast"),
        QStringLiteral("screen_reader"),
        QStringLiteral("screen_keyboard"),
        QStringLiteral("sticky_keys"),
        QStringLiteral("sticky_two_key_off"),
        QStringLiteral("sticky_beep"),
        QStringLiteral("slow_keys"),
        QStringLiteral("mouse_keys"),
        QStringLiteral("visual_bell"),
        QStringLiteral("osk_running"),
    };
    const QStringList intKeys = {
        QStringLiteral("cursor_size"),
        QStringLiteral("slow_delay"),
        QStringLiteral("mouse_init_delay"),
        QStringLiteral("mouse_max_speed"),
        QStringLiteral("double_click"),
    };

    QCOMPARE(status.size(), 23);
    for (const QString &key : flagKeys) {
        QVERIFY2(status.contains(key), qPrintable(key));
        QCOMPARE(status.value(key).typeId(), QMetaType::QString);
        const QString val = status.value(key).toString();
        QVERIFY2(val == QLatin1String("0") || val == QLatin1String("1"), qPrintable(key));
    }
    QCOMPARE(status.value(QStringLiteral("gsettings")).toString(),
             bridge.available() ? QStringLiteral("1") : QStringLiteral("0"));

    for (const QString &key : intKeys) {
        QVERIFY2(status.contains(key), qPrintable(key));
        QCOMPARE(status.value(key).typeId(), QMetaType::QString);
        bool ok = false;
        status.value(key).toString().toInt(&ok);
        QVERIFY2(ok, qPrintable(key));
    }

    QVERIFY(status.contains(QStringLiteral("text_scale")));
    QCOMPARE(status.value(QStringLiteral("text_scale")).typeId(), QMetaType::QString);
    bool scaleOk = false;
    const double scaleVal = status.value(QStringLiteral("text_scale")).toString().toDouble(&scaleOk);
    QVERIFY(scaleOk && std::isfinite(scaleVal));

    QVERIFY(status.contains(QStringLiteral("tp_send_events")));
    QCOMPARE(status.value(QStringLiteral("tp_send_events")).typeId(), QMetaType::QString);
    QVERIFY(!status.value(QStringLiteral("tp_send_events")).toString().isEmpty());

    QVERIFY(status.contains(QStringLiteral("osk_bin")));
    QCOMPARE(status.value(QStringLiteral("osk_bin")).typeId(), QMetaType::QString);

    QTemporaryDir fakeProc;
    QVERIFY(fakeProc.isValid());
    QVERIFY(QDir().mkpath(fakeProc.filePath(QStringLiteral("1001"))));
    QVERIFY(QDir().mkpath(fakeProc.filePath(QStringLiteral("1002"))));
    QVERIFY(QDir().mkpath(fakeProc.filePath(QStringLiteral("1003"))));
    QVERIFY(QDir().mkpath(fakeProc.filePath(QStringLiteral("1004"))));
    QVERIFY(QDir().mkpath(fakeProc.filePath(QStringLiteral("1005"))));
    QVERIFY(QDir().mkpath(fakeProc.filePath(QStringLiteral("self"))));
    QVERIFY(QDir().mkpath(fakeProc.filePath(QStringLiteral("0"))));

    writeFile(fakeProc.filePath(QStringLiteral("1001/comm")), "wvkbd\n");
    writeFile(fakeProc.filePath(QStringLiteral("1002/comm")), "wvkbd\n");
    writeFile(fakeProc.filePath(QStringLiteral("1003/comm")), "other\n");
    writeFile(fakeProc.filePath(QStringLiteral("1004/comm")), "lerp-very-long-\n");
    writeFile(fakeProc.filePath(QStringLiteral("1004/cmdline")),
              QByteArray("/usr/bin/lerp-very-long-osk-daemon\0--mode\0", 42));
    writeFile(fakeProc.filePath(QStringLiteral("1005/comm")), "lerp-very-long-\n");
    writeFile(fakeProc.filePath(QStringLiteral("1005/cmdline")),
              QByteArray("/usr/bin/lerp-very-long-different\0", 34));
    writeFile(fakeProc.filePath(QStringLiteral("self/comm")), "wvkbd\n");
    writeFile(fakeProc.filePath(QStringLiteral("0/comm")), "wvkbd\n");

    QList<qint64> shortPids =
        GSettingsBridge::findPidsByName(QStringLiteral("wvkbd"), fakeProc.path(), false);
    std::sort(shortPids.begin(), shortPids.end());
    QCOMPARE(shortPids, (QList<qint64>{1001, 1002}));

    QList<qint64> userPids =
        GSettingsBridge::findPidsByName(QStringLiteral("wvkbd"), fakeProc.path(), true);
    std::sort(userPids.begin(), userPids.end());
    QCOMPARE(userPids, (QList<qint64>{1001, 1002}));

    const QList<qint64> longPids = GSettingsBridge::findPidsByName(
        QStringLiteral("lerp-very-long-osk-daemon"), fakeProc.path(), false);
    QCOMPARE(longPids, (QList<qint64>{1004}));

    QVERIFY(GSettingsBridge::findPidsByName(QStringLiteral("nonexistent"), fakeProc.path(), false)
                .isEmpty());
    QVERIFY(GSettingsBridge::findPidsByName(QString(), fakeProc.path(), false).isEmpty());
    QVERIFY(GSettingsBridge::findPidsByName(QStringLiteral("wvkbd"), QString(), false).isEmpty());
}

void TestSystem::systemInfoHelpersAndReadOnlyQueries()
{
    QVERIFY(SystemInfo::isJunkDmi(QString()));
    QVERIFY(SystemInfo::isJunkDmi(QStringLiteral("   ")));
    QVERIFY(SystemInfo::isJunkDmi(QStringLiteral("None")));
    QVERIFY(SystemInfo::isJunkDmi(QStringLiteral("Not Applicable")));
    QVERIFY(SystemInfo::isJunkDmi(QStringLiteral("Not Specified")));
    QVERIFY(SystemInfo::isJunkDmi(QStringLiteral("N/A")));
    QVERIFY(SystemInfo::isJunkDmi(QStringLiteral("-")));
    QVERIFY(SystemInfo::isJunkDmi(QStringLiteral("Unknown Product")));
    QVERIFY(SystemInfo::isJunkDmi(QStringLiteral("To be filled by O.E.M.")));
    QVERIFY(SystemInfo::isJunkDmi(QStringLiteral("Default string")));
    QVERIFY(SystemInfo::isJunkDmi(QStringLiteral("System Product Name")));
    QVERIFY(SystemInfo::isJunkDmi(QStringLiteral("System Version")));
    QVERIFY(SystemInfo::isJunkDmi(QStringLiteral("Type1ProductConfigId")));
    QVERIFY(!SystemInfo::isJunkDmi(QStringLiteral("ThinkPad X1 Carbon")));
    QVERIFY(!SystemInfo::isJunkDmi(QStringLiteral("Framework Laptop 13")));

    QCOMPARE(SystemInfo::cleanVendor(QStringLiteral("Dell Inc.")), QStringLiteral("Dell"));
    QCOMPARE(SystemInfo::cleanVendor(QStringLiteral("ASUSTeK Computer Inc.")),
             QStringLiteral("ASUSTeK"));
    QCOMPARE(SystemInfo::cleanVendor(QStringLiteral("Intel Corporation")),
             QStringLiteral("Intel"));
    QCOMPARE(SystemInfo::cleanVendor(QStringLiteral("Gigabyte Corp.")),
             QStringLiteral("Gigabyte"));
    QCOMPARE(SystemInfo::cleanVendor(QStringLiteral("Micro-Star International Co., Ltd.")),
             QStringLiteral("Micro-Star International"));
    QCOMPARE(SystemInfo::cleanVendor(QStringLiteral("Lenovo")), QStringLiteral("Lenovo"));

    QCOMPARE(SystemInfo::cleanCpuName(QStringLiteral("Intel(R) Core(TM) i7-13700K CPU @ 3.40GHz")),
             QStringLiteral("Intel Core i7-13700K"));
    QCOMPARE(SystemInfo::cleanCpuName(QStringLiteral("AMD Ryzen 7 7840U w/ Radeon 780M Graphics")),
             QStringLiteral("AMD Ryzen 7 7840U"));
    QCOMPARE(SystemInfo::cleanCpuName(QStringLiteral("AMD Ryzen 5 5600G with Radeon Graphics")),
             QStringLiteral("AMD Ryzen 5 5600G"));
    QCOMPARE(SystemInfo::cleanCpuName(QStringLiteral("Custom   Chip CPU")),
             QStringLiteral("Custom Chip"));

    QCOMPARE(SystemInfo::roundMemTotalGb(0), 0);
    QCOMPARE(SystemInfo::roundMemTotalGb(1048576ULL), 1);
    QCOMPARE(SystemInfo::roundMemTotalGb(8000000ULL), 8);
    QCOMPARE(SystemInfo::roundMemTotalGb(16000000ULL), 16);
    QCOMPARE(SystemInfo::roundMemTotalGb(32500000ULL), 32);
    QCOMPARE(SystemInfo::roundMemTotalGb(65000000ULL), 64);

    QCOMPARE(SystemInfo::formatStorageBytes(-10.0), QStringLiteral("0 GB"));
    QCOMPARE(SystemInfo::formatStorageBytes(std::numeric_limits<double>::quiet_NaN()),
             QStringLiteral("0 GB"));
    QCOMPARE(SystemInfo::formatStorageBytes(0.0), QStringLiteral("0 GB"));
    QCOMPARE(SystemInfo::formatStorageBytes(512e9), QStringLiteral("512 GB"));
    QCOMPARE(SystemInfo::formatStorageBytes(1.5e12), QStringLiteral("1.5 TB"));
    QCOMPARE(SystemInfo::formatStorageBytes(2.0e12), QStringLiteral("2.0 TB"));

    const QHash<QString, QString> os = SystemInfo::parseOsRelease(QStringLiteral(
        "# os-release fixture\n"
        "\n"
        "NAME=\"Arch \\\"Custom\\\" Linux\"\n"
        "ID='arch'\n"
        "BUILD_ID=rolling\n"
        "MALFORMED_LINE\n"));
    QCOMPARE(os.value(QStringLiteral("NAME")), QStringLiteral("Arch \"Custom\" Linux"));
    QCOMPARE(os.value(QStringLiteral("ID")), QStringLiteral("arch"));
    QCOMPARE(os.value(QStringLiteral("BUILD_ID")), QStringLiteral("rolling"));
    QVERIFY(!os.contains(QStringLiteral("MALFORMED_LINE")));

    QCOMPARE(SystemInfo::formatSoundLabel(QStringLiteral("message-new-instant.oga")),
             QStringLiteral("Message New Instant"));
    QCOMPARE(SystemInfo::formatSoundLabel(QStringLiteral("bell_chime.wav")),
             QStringLiteral("Bell Chime"));
    QCOMPARE(SystemInfo::formatSoundLabel(QStringLiteral("ping")), QStringLiteral("Ping"));

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir1 = temp.filePath(QStringLiteral("sounds1"));
    const QString dir2 = temp.filePath(QStringLiteral("sounds2"));
    QVERIFY(QDir().mkpath(dir1));
    QVERIFY(QDir().mkpath(dir2));
    writeFile(dir1 + QStringLiteral("/bell-drip.wav"), "wav");
    writeFile(dir1 + QStringLiteral("/message-new.oga"), "oga");
    writeFile(dir1 + QStringLiteral("/audio-channel-front.oga"), "skip");
    writeFile(dir1 + QStringLiteral("/service-login.ogg"), "skip");
    writeFile(dir1 + QStringLiteral("/trash-empty.wav"), "skip");
    writeFile(dir1 + QStringLiteral("/readme.txt"), "skip");
    writeFile(dir2 + QStringLiteral("/bell-drip.ogg"), "dup");
    writeFile(dir2 + QStringLiteral("/crystal_ping.ogg"), "ogg");

    const QVariantList sounds = SystemInfo::scanAlertSounds(
        {dir1, dir2, temp.filePath(QStringLiteral("missing"))});
    QCOMPARE(sounds.size(), 3);
    QHash<QString, QString> soundPaths;
    for (const QVariant &entry : sounds) {
        const QVariantMap map = entry.toMap();
        soundPaths.insert(map.value(QStringLiteral("label")).toString(),
                          map.value(QStringLiteral("path")).toString());
    }
    QCOMPARE(soundPaths.value(QStringLiteral("Bell Drip")),
             dir1 + QStringLiteral("/bell-drip.wav"));
    QCOMPARE(soundPaths.value(QStringLiteral("Message New")),
             dir1 + QStringLiteral("/message-new.oga"));
    QCOMPARE(soundPaths.value(QStringLiteral("Crystal Ping")),
             dir2 + QStringLiteral("/crystal_ping.ogg"));

    SystemInfo info;
    const QVariantMap about = info.aboutInfo();
    const QStringList aboutKeys = {
        QStringLiteral("model"),         QStringLiteral("sub"),
        QStringLiteral("kind"),          QStringLiteral("hostname"),
        QStringLiteral("serial"),        QStringLiteral("cpu"),
        QStringLiteral("cpusub"),        QStringLiteral("gpu"),
        QStringLiteral("mem"),           QStringLiteral("disk"),
        QStringLiteral("diskused"),      QStringLiteral("disksub"),
        QStringLiteral("kernel"),        QStringLiteral("hyprland"),
        QStringLiteral("quickshell"),    QStringLiteral("osname"),
        QStringLiteral("osver"),         QStringLiteral("pretty"),
        QStringLiteral("logo"),          QStringLiteral("osid"),
        QStringLiteral("home"),          QStringLiteral("uptimeSeconds"),
    };
    for (const QString &key : aboutKeys)
        QVERIFY2(about.contains(key), qPrintable(key));
    QVERIFY(!about.value(QStringLiteral("kernel")).toString().isEmpty());
    QVERIFY(!about.value(QStringLiteral("mem")).toString().isEmpty());
    QVERIFY(!about.value(QStringLiteral("hostname")).toString().isEmpty());
    QVERIFY(about.value(QStringLiteral("uptimeSeconds")).toLongLong() >= 0);

    const QVariantMap sound = info.soundInfo();
    QVERIFY(sound.contains(QStringLiteral("player")));
    QVERIFY(sound.contains(QStringLiteral("pulseAvailable")));
    QVERIFY(sound.contains(QStringLiteral("pactl")));
    QVERIFY(sound.contains(QStringLiteral("balance")));
    QVERIFY(sound.contains(QStringLiteral("sounds")));
    QVERIFY(!sound.value(QStringLiteral("player")).toString().isEmpty());
    QCOMPARE(sound.value(QStringLiteral("pulseAvailable")).typeId(), QMetaType::Bool);
    QCOMPARE(sound.value(QStringLiteral("pactl")).toString(),
             sound.value(QStringLiteral("pulseAvailable")).toBool() ? QStringLiteral("1")
                                                                    : QStringLiteral("0"));
    const double balance = sound.value(QStringLiteral("balance")).toDouble();
    QVERIFY(balance >= -1.0 && balance <= 1.0);
    QCOMPARE(sound.value(QStringLiteral("sounds")).typeId(), QMetaType::QVariantList);

    const QVariantMap audioA11y = info.audioA11yStatus();
    QVERIFY(audioA11y.contains(QStringLiteral("audio")));
    QVERIFY(audioA11y.contains(QStringLiteral("audioAvailable")));
    QVERIFY(audioA11y.contains(QStringLiteral("mono")));
    QVERIFY(audioA11y.contains(QStringLiteral("monoActive")));
    QVERIFY(audioA11y.contains(QStringLiteral("default_sink")));
}

void TestSystem::systemdBridgeHelpersAndReadOnlyQueries()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString tzZiPath = temp.filePath(QStringLiteral("tzdata.zi"));
    writeFile(tzZiPath,
              "# tzdata.zi fixture\n"
              "Z Europe/Berlin 1:00 - CET\n"
              "Zone America/New_York -5:00 US EST\n"
              "L Europe/Berlin Europe/Zurich\n"
              "Link America/New_York US/Eastern\n"
              "Z Factory 0 - -00\n"
              "Z Etc/UTC 0 - UTC\n"
              "L UTC posix/UTC\n"
              "L UTC right/UTC\n"
              "Z Europe/Berlin 1:00 - CET\n");
    const QStringList parsedZones = SystemdBridge::parseTzDataZi(tzZiPath);
    QCOMPARE(parsedZones,
             (QStringList{QStringLiteral("America/New_York"), QStringLiteral("Etc/UTC"),
                          QStringLiteral("Europe/Berlin"), QStringLiteral("Europe/Zurich"),
                          QStringLiteral("US/Eastern")}));
    QVERIFY(parsedZones.contains(QStringLiteral("Etc/UTC")));
    QVERIFY(!parsedZones.contains(QStringLiteral("Factory")));
    QVERIFY(!parsedZones.contains(QStringLiteral("posix/UTC")));
    QVERIFY(!parsedZones.contains(QStringLiteral("right/UTC")));
    QVERIFY(SystemdBridge::parseTzDataZi(temp.filePath(QStringLiteral("missing.zi"))).isEmpty());

    const QString zoneRoot = temp.filePath(QStringLiteral("zoneinfo"));
    QVERIFY(QDir().mkpath(zoneRoot + QStringLiteral("/America")));
    QVERIFY(QDir().mkpath(zoneRoot + QStringLiteral("/Etc")));
    QVERIFY(QDir().mkpath(zoneRoot + QStringLiteral("/posix")));
    QVERIFY(QDir().mkpath(zoneRoot + QStringLiteral("/right")));
    const QByteArray tzifBytes("TZif2\0\0\0", 8);
    writeFile(zoneRoot + QStringLiteral("/America/Chicago"), tzifBytes);
    writeFile(zoneRoot + QStringLiteral("/UTC"), tzifBytes);
    writeFile(zoneRoot + QStringLiteral("/Etc/UTC"), tzifBytes);
    writeFile(zoneRoot + QStringLiteral("/posix/UTC"), tzifBytes);
    writeFile(zoneRoot + QStringLiteral("/right/UTC"), tzifBytes);
    writeFile(zoneRoot + QStringLiteral("/Factory"), tzifBytes);
    writeFile(zoneRoot + QStringLiteral("/.hidden"), tzifBytes);
    writeFile(zoneRoot + QStringLiteral("/America/Invalid"), "not-a-tzif");
    writeFile(zoneRoot + QStringLiteral("/iso3166.tab"), tzifBytes);

    const QStringList scannedZones = SystemdBridge::scanZoneinfoDir(zoneRoot);
    QCOMPARE(scannedZones,
             (QStringList{QStringLiteral("America/Chicago"), QStringLiteral("Etc/UTC"),
                          QStringLiteral("UTC")}));
    QVERIFY(scannedZones.contains(QStringLiteral("Etc/UTC")));
    QVERIFY(!scannedZones.contains(QStringLiteral("Factory")));
    QVERIFY(!scannedZones.contains(QStringLiteral("posix/UTC")));
    QVERIFY(!scannedZones.contains(QStringLiteral("right/UTC")));
    QVERIFY(SystemdBridge::scanZoneinfoDir(temp.filePath(QStringLiteral("no-zoneinfo"))).isEmpty());

    const QString tzTarget = zoneRoot + QStringLiteral("/Europe/Paris");
    QVERIFY(QDir().mkpath(zoneRoot + QStringLiteral("/Europe")));
    writeFile(tzTarget, tzifBytes);
    const QString localtimeLink = temp.filePath(QStringLiteral("localtime"));
    QVERIFY(QFile::link(tzTarget, localtimeLink));
    const QString timezoneFile = temp.filePath(QStringLiteral("timezone"));
    writeFile(timezoneFile, "Asia/Tokyo\n");
    QCOMPARE(SystemdBridge::readLocalTimezone(localtimeLink, timezoneFile),
             QStringLiteral("Europe/Paris"));
    QCOMPARE(SystemdBridge::readLocalTimezone(temp.filePath(QStringLiteral("no-link")),
                                              timezoneFile),
             QStringLiteral("Asia/Tokyo"));
    QCOMPARE(SystemdBridge::readLocalTimezone(temp.filePath(QStringLiteral("no-link")),
                                              temp.filePath(QStringLiteral("no-file"))),
             QString());

    const QString localePath = temp.filePath(QStringLiteral("locale.conf"));
    writeFile(localePath,
              "# locale fixture\n"
              "LANG=\"en_US.UTF-8\"\n"
              "LC_TIME='de_DE.UTF-8'\n"
              "LC_NUMERIC=C\n"
              "brokenline\n");
    const QVariantMap parsedLocale = SystemdBridge::parseLocaleConf(localePath);
    QCOMPARE(parsedLocale.value(QStringLiteral("lang")).toString(), QStringLiteral("en_US.UTF-8"));
    QCOMPARE(parsedLocale.value(QStringLiteral("localeList")).toStringList(),
             (QStringList{QStringLiteral("LANG=en_US.UTF-8"), QStringLiteral("LC_TIME=de_DE.UTF-8"),
                          QStringLiteral("LC_NUMERIC=C")}));
    const QVariantMap missingLocale =
        SystemdBridge::parseLocaleConf(temp.filePath(QStringLiteral("missing.conf")));
    QCOMPARE(missingLocale.value(QStringLiteral("lang")).toString(), QString());
    QVERIFY(missingLocale.value(QStringLiteral("localeList")).toStringList().isEmpty());

    SystemdBridge bridge;
    {
        ScopedEnvVar envZone("LERP_ZONEINFO_DIR", zoneRoot.toUtf8());
        QCOMPARE(bridge.listTimezones(),
                 (QStringList{QStringLiteral("America/Chicago"), QStringLiteral("Etc/UTC"),
                              QStringLiteral("Europe/Paris"), QStringLiteral("UTC")}));
    }
    const QStringList systemZones = bridge.listTimezones();
    if (QDir(QStringLiteral("/usr/share/zoneinfo")).exists())
        QVERIFY(!systemZones.isEmpty());

    const QVariantMap td = bridge.timedateStatus();
    QVERIFY(td.contains(QStringLiteral("available")));
    QVERIFY(td.contains(QStringLiteral("timezone")));
    QVERIFY(td.contains(QStringLiteral("ntp")));
    QVERIFY(td.contains(QStringLiteral("ntpSynchronized")));
    QVERIFY(td.contains(QStringLiteral("canNtp")));
    QCOMPARE(td.value(QStringLiteral("available")).typeId(), QMetaType::Bool);
    QCOMPARE(td.value(QStringLiteral("ntp")).typeId(), QMetaType::Bool);

    const QVariantMap host = bridge.hostnameInfo();
    QVERIFY(host.contains(QStringLiteral("available")));
    QVERIFY(host.contains(QStringLiteral("hostname")));
    QVERIFY(host.contains(QStringLiteral("staticHostname")));
    QVERIFY(host.contains(QStringLiteral("prettyHostname")));
    QVERIFY(host.contains(QStringLiteral("chassis")));
    QVERIFY(host.contains(QStringLiteral("iconName")));
    QVERIFY(!host.value(QStringLiteral("hostname")).toString().isEmpty());

    const QVariantMap loc = bridge.localeStatus();
    QVERIFY(loc.contains(QStringLiteral("available")));
    QVERIFY(loc.contains(QStringLiteral("lang")));
    QVERIFY(loc.contains(QStringLiteral("localeList")));
    QVERIFY(loc.contains(QStringLiteral("vconsoleKeymap")));
    QVERIFY(loc.contains(QStringLiteral("x11Layout")));
    QVERIFY(loc.contains(QStringLiteral("source")));
    QVERIFY(!loc.value(QStringLiteral("lang")).toString().isEmpty());
    QVERIFY(!loc.value(QStringLiteral("source")).toString().isEmpty());

    const QVariantMap sharing = bridge.sharingInfo();
    const QStringList sharingKeys = {
        QStringLiteral("systemdOk"),      QStringLiteral("hostname"),
        QStringLiteral("staticHostname"), QStringLiteral("pretty"),
        QStringLiteral("prettyHostname"), QStringLiteral("user"),
        QStringLiteral("ip"),             QStringLiteral("localIps"),
        QStringLiteral("ssh"),            QStringLiteral("rdp"),
        QStringLiteral("smb"),            QStringLiteral("mdns"),
    };
    for (const QString &key : sharingKeys)
        QVERIFY2(sharing.contains(key), qPrintable(key));
    QVERIFY(!sharing.value(QStringLiteral("hostname")).toString().isEmpty());
    for (const QString &svc : {QStringLiteral("ssh"), QStringLiteral("rdp"),
                               QStringLiteral("smb"), QStringLiteral("mdns")}) {
        QVERIFY(sharing.contains(svc + QStringLiteral("Installed")));
        QVERIFY(sharing.contains(svc + QStringLiteral("Active")));
        QVERIFY(sharing.contains(svc + QStringLiteral("Enabled")));
        QVERIFY(sharing.contains(svc + QStringLiteral("Unit")));
        QCOMPARE(sharing.value(svc).typeId(), QMetaType::QVariantMap);
    }
}

void TestSystem::accountsBridgeHelpersAndReadOnlyQueries()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString groupPath = temp.filePath(QStringLiteral("group"));
    writeFile(groupPath,
              "# group fixture\n"
              "root:x:0:\n"
              "wheel:x:10:alice, bob\n"
              "sudo:x:27:carol\n"
              "adm:x:4:dave,alice\n"
              "users:x:100:eve\n"
              "malformed\n");
    const QSet<QString> admins = AccountsBridge::readAdminUsersFromGroupFile(groupPath);
    QCOMPARE(admins, (QSet<QString>{QStringLiteral("alice"), QStringLiteral("bob"),
                                    QStringLiteral("carol"), QStringLiteral("dave")}));
    QVERIFY(AccountsBridge::readAdminUsersFromGroupFile(
                temp.filePath(QStringLiteral("missing-group")))
                .isEmpty());

    const QString bobHome = temp.filePath(QStringLiteral("home/bob"));
    const QString iconsDir = temp.filePath(QStringLiteral("icons"));
    QVERIFY(QDir().mkpath(bobHome));
    QVERIFY(QDir().mkpath(iconsDir));
    writeFile(bobHome + QStringLiteral("/.face"), "png");
    writeFile(iconsDir + QStringLiteral("/alice"), "png");

    const QString passwdPath = temp.filePath(QStringLiteral("passwd"));
    writeFile(passwdPath,
              QByteArray("root:x:0:0:root:/root:/bin/bash\n"
                         "daemon:x:1:1:daemon:/usr/sbin:/usr/sbin/nologin\n"
                         "nobody:x:65534:65534:nobody:/:/usr/bin/nologin\n"
                         "nologinuser:x:1005:1005:No Login:/home/user:/usr/bin/nologin\n"
                         "falseuser:x:1006:1006:False Shell:/home/username:/bin/false\n"
                         "charlie:x:1002:1002:Charlie User,Room 1:/home/example:/bin/zsh\n"
                         "bob:x:1001:1001:Bob Admin:")
                  + bobHome.toUtf8()
                  + QByteArray(":/bin/bash\n"
                               "alice:x:1000:1000:Alice Dev:/home/you:/bin/bash\n"));

    const QVariantList parsedUsers = AccountsBridge::parsePasswdUsers(
        passwdPath, {QStringLiteral("bob")}, 1002, QStringLiteral("charlie"), iconsDir);
    QCOMPARE(parsedUsers.size(), 3);
    const QVariantMap first = parsedUsers.at(0).toMap();
    const QVariantMap second = parsedUsers.at(1).toMap();
    const QVariantMap third = parsedUsers.at(2).toMap();
    QCOMPARE(first.value(QStringLiteral("user")).toString(), QStringLiteral("charlie"));
    QCOMPARE(first.value(QStringLiteral("isSelf")).toBool(), true);
    QCOMPARE(first.value(QStringLiteral("isAdmin")).toBool(), false);
    QCOMPARE(first.value(QStringLiteral("accountType")).toInt(), 0);
    QCOMPARE(first.value(QStringLiteral("fullName")).toString(), QStringLiteral("Charlie User"));
    QCOMPARE(second.value(QStringLiteral("user")).toString(), QStringLiteral("alice"));
    QCOMPARE(second.value(QStringLiteral("isSelf")).toBool(), false);
    QCOMPARE(second.value(QStringLiteral("icon")).toString(),
             iconsDir + QStringLiteral("/alice"));
    QCOMPARE(third.value(QStringLiteral("user")).toString(), QStringLiteral("bob"));
    QCOMPARE(third.value(QStringLiteral("isAdmin")).toBool(), true);
    QCOMPARE(third.value(QStringLiteral("accountType")).toInt(), 1);
    QCOMPARE(third.value(QStringLiteral("icon")).toString(),
             bobHome + QStringLiteral("/.face"));

    const QString emptyEtc = temp.filePath(QStringLiteral("etc-empty"));
    QVERIFY(QDir().mkpath(emptyEtc));
    const QVariantMap noAuto = AccountsBridge::detectAutoLogin(emptyEtc);
    QCOMPARE(noAuto.value(QStringLiteral("autoLoginUser")).toString(), QString());
    QCOMPARE(noAuto.value(QStringLiteral("autoLoginSrc")).toString(), QString());

    const QString gdmEtc = temp.filePath(QStringLiteral("etc-gdm"));
    QVERIFY(QDir().mkpath(gdmEtc + QStringLiteral("/gdm")));
    writeFile(gdmEtc + QStringLiteral("/gdm/custom.conf"),
              "[daemon]\nAutomaticLoginEnable=false\nAutomaticLogin=alice\n");
    QCOMPARE(AccountsBridge::detectAutoLogin(gdmEtc)
                 .value(QStringLiteral("autoLoginUser"))
                 .toString(),
             QString());
    writeFile(gdmEtc + QStringLiteral("/gdm/custom.conf"),
              "[daemon]\nAutomaticLoginEnable=true\nAutomaticLogin=alice # comment\n");
    const QVariantMap gdmAuto = AccountsBridge::detectAutoLogin(gdmEtc);
    QCOMPARE(gdmAuto.value(QStringLiteral("autoLoginUser")).toString(), QStringLiteral("alice"));
    QCOMPARE(gdmAuto.value(QStringLiteral("autoLoginSrc")).toString(), QStringLiteral("GDM"));

    const QString sddmEtc = temp.filePath(QStringLiteral("etc-sddm"));
    QVERIFY(QDir().mkpath(sddmEtc + QStringLiteral("/sddm.conf.d")));
    writeFile(sddmEtc + QStringLiteral("/sddm.conf.d/10-autologin.conf"),
              "[Autologin]\nUser=bob\n");
    const QVariantMap sddmAuto = AccountsBridge::detectAutoLogin(sddmEtc);
    QCOMPARE(sddmAuto.value(QStringLiteral("autoLoginUser")).toString(), QStringLiteral("bob"));
    QCOMPARE(sddmAuto.value(QStringLiteral("autoLoginSrc")).toString(), QStringLiteral("SDDM"));

    const QString lightdmEtc = temp.filePath(QStringLiteral("etc-lightdm"));
    QVERIFY(QDir().mkpath(lightdmEtc + QStringLiteral("/lightdm")));
    writeFile(lightdmEtc + QStringLiteral("/lightdm/lightdm.conf"),
              "autologin-user=carol\n");
    const QVariantMap lightdmAuto = AccountsBridge::detectAutoLogin(lightdmEtc);
    QCOMPARE(lightdmAuto.value(QStringLiteral("autoLoginUser")).toString(),
             QStringLiteral("carol"));
    QCOMPARE(lightdmAuto.value(QStringLiteral("autoLoginSrc")).toString(),
             QStringLiteral("LightDM"));

    const QString greetdEtc = temp.filePath(QStringLiteral("etc-greetd"));
    QVERIFY(QDir().mkpath(greetdEtc + QStringLiteral("/greetd")));
    writeFile(greetdEtc + QStringLiteral("/greetd/config.toml"),
              "[initial_session]\nuser = \"dave\"\n");
    const QVariantMap greetdAuto = AccountsBridge::detectAutoLogin(greetdEtc);
    QCOMPARE(greetdAuto.value(QStringLiteral("autoLoginUser")).toString(), QStringLiteral("dave"));
    QCOMPARE(greetdAuto.value(QStringLiteral("autoLoginSrc")).toString(), QStringLiteral("greetd"));

    AccountsBridge bridge;
    const QVariantMap info = bridge.usersInfo();
    QVERIFY(info.contains(QStringLiteral("accountsServiceAvailable")));
    QVERIFY(info.contains(QStringLiteral("self")));
    QVERIFY(info.contains(QStringLiteral("selfUid")));
    QVERIFY(info.contains(QStringLiteral("selfEuid")));
    QVERIFY(info.contains(QStringLiteral("autoLoginUser")));
    QVERIFY(info.contains(QStringLiteral("autoLoginSrc")));
    QVERIFY(info.contains(QStringLiteral("users")));
    QVERIFY(!info.value(QStringLiteral("self")).toString().isEmpty());
    const qint64 selfUid = static_cast<qint64>(::getuid());
    QCOMPARE(info.value(QStringLiteral("selfUid")).toLongLong(), selfUid);
    const QVariantList users = info.value(QStringLiteral("users")).toList();
    if (selfUid >= 1000 && selfUid < 65534) {
        bool foundSelf = false;
        for (const QVariant &entry : users) {
            const QVariantMap u = entry.toMap();
            if (u.value(QStringLiteral("isSelf")).toBool()) {
                foundSelf = true;
                QCOMPARE(u.value(QStringLiteral("user")).toString(),
                         info.value(QStringLiteral("self")).toString());
                break;
            }
        }
        QVERIFY(foundSelf);
    }
}

void TestSystem::networkBridgeHelpersAndReadOnlyQueries()
{
    QCOMPARE(NetworkBridge::prefixToMask(0), QStringLiteral("0.0.0.0"));
    QCOMPARE(NetworkBridge::prefixToMask(8), QStringLiteral("255.0.0.0"));
    QCOMPARE(NetworkBridge::prefixToMask(16), QStringLiteral("255.255.0.0"));
    QCOMPARE(NetworkBridge::prefixToMask(24), QStringLiteral("255.255.255.0"));
    QCOMPARE(NetworkBridge::prefixToMask(32), QStringLiteral("255.255.255.255"));
    QCOMPARE(NetworkBridge::prefixToMask(-1), QString());
    QCOMPARE(NetworkBridge::prefixToMask(33), QString());

    QCOMPARE(NetworkBridge::maskToPrefix(QStringLiteral("0.0.0.0")), 0);
    QCOMPARE(NetworkBridge::maskToPrefix(QStringLiteral("255.0.0.0")), 8);
    QCOMPARE(NetworkBridge::maskToPrefix(QStringLiteral("255.255.0.0")), 16);
    QCOMPARE(NetworkBridge::maskToPrefix(QStringLiteral("255.255.252.0")), 22);
    QCOMPARE(NetworkBridge::maskToPrefix(QStringLiteral("255.255.255.0")), 24);
    QCOMPARE(NetworkBridge::maskToPrefix(QStringLiteral("255.255.255.255")), 32);
    QCOMPARE(NetworkBridge::maskToPrefix(QStringLiteral("255.0.255.0")), 24);
    QCOMPARE(NetworkBridge::maskToPrefix(QStringLiteral("invalid")), 24);
    QCOMPARE(NetworkBridge::maskToPrefix(QStringLiteral("::1")), 24);

    QCOMPARE(NetworkBridge::securityLabel(QString()), QStringLiteral("Open"));
    QCOMPARE(NetworkBridge::securityLabel(QStringLiteral("sae")),
             QStringLiteral("WPA3 Personal"));
    QCOMPARE(NetworkBridge::securityLabel(QStringLiteral("wpa-psk")),
             QStringLiteral("WPA2 Personal"));
    QCOMPARE(NetworkBridge::securityLabel(QStringLiteral("wpa-eap")),
             QStringLiteral("WPA Enterprise"));
    QCOMPARE(NetworkBridge::securityLabel(QStringLiteral("wpa-eap-suite-b-192")),
             QStringLiteral("WPA Enterprise"));
    QCOMPARE(NetworkBridge::securityLabel(QStringLiteral("none")), QStringLiteral("WEP"));
    QCOMPARE(NetworkBridge::securityLabel(QStringLiteral("owe")),
             QStringLiteral("Enhanced Open (OWE)"));

    bool ok = false;
    const quint32 ipNet = NetworkBridge::ipv4ToNetworkOrder(QStringLiteral("192.168.1.42"), &ok);
    QVERIFY(ok);
    QCOMPARE(NetworkBridge::ipv4FromNetworkOrder(ipNet), QStringLiteral("192.168.1.42"));
    const quint32 ipNet2 = NetworkBridge::ipv4ToNetworkOrder(QStringLiteral("10.20.30.40"), &ok);
    QVERIFY(ok);
    QCOMPARE(NetworkBridge::ipv4FromNetworkOrder(ipNet2), QStringLiteral("10.20.30.40"));
    QCOMPARE(NetworkBridge::ipv4FromNetworkOrder(0u), QString());
    QCOMPARE(NetworkBridge::ipv4ToNetworkOrder(QStringLiteral("not-an-ip"), &ok), 0u);
    QVERIFY(!ok);
    QCOMPARE(NetworkBridge::ipv4ToNetworkOrder(QStringLiteral("::1"), &ok), 0u);
    QVERIFY(!ok);

    NetworkBridge bridge;
    const QVariantMap wifi = bridge.wifiState();
    const QStringList wifiKeys = {
        QStringLiteral("available"),        QStringLiteral("enabled"),
        QStringLiteral("hardwareEnabled"),  QStringLiteral("device"),
        QStringLiteral("devicePath"),       QStringLiteral("mac"),
        QStringLiteral("permMac"),          QStringLiteral("autoconnect"),
        QStringLiteral("active"),           QStringLiteral("ssid"),
        QStringLiteral("activeConnection"), QStringLiteral("activeUuid"),
        QStringLiteral("state"),            QStringLiteral("bitrate"),
        QStringLiteral("signal"),
    };
    for (const QString &key : wifiKeys)
        QVERIFY2(wifi.contains(key), qPrintable(key));
    QCOMPARE(wifi.value(QStringLiteral("available")).typeId(), QMetaType::Bool);
    QCOMPARE(wifi.value(QStringLiteral("enabled")).typeId(), QMetaType::Bool);

    const QVariantList services = bridge.services();
    for (const QVariant &entry : services) {
        const QVariantMap m = entry.toMap();
        QVERIFY(m.contains(QStringLiteral("name")));
        QVERIFY(m.contains(QStringLiteral("con")));
        QVERIFY(m.contains(QStringLiteral("uuid")));
        QVERIFY(m.contains(QStringLiteral("type")));
        QVERIFY(m.contains(QStringLiteral("state")));
        QVERIFY(m.contains(QStringLiteral("active")));
        QVERIFY(m.contains(QStringLiteral("autoconnect")));
        QVERIFY(m.contains(QStringLiteral("virtual")));
    }

    const QVariantList vpns = bridge.vpnList();
    for (const QVariant &entry : vpns) {
        const QVariantMap m = entry.toMap();
        QVERIFY(m.contains(QStringLiteral("name")));
        QVERIFY(m.contains(QStringLiteral("uuid")));
        QVERIFY(m.contains(QStringLiteral("type")));
        QVERIFY(m.contains(QStringLiteral("serviceType")));
        QVERIFY(m.contains(QStringLiteral("active")));
        QVERIFY(m.contains(QStringLiteral("autoconnect")));
    }

    const QVariantMap bt = bridge.btInfo(QStringLiteral("00:00:00:00:00:00"));
    QVERIFY(bt.contains(QStringLiteral("available")));
    QVERIFY(bt.contains(QStringLiteral("found")));
    QCOMPARE(bt.value(QStringLiteral("available")).typeId(), QMetaType::Bool);
    QCOMPARE(bt.value(QStringLiteral("found")).toBool(), false);
}

void TestSystem::securityValidatorsAndRejectionGuards()
{
    // GSettingsBridge write allowlist
    QVERIFY(!GSettingsBridge::isAllowedWriteKey(QStringLiteral("org.gnome.desktop.lockdown"),
                                                QStringLiteral("disable-command-line")));
    QVERIFY(!GSettingsBridge::isAllowedWriteKey(QStringLiteral("org.gnome.desktop.screensaver"),
                                                QStringLiteral("lock-enabled")));
    QVERIFY(!GSettingsBridge::isAllowedWriteKey(QStringLiteral("org.example.arbitrary"),
                                                QStringLiteral("any-key")));
    QVERIFY(!GSettingsBridge::isAllowedWriteKey(QStringLiteral("org.gnome.desktop.interface"),
                                                QStringLiteral("clock-format")));
    QVERIFY(!GSettingsBridge::isAllowedWriteKey(QString(), QStringLiteral("mode")));
    QVERIFY(!GSettingsBridge::isAllowedWriteKey(QStringLiteral("org.gnome.system.proxy"), QString()));

    QVERIFY(GSettingsBridge::isAllowedWriteKey(QStringLiteral("org.gnome.desktop.interface"),
                                               QStringLiteral("color-scheme")));
    QVERIFY(GSettingsBridge::isAllowedWriteKey(QStringLiteral("org.gnome.desktop.interface"),
                                               QStringLiteral("gtk-theme")));
    QVERIFY(GSettingsBridge::isAllowedWriteKey(QStringLiteral("org.gnome.desktop.interface"),
                                               QStringLiteral("icon-theme")));
    QVERIFY(GSettingsBridge::isAllowedWriteKey(QStringLiteral("org.gnome.desktop.interface"),
                                               QStringLiteral("font-name")));
    QVERIFY(GSettingsBridge::isAllowedWriteKey(QStringLiteral("org.gnome.desktop.interface"),
                                               QStringLiteral("overlay-scrolling")));
    QVERIFY(GSettingsBridge::isAllowedWriteKey(QStringLiteral("org.gnome.desktop.a11y.interface"),
                                               QStringLiteral("reduced-motion")));
    QVERIFY(GSettingsBridge::isAllowedWriteKey(QStringLiteral("org.gnome.system.proxy"),
                                               QStringLiteral("mode")));

    GSettingsBridge gs;
    QCOMPARE(gs.set(QStringLiteral("org.gnome.desktop.lockdown"),
                    QStringLiteral("disable-command-line"), true),
             false);

    // SystemInfo PulseAudio sink name validation
    QVERIFY(SystemInfo::isValidPulseSinkName(
        QStringLiteral("alsa_output.pci-0000_00_1f.3.analog-stereo")));
    QVERIFY(!SystemInfo::isValidPulseSinkName(QStringLiteral("foo bar")));
    QVERIFY(!SystemInfo::isValidPulseSinkName(QStringLiteral("foo\"bar")));
    QVERIFY(!SystemInfo::isValidPulseSinkName(QStringLiteral("foo\\bar")));
    QVERIFY(!SystemInfo::isValidPulseSinkName(QStringLiteral("foo\nbar")));
    QVERIFY(!SystemInfo::isValidPulseSinkName(QString()));

    // SystemdBridge validators
    QVERIFY(!SystemdBridge::isValidUnitName(QStringLiteral("/tmp/evil.service")));
    QVERIFY(!SystemdBridge::isValidUnitName(QStringLiteral("../sshd.service")));
    QVERIFY(SystemdBridge::isValidUnitName(QStringLiteral("sshd.service")));
    QVERIFY(SystemdBridge::isValidUnitName(QStringLiteral("pacman-sync.timer")));

    QVERIFY(!SystemdBridge::isAllowedManagedUnit(QStringLiteral("/tmp/evil.service")));
    QVERIFY(!SystemdBridge::isAllowedManagedUnit(QStringLiteral("../sshd.service")));
    QVERIFY(!SystemdBridge::isAllowedManagedUnit(QStringLiteral("systemd-journald.service")));
    QVERIFY(!SystemdBridge::isAllowedManagedUnit(QStringLiteral("dbus.service")));
    QVERIFY(!SystemdBridge::isAllowedManagedUnit(QStringLiteral("polkit.service")));
    QVERIFY(SystemdBridge::isAllowedManagedUnit(QStringLiteral("sshd.service")));
    QVERIFY(SystemdBridge::isAllowedManagedUnit(QStringLiteral("pacman-sync.timer")));

    QVERIFY(SystemdBridge::isValidStaticHostname(QStringLiteral("desktop")));
    QVERIFY(SystemdBridge::isValidStaticHostname(QStringLiteral("my-host-1")));
    QVERIFY(!SystemdBridge::isValidStaticHostname(QStringLiteral("-bad")));
    QVERIFY(!SystemdBridge::isValidStaticHostname(QStringLiteral("bad-")));
    QVERIFY(!SystemdBridge::isValidStaticHostname(QStringLiteral("bad host")));
    QVERIFY(!SystemdBridge::isValidStaticHostname(QString(64, QLatin1Char('a'))));
    QVERIFY(!SystemdBridge::isValidStaticHostname(QString()));

    QVERIFY(SystemdBridge::isValidPrettyHostname(QStringLiteral("My Desktop")));
    QVERIFY(!SystemdBridge::isValidPrettyHostname(QStringLiteral("bad\nhost")));
    QVERIFY(!SystemdBridge::isValidPrettyHostname(QStringLiteral("bad\x07host")));
    QVERIFY(!SystemdBridge::isValidPrettyHostname(QString(65, QLatin1Char('a'))));

    QVERIFY(SystemdBridge::isValidLocale(QStringLiteral("en_US.UTF-8")));
    QVERIFY(SystemdBridge::isValidLocale(QStringLiteral("fr_FR.UTF-8@euro")));
    QVERIFY(!SystemdBridge::isValidLocale(QStringLiteral("en_US\nLC_ALL=C")));
    QVERIFY(!SystemdBridge::isValidLocale(QStringLiteral("en US")));
    QVERIFY(!SystemdBridge::isValidLocale(QString()));

    QVERIFY(!SystemdBridge::isValidTimezoneName(QStringLiteral("../etc/passwd")));
    QVERIFY(!SystemdBridge::isValidTimezoneName(QStringLiteral("/UTC")));
    QVERIFY(!SystemdBridge::isValidTimezoneName(QStringLiteral("Africa/Algiers\n")));
    QVERIFY(!SystemdBridge::isValidTimezoneName(QString()));
    QVERIFY(SystemdBridge::isValidTimezoneName(QStringLiteral("UTC")));
    QVERIFY(SystemdBridge::isValidTimezoneName(QStringLiteral("Etc/UTC")));
    QVERIFY(SystemdBridge::isValidTimezoneName(QStringLiteral("Africa/Algiers")));
    QVERIFY(SystemdBridge::isValidTimezoneName(QStringLiteral("America/Argentina/Buenos_Aires")));

    // AccountsBridge validators
    QVERIFY(AccountsBridge::isValidUsername(QStringLiteral("alice")));
    QVERIFY(AccountsBridge::isValidUsername(QStringLiteral("dev_1")));
    QVERIFY(!AccountsBridge::isValidUsername(QStringLiteral("root")));
    QVERIFY(!AccountsBridge::isValidUsername(QStringLiteral("nobody")));
    QVERIFY(!AccountsBridge::isValidUsername(QStringLiteral("systemd-journal")));
    QVERIFY(!AccountsBridge::isValidUsername(QStringLiteral("Alice")));
    QVERIFY(!AccountsBridge::isValidUsername(QStringLiteral("1bad")));
    QVERIFY(!AccountsBridge::isValidUsername(QString(33, QLatin1Char('a'))));
    QVERIFY(!AccountsBridge::isValidUsername(QString()));

    QVERIFY(AccountsBridge::isValidFullName(QStringLiteral("Jane Doe")));
    QVERIFY(!AccountsBridge::isValidFullName(QStringLiteral("a:b")));
    QVERIFY(!AccountsBridge::isValidFullName(QStringLiteral("a,b")));
    QVERIFY(!AccountsBridge::isValidFullName(QStringLiteral("a=b")));
    QVERIFY(!AccountsBridge::isValidFullName(QStringLiteral("a\nb")));

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QString canonical;
    QString iconErr;

    QVERIFY(!AccountsBridge::validateIconPath(QStringLiteral("/etc/passwd"), &canonical, &iconErr));
    QVERIFY(!iconErr.isEmpty());

    if (QFileInfo::exists(QStringLiteral("/etc/hostname"))) {
        const QString hostLink = temp.filePath(QStringLiteral("host-link.png"));
        QVERIFY(QFile::link(QStringLiteral("/etc/hostname"), hostLink));
        QVERIFY(!AccountsBridge::validateIconPath(hostLink, &canonical, &iconErr));
        QVERIFY(!iconErr.isEmpty());
    }

    const QString textFile = temp.filePath(QStringLiteral("not-image.txt"));
    writeFile(textFile, "plain text content\n");
    QVERIFY(!AccountsBridge::validateIconPath(textFile, &canonical, &iconErr));
    QVERIFY(!iconErr.isEmpty());

    const QString emptyFile = temp.filePath(QStringLiteral("empty.png"));
    writeFile(emptyFile, QByteArray());
    QVERIFY(!AccountsBridge::validateIconPath(emptyFile, &canonical, &iconErr));
    QVERIFY(!iconErr.isEmpty());

    const QString faceIcon = temp.filePath(QStringLiteral(".face.icon"));
    writeFile(faceIcon, QByteArray("\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR", 16));
    QVERIFY(AccountsBridge::validateIconPath(faceIcon, &canonical, &iconErr));
    QCOMPARE(canonical, QFileInfo(faceIcon).canonicalFilePath());
    QVERIFY(iconErr.isEmpty());

    // AccountsBridge write-guard rejections must emit synchronously without D-Bus calls
    AccountsBridge accounts;
    QSignalSpy accountsOpSpy(&accounts, &AccountsBridge::operationFinished);

    accounts.deleteUser(0, false);
    QCOMPARE(accountsOpSpy.count(), 1);
    QCOMPARE(accountsOpSpy.at(0).at(0).toString(), QStringLiteral("deleteUser"));
    QCOMPARE(accountsOpSpy.at(0).at(1).toBool(), false);
    QVERIFY(!accountsOpSpy.at(0).at(2).toString().isEmpty());

    accountsOpSpy.clear();
    accounts.deleteUser(500, false);
    QCOMPARE(accountsOpSpy.count(), 1);
    QCOMPARE(accountsOpSpy.at(0).at(0).toString(), QStringLiteral("deleteUser"));
    QCOMPARE(accountsOpSpy.at(0).at(1).toBool(), false);
    QVERIFY(!accountsOpSpy.at(0).at(2).toString().isEmpty());

    accountsOpSpy.clear();
    accounts.deleteUser(static_cast<qint64>(::getuid()), false);
    QCOMPARE(accountsOpSpy.count(), 1);
    QCOMPARE(accountsOpSpy.at(0).at(0).toString(), QStringLiteral("deleteUser"));
    QCOMPARE(accountsOpSpy.at(0).at(1).toBool(), false);
    QVERIFY(!accountsOpSpy.at(0).at(2).toString().isEmpty());

    accountsOpSpy.clear();
    accounts.createUser(QStringLiteral("root"), QStringLiteral("Root"), true);
    QCOMPARE(accountsOpSpy.count(), 1);
    QCOMPARE(accountsOpSpy.at(0).at(0).toString(), QStringLiteral("createUser"));
    QCOMPARE(accountsOpSpy.at(0).at(1).toBool(), false);
    QVERIFY(!accountsOpSpy.at(0).at(2).toString().isEmpty());

    accountsOpSpy.clear();
    accounts.setIconFile(static_cast<qint64>(::getuid()), QStringLiteral("/etc/passwd"));
    QCOMPARE(accountsOpSpy.count(), 1);
    QCOMPARE(accountsOpSpy.at(0).at(0).toString(), QStringLiteral("setIconFile"));
    QCOMPARE(accountsOpSpy.at(0).at(1).toBool(), false);
    QVERIFY(!accountsOpSpy.at(0).at(2).toString().isEmpty());

    // NetworkBridge validators
    QVERIFY(NetworkBridge::isValidMac(QStringLiteral("AA:BB:CC:DD:EE:FF")));
    QVERIFY(!NetworkBridge::isValidMac(QStringLiteral("AA:BB")));
    QVERIFY(!NetworkBridge::isValidMac(QStringLiteral("ZZ:00:00:00:00:00")));

    QVERIFY(NetworkBridge::isValidIfname(QStringLiteral("eth0")));
    QVERIFY(NetworkBridge::isValidIfname(QStringLiteral("wlan0.10")));
    QVERIFY(!NetworkBridge::isValidIfname(QStringLiteral("../eth0")));
    QVERIFY(!NetworkBridge::isValidIfname(QStringLiteral("a/b")));
    QVERIFY(!NetworkBridge::isValidIfname(QString(16, QLatin1Char('a'))));

    QVERIFY(NetworkBridge::isValidPacUrl(QStringLiteral("https://proxy.example.com/wpad.dat")));
    QVERIFY(!NetworkBridge::isValidPacUrl(QStringLiteral("javascript:alert(1)")));
    QVERIFY(!NetworkBridge::isValidPacUrl(QStringLiteral("file:///etc/passwd")));
    QVERIFY(!NetworkBridge::isValidPacUrl(QStringLiteral("http://a\nb")));
}

void TestSystem::mockDBusWritePathsAndPolkitAuth()
{
    if (!QDBusConnection::sessionBus().isConnected())
        QSKIP("session D-Bus is unavailable");

    qDBusRegisterMetaType<QMap<QString, QVariantMap>>();
    qDBusRegisterMetaType<QList<QDBusObjectPath>>();
    qDBusRegisterMetaType<QList<quint32>>();

    const QString pidPrefix =
        QStringLiteral("org.lerp.test.p%1").arg(QCoreApplication::applicationPid());
    const QString timedateSvc = pidPrefix + QStringLiteral(".timedate1");
    const QString hostnameSvc = pidPrefix + QStringLiteral(".hostname1");
    const QString localeSvc = pidPrefix + QStringLiteral(".locale1");
    const QString systemdSvc = pidPrefix + QStringLiteral(".systemd1");
    const QString accountsSvc = pidPrefix + QStringLiteral(".accounts");
    const QString nmSvc = pidPrefix + QStringLiteral(".nm");

    const qint64 testUid = (static_cast<qint64>(::getuid()) == 2001) ? 2002 : 2001;
    const QString userObjPath = QStringLiteral("/org/freedesktop/Accounts/User%1").arg(testUid);
    const QString nmConPath = QStringLiteral("/org/freedesktop/NetworkManager/Settings/1");

    bool dnsOk = false;
    const quint32 initialDns = NetworkBridge::ipv4ToNetworkOrder(QStringLiteral("1.1.1.1"), &dnsOk);
    QVERIFY(dnsOk);
    const QMap<QString, QVariantMap> initialNmSettings = {
        {QStringLiteral("connection"),
         QVariantMap{
             {QStringLiteral("id"), QStringLiteral("TestWifi")},
             {QStringLiteral("uuid"), QStringLiteral("11111111-2222-3333-4444-555555555555")},
             {QStringLiteral("type"), QStringLiteral("802-11-wireless")},
             {QStringLiteral("autoconnect"), true},
             {QStringLiteral("metered"), static_cast<qint32>(0)},
         }},
        {QStringLiteral("802-11-wireless"),
         QVariantMap{
             {QStringLiteral("ssid"), QByteArrayLiteral("TestWifi")},
         }},
        {QStringLiteral("ipv4"),
         QVariantMap{
             {QStringLiteral("method"), QStringLiteral("auto")},
             {QStringLiteral("dns"), QVariant::fromValue(QList<quint32>{initialDns})},
             {QStringLiteral("dns-search"), QStringList{QStringLiteral("example.com")}},
             {QStringLiteral("ignore-auto-dns"), true},
         }},
        {QStringLiteral("ipv6"),
         QVariantMap{
             {QStringLiteral("method"), QStringLiteral("auto")},
         }},
    };

    // Host mocks on a dedicated session-bus connection in a worker thread so every call
    // crosses the real dbus-daemon wire (preserving Polkit interactive-auth header flags
    // and allowing synchronous queries without same-thread deadlock).
    struct MockServerThread : QThread
    {
        QString connName;
        QString timedateSvc;
        QString hostnameSvc;
        QString localeSvc;
        QString systemdSvc;
        QString accountsSvc;
        QString nmSvc;
        QString userObjPath;
        QString nmConPath;
        QMap<QString, QVariantMap> initialNmSettings;

        QMutex readyMutex;
        QWaitCondition readyCond;
        bool initialized = false;
        bool ready = false;

        MockTimedate1 *timedate = nullptr;
        MockHostname1 *hostname = nullptr;
        MockLocale1 *locale = nullptr;
        MockSystemd1 *systemd = nullptr;
        MockAccounts *accounts = nullptr;
        MockAccountsUser *accountsUser = nullptr;
        MockNmSettings *nmSettings = nullptr;
        MockNmConnection *nmCon = nullptr;

        void run() override
        {
            QDBusConnection bus =
                QDBusConnection::connectToBus(QDBusConnection::SessionBus, connName);
            MockTimedate1 mockTimedate;
            MockHostname1 mockHostname;
            MockLocale1 mockLocale;
            MockSystemd1 mockSystemd;
            mockSystemd.busConnectionName = connName;
            MockAccounts mockAccounts;
            mockAccounts.userObjectPath = userObjPath;
            MockAccountsUser mockAccountsUser;
            MockNmSettings mockNmSettings;
            mockNmSettings.connections = {QDBusObjectPath(nmConPath)};
            MockNmConnection mockNmCon;
            mockNmCon.initialSettings = initialNmSettings;

            timedate = &mockTimedate;
            hostname = &mockHostname;
            locale = &mockLocale;
            systemd = &mockSystemd;
            accounts = &mockAccounts;
            accountsUser = &mockAccountsUser;
            nmSettings = &mockNmSettings;
            nmCon = &mockNmCon;

            QStringList regObjects;
            QStringList regServices;
            auto cleanup = qScopeGuard([&]() {
                if (bus.isConnected()) {
                    for (const QString &svc : regServices)
                        bus.unregisterService(svc);
                    for (const QString &path : regObjects)
                        bus.unregisterObject(path);
                }
                timedate = nullptr;
                hostname = nullptr;
                locale = nullptr;
                systemd = nullptr;
                accounts = nullptr;
                accountsUser = nullptr;
                nmSettings = nullptr;
                nmCon = nullptr;
                bus = QDBusConnection(QString());
                QDBusConnection::disconnectFromBus(connName);
            });

            auto regObj = [&](const QString &path, QObject *obj) -> bool {
                if (!bus.registerObject(path, obj, QDBusConnection::ExportAllSlots))
                    return false;
                regObjects.append(path);
                return true;
            };
            auto regSvc = [&](const QString &svc) -> bool {
                if (!bus.registerService(svc))
                    return false;
                regServices.append(svc);
                return true;
            };

            const bool ok = bus.isConnected()
                && regObj(QStringLiteral("/org/freedesktop/timedate1"), &mockTimedate)
                && regObj(QStringLiteral("/org/freedesktop/hostname1"), &mockHostname)
                && regObj(QStringLiteral("/org/freedesktop/locale1"), &mockLocale)
                && regObj(QStringLiteral("/org/freedesktop/systemd1"), &mockSystemd)
                && regObj(QStringLiteral("/org/freedesktop/Accounts"), &mockAccounts)
                && regObj(userObjPath, &mockAccountsUser)
                && regObj(QStringLiteral("/org/freedesktop/NetworkManager/Settings"), &mockNmSettings)
                && regObj(nmConPath, &mockNmCon)
                && regSvc(timedateSvc)
                && regSvc(hostnameSvc)
                && regSvc(localeSvc)
                && regSvc(systemdSvc)
                && regSvc(accountsSvc)
                && regSvc(nmSvc);

            {
                QMutexLocker lock(&readyMutex);
                ready = ok;
                initialized = true;
                readyCond.wakeAll();
            }

            if (ok)
                exec();
        }
    };

    MockServerThread server;
    server.connName =
        QStringLiteral("lerp-mock-dbus-p%1").arg(QCoreApplication::applicationPid());
    server.timedateSvc = timedateSvc;
    server.hostnameSvc = hostnameSvc;
    server.localeSvc = localeSvc;
    server.systemdSvc = systemdSvc;
    server.accountsSvc = accountsSvc;
    server.nmSvc = nmSvc;
    server.userObjPath = userObjPath;
    server.nmConPath = nmConPath;
    server.initialNmSettings = initialNmSettings;

    server.start();
    auto stopServer = qScopeGuard([&]() {
        server.quit();
        server.wait(3000);
    });

    {
        QMutexLocker lock(&server.readyMutex);
        while (!server.initialized)
            server.readyCond.wait(&server.readyMutex, 3000);
    }
    QVERIFY(server.ready);

    auto readOnServer = [&](auto fn) {
        QMetaObject::invokeMethod(server.timedate, std::move(fn), Qt::BlockingQueuedConnection);
    };

    ScopedEnvVar envSystemdBus("LERP_SYSTEMD_BUS", "session");
    ScopedEnvVar envTimedate("LERP_TIMEDATE_SERVICE", timedateSvc.toUtf8());
    ScopedEnvVar envHostname("LERP_HOSTNAME_SERVICE", hostnameSvc.toUtf8());
    ScopedEnvVar envLocale("LERP_LOCALE_SERVICE", localeSvc.toUtf8());
    ScopedEnvVar envSystemd("LERP_SYSTEMD_SERVICE", systemdSvc.toUtf8());
    ScopedEnvVar envZoneinfo("LERP_ZONEINFO_DIR", QByteArray());
    ScopedEnvVar envAccountsBus("LERP_ACCOUNTS_BUS", "session");
    ScopedEnvVar envAccounts("LERP_ACCOUNTS_SERVICE", accountsSvc.toUtf8());
    ScopedEnvVar envNetworkBus("LERP_NETWORK_BUS", "session");
    ScopedEnvVar envNm("LERP_NM_SERVICE", nmSvc.toUtf8());

    // 1. SystemdBridge: timedate1, hostname1, locale1, systemd1
    {
        SystemdBridge sysBridge;
        QSignalSpy opSpy(&sysBridge, &SystemdBridge::operationFinished);

        QStringList expectedZones;
        readOnServer([&]() { expectedZones = server.timedate->timezones; });
        QCOMPARE(sysBridge.listTimezones(), expectedZones);
        int listCalls = 0;
        readOnServer([&]() { listCalls = server.timedate->listCalls; });
        QCOMPARE(listCalls, 1);

        sysBridge.setTimezone(QStringLiteral("Etc/UTC"));
        QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
        QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setTimezone"));
        QCOMPARE(opSpy.at(0).at(1).toBool(), true);
        QCOMPARE(opSpy.at(0).at(2).toString(), QString());
        int tzCalls = 0;
        QString lastTz;
        bool lastTzInteractive = false;
        bool lastTzPolkit = false;
        readOnServer([&]() {
            tzCalls = server.timedate->setTimezoneCalls;
            lastTz = server.timedate->lastTimezone;
            lastTzInteractive = server.timedate->lastTimezoneInteractive;
            lastTzPolkit = server.timedate->lastTimezonePolkit;
        });
        QCOMPARE(tzCalls, 1);
        QCOMPARE(lastTz, QStringLiteral("Etc/UTC"));
        QCOMPARE(lastTzInteractive, true);
        QCOMPARE(lastTzPolkit, true);

        opSpy.clear();
        sysBridge.setNtp(true);
        QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
        QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setNtp"));
        QCOMPARE(opSpy.at(0).at(1).toBool(), true);
        QCOMPARE(opSpy.at(0).at(2).toString(), QString());
        int ntpCalls = 0;
        bool lastNtp = false;
        bool lastNtpInteractive = false;
        bool lastNtpPolkit = false;
        readOnServer([&]() {
            ntpCalls = server.timedate->setNtpCalls;
            lastNtp = server.timedate->lastNtp;
            lastNtpInteractive = server.timedate->lastNtpInteractive;
            lastNtpPolkit = server.timedate->lastNtpPolkit;
        });
        QCOMPARE(ntpCalls, 1);
        QCOMPARE(lastNtp, true);
        QCOMPARE(lastNtpInteractive, true);
        QCOMPARE(lastNtpPolkit, true);

        opSpy.clear();
        sysBridge.setHostname(QStringLiteral("lerp-box"), QStringLiteral("Lerp Workstation"));
        QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
        QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setHostname"));
        QCOMPARE(opSpy.at(0).at(1).toBool(), true);
        QCOMPARE(opSpy.at(0).at(2).toString(), QString());
        int staticCalls = 0;
        QString lastStatic;
        bool lastStaticInteractive = false;
        bool lastStaticPolkit = false;
        int prettyCalls = 0;
        QString lastPretty;
        bool lastPrettyInteractive = false;
        bool lastPrettyPolkit = false;
        readOnServer([&]() {
            staticCalls = server.hostname->setStaticCalls;
            lastStatic = server.hostname->lastStatic;
            lastStaticInteractive = server.hostname->lastStaticInteractive;
            lastStaticPolkit = server.hostname->lastStaticPolkit;
            prettyCalls = server.hostname->setPrettyCalls;
            lastPretty = server.hostname->lastPretty;
            lastPrettyInteractive = server.hostname->lastPrettyInteractive;
            lastPrettyPolkit = server.hostname->lastPrettyPolkit;
        });
        QCOMPARE(staticCalls, 1);
        QCOMPARE(lastStatic, QStringLiteral("lerp-box"));
        QCOMPARE(lastStaticInteractive, true);
        QCOMPARE(lastStaticPolkit, true);
        QCOMPARE(prettyCalls, 1);
        QCOMPARE(lastPretty, QStringLiteral("Lerp Workstation"));
        QCOMPARE(lastPrettyInteractive, true);
        QCOMPARE(lastPrettyPolkit, true);

        opSpy.clear();
        sysBridge.setLocale(QStringLiteral("en_US.UTF-8"));
        QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
        QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setLocale"));
        QCOMPARE(opSpy.at(0).at(1).toBool(), true);
        QCOMPARE(opSpy.at(0).at(2).toString(), QString());
        int localeCalls = 0;
        QStringList lastLocales;
        bool lastLocaleInteractive = false;
        bool lastLocalePolkit = false;
        readOnServer([&]() {
            localeCalls = server.locale->setLocaleCalls;
            lastLocales = server.locale->lastLocales;
            lastLocaleInteractive = server.locale->lastInteractive;
            lastLocalePolkit = server.locale->lastPolkit;
        });
        QCOMPARE(localeCalls, 1);
        QCOMPARE(lastLocales, QStringList{QStringLiteral("LANG=en_US.UTF-8")});
        QCOMPARE(lastLocaleInteractive, true);
        QCOMPARE(lastLocalePolkit, true);

        opSpy.clear();
        sysBridge.setUnitEnabled(QStringLiteral("sshd.service"), true, true);
        QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
        QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setUnitEnabled"));
        QCOMPARE(opSpy.at(0).at(1).toBool(), true);
        QCOMPARE(opSpy.at(0).at(2).toString(), QString());
        QStringList callOrder;
        QStringList enabledFiles;
        bool enableRuntime = true;
        bool enableForce = false;
        QString startedUnit;
        QString startMode;
        QList<bool> polkitFlags;
        readOnServer([&]() {
            callOrder = server.systemd->callOrder;
            enabledFiles = server.systemd->enabledFiles;
            enableRuntime = server.systemd->enableRuntime;
            enableForce = server.systemd->enableForce;
            startedUnit = server.systemd->startedUnit;
            startMode = server.systemd->startMode;
            polkitFlags = server.systemd->polkitFlags;
        });
        QCOMPARE(callOrder,
                 (QStringList{QStringLiteral("EnableUnitFiles"), QStringLiteral("Reload"),
                              QStringLiteral("StartUnit")}));
        QCOMPARE(enabledFiles, QStringList{QStringLiteral("sshd.service")});
        QCOMPARE(enableRuntime, false);
        QCOMPARE(enableForce, true);
        QCOMPARE(startedUnit, QStringLiteral("sshd.service"));
        QCOMPARE(startMode, QStringLiteral("replace"));
        QCOMPARE(polkitFlags, (QList<bool>{true, true, true}));
    }

    // 2. AccountsBridge: Accounts + Accounts.User
    {
        QTemporaryDir iconDir;
        QVERIFY(iconDir.isValid());
        const QString iconPath = iconDir.filePath(QStringLiteral(".face.icon"));
        writeFile(iconPath, QByteArray("\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR", 16));
        const QString canonicalIcon = QFileInfo(iconPath).canonicalFilePath();

        AccountsBridge accBridge;
        QSignalSpy opSpy(&accBridge, &AccountsBridge::operationFinished);

        accBridge.createUser(QStringLiteral("alice"), QStringLiteral("Alice Smith"), true);
        QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
        QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("createUser"));
        QCOMPARE(opSpy.at(0).at(1).toBool(), true);
        QCOMPARE(opSpy.at(0).at(2).toString(), QString());
        int createCalls = 0;
        QString createdUser;
        QString createdName;
        int createdType = -1;
        bool createPolkit = false;
        QString createSig;
        readOnServer([&]() {
            createCalls = server.accounts->createCalls;
            createdUser = server.accounts->createdUsername;
            createdName = server.accounts->createdFullName;
            createdType = server.accounts->createdAccountType;
            createPolkit = server.accounts->createPolkit;
            createSig = server.accounts->createSignature;
        });
        QCOMPARE(createCalls, 1);
        QCOMPARE(createdUser, QStringLiteral("alice"));
        QCOMPARE(createdName, QStringLiteral("Alice Smith"));
        QCOMPARE(createdType, 1);
        QCOMPARE(createPolkit, true);
        QCOMPARE(createSig, QStringLiteral("ssi"));

        opSpy.clear();
        accBridge.deleteUser(testUid, true);
        QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
        QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("deleteUser"));
        QCOMPARE(opSpy.at(0).at(1).toBool(), true);
        QCOMPARE(opSpy.at(0).at(2).toString(), QString());
        int deleteCalls = 0;
        qint64 deletedUid = -1;
        bool deletedRemove = false;
        bool deletePolkit = false;
        QString deleteSig;
        readOnServer([&]() {
            deleteCalls = server.accounts->deleteCalls;
            deletedUid = server.accounts->deletedUid;
            deletedRemove = server.accounts->deletedRemoveFiles;
            deletePolkit = server.accounts->deletePolkit;
            deleteSig = server.accounts->deleteSignature;
        });
        QCOMPARE(deleteCalls, 1);
        QCOMPARE(deletedUid, testUid);
        QCOMPARE(deletedRemove, true);
        QCOMPARE(deletePolkit, true);
        QCOMPARE(deleteSig, QStringLiteral("xb"));

        opSpy.clear();
        accBridge.setRealName(testUid, QStringLiteral("Bob Jones"));
        QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
        QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setRealName"));
        QCOMPARE(opSpy.at(0).at(1).toBool(), true);
        QCOMPARE(opSpy.at(0).at(2).toString(), QString());
        qint64 foundUid = -1;
        QString findSig;
        int realNameCalls = 0;
        QString lastRealName;
        bool realNamePolkit = false;
        QString realNameSig;
        readOnServer([&]() {
            foundUid = server.accounts->lastFoundUid;
            findSig = server.accounts->findSignature;
            realNameCalls = server.accountsUser->setRealNameCalls;
            lastRealName = server.accountsUser->lastRealName;
            realNamePolkit = server.accountsUser->lastRealNamePolkit;
            realNameSig = server.accountsUser->lastRealNameSignature;
        });
        QCOMPARE(foundUid, testUid);
        QCOMPARE(findSig, QStringLiteral("x"));
        QCOMPARE(realNameCalls, 1);
        QCOMPARE(lastRealName, QStringLiteral("Bob Jones"));
        QCOMPARE(realNamePolkit, true);
        QCOMPARE(realNameSig, QStringLiteral("s"));

        opSpy.clear();
        accBridge.setAccountType(testUid, true);
        QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
        QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setAccountType"));
        QCOMPARE(opSpy.at(0).at(1).toBool(), true);
        QCOMPARE(opSpy.at(0).at(2).toString(), QString());
        int accountTypeCalls = 0;
        int lastAccountType = -1;
        bool accountTypePolkit = false;
        QString accountTypeSig;
        readOnServer([&]() {
            accountTypeCalls = server.accountsUser->setAccountTypeCalls;
            lastAccountType = server.accountsUser->lastAccountType;
            accountTypePolkit = server.accountsUser->lastAccountTypePolkit;
            accountTypeSig = server.accountsUser->lastAccountTypeSignature;
        });
        QCOMPARE(accountTypeCalls, 1);
        QCOMPARE(lastAccountType, 1);
        QCOMPARE(accountTypePolkit, true);
        QCOMPARE(accountTypeSig, QStringLiteral("i"));

        opSpy.clear();
        accBridge.setIconFile(testUid, iconPath);
        QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
        QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setIconFile"));
        QCOMPARE(opSpy.at(0).at(1).toBool(), true);
        QCOMPARE(opSpy.at(0).at(2).toString(), QString());
        int iconCalls = 0;
        QString lastIconFile;
        bool iconPolkit = false;
        QString iconSig;
        readOnServer([&]() {
            iconCalls = server.accountsUser->setIconFileCalls;
            lastIconFile = server.accountsUser->lastIconFile;
            iconPolkit = server.accountsUser->lastIconFilePolkit;
            iconSig = server.accountsUser->lastIconFileSignature;
        });
        QCOMPARE(iconCalls, 1);
        QCOMPARE(lastIconFile, canonicalIcon);
        QCOMPARE(iconPolkit, true);
        QCOMPARE(iconSig, QStringLiteral("s"));
    }

    // 3. NetworkBridge: Settings.ListConnections, Connection.GetSettings, Connection.Update2
    {
        NetworkBridge netBridge;
        QSignalSpy opSpy(&netBridge, &NetworkBridge::operationFinished);

        netBridge.applyWifiDetails(
            QStringLiteral("TestWifi"),
            QVariantMap{
                {QStringLiteral("lowDataMode"), true},
                {QStringLiteral("ipv4Method"), QStringLiteral("disabled")},
            });
        QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
        QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("applyWifiDetails"));
        QCOMPARE(opSpy.at(0).at(1).toBool(), true);
        QCOMPARE(opSpy.at(0).at(2).toString(), QString());

        int update2Calls = 0;
        bool update2Polkit = false;
        QMap<QString, QVariantMap> updatedSettings;
        readOnServer([&]() {
            update2Calls = server.nmCon->update2Calls;
            update2Polkit = server.nmCon->lastPolkit;
            updatedSettings = server.nmCon->updatedSettings;
        });

        QCOMPARE(update2Calls, 1);
        QCOMPARE(update2Polkit, true);

        const QVariantMap updatedCon = updatedSettings.value(QStringLiteral("connection"));
        QVERIFY(updatedCon.contains(QStringLiteral("metered")));
        QCOMPARE(updatedCon.value(QStringLiteral("metered")).typeId(), QMetaType::Int);
        QCOMPARE(updatedCon.value(QStringLiteral("metered")).toInt(), 1);

        const QVariantMap updatedIpv4 = updatedSettings.value(QStringLiteral("ipv4"));
        QCOMPARE(updatedIpv4.value(QStringLiteral("method")).toString(),
                 QStringLiteral("disabled"));
        QVERIFY(!updatedIpv4.contains(QStringLiteral("dns")));
        QVERIFY(!updatedIpv4.contains(QStringLiteral("dns-data")));
        QVERIFY(!updatedIpv4.contains(QStringLiteral("dns-search")));
        QVERIFY(!updatedIpv4.contains(QStringLiteral("ignore-auto-dns")));
    }
}

void TestSystem::clipboardBridgeHelpersAndPersistence()
{
    QVERIFY(ClipboardBridge::shouldIgnoreMimeTypes({QStringLiteral("x-kde-passwordManagerHint")}));
    QVERIFY(ClipboardBridge::shouldIgnoreMimeTypes(
        {QStringLiteral("text/plain"), QStringLiteral("X-KDE-PASSWORDMANAGERHINT;charset=utf-8")}));
    QVERIFY(ClipboardBridge::shouldIgnoreMimeTypes(
        {QStringLiteral("application/x-password-manager")}));
    QVERIFY(ClipboardBridge::shouldIgnoreMimeTypes(
        {QStringLiteral("APPLICATION/X-PASSWORD-MANAGER; foo=bar")}));
    QVERIFY(ClipboardBridge::shouldIgnoreMimeTypes(
        {QStringLiteral("x-special/gnome-copied-password")}));
    QVERIFY(ClipboardBridge::shouldIgnoreMimeTypes(
        {QStringLiteral(" X-SPECIAL/GNOME-COPIED-PASSWORD ; param=1 ")}));
    QVERIFY(ClipboardBridge::shouldIgnoreMimeTypes(
        {QStringLiteral("sensitive/plain")}));
    QVERIFY(ClipboardBridge::shouldIgnoreMimeTypes(
        {QStringLiteral("SENSITIVE/PLAIN; charset=utf-8")}));
    QVERIFY(ClipboardBridge::shouldIgnoreMimeTypes(
        {QStringLiteral("x-kde-clipboard-ignored")}));
    QVERIFY(ClipboardBridge::shouldIgnoreMimeTypes(
        {QStringLiteral("application/x-copyq-hidden")}));
    QVERIFY(ClipboardBridge::shouldIgnoreMimeTypes(
        {QStringLiteral("application/x-nspasteboard-concealed-type")}));
    QVERIFY(!ClipboardBridge::shouldIgnoreMimeTypes(
        {QStringLiteral("text/plain;charset=utf-8"), QStringLiteral("image/png")}));
    QVERIFY(!ClipboardBridge::shouldIgnoreMimeTypes({}));

    QCOMPARE(ClipboardBridge::makeTextPreview(QStringLiteral("  hello\t\n  world \r\n ")),
             QStringLiteral("hello world"));
    QCOMPARE(ClipboardBridge::makeTextPreview(QStringLiteral("ab\x01\x07\x1F") + QStringLiteral("cd")),
             QStringLiteral("abcd"));

    const QString emojiUnit = QStringLiteral("\U0001F600");
    QCOMPARE(emojiUnit.size(), 2);
    const QString longEmoji = emojiUnit.repeated(210);
    const QString preview = ClipboardBridge::makeTextPreview(longEmoji);
    QVERIFY(preview.size() <= 200);
    QVERIFY(preview.endsWith(QChar(0x2026)));
    for (qsizetype i = 0; i < preview.size(); ++i) {
        if (preview.at(i).isHighSurrogate()) {
            QVERIFY(i + 1 < preview.size());
            QVERIFY(preview.at(i + 1).isLowSurrogate());
            ++i;
        } else {
            QVERIFY(!preview.at(i).isLowSurrogate());
        }
    }
    QCOMPARE(preview.left(preview.size() - 1), emojiUnit.repeated(99));

    const QString plainEmojiTest = QStringLiteral(
        "# group: Smileys & Emotion\n"
        "# subgroup: face-smiling\n"
        "1F600 ; fully-qualified # \U0001F600 E1.0 grinning face\n"
        "1F44B 1F3FB ; fully-qualified # \U0001F44B\U0001F3FB E1.0 waving hand: light skin tone\n"
        "1F603 ; unqualified # \U0001F603 E0.6 grinning face with big eyes\n"
        "# group: Animals & Nature\n"
        "1F436 ; fully-qualified # \U0001F436 E0.6 dog face\n");
    const QVariantList plainParsed = ClipboardBridge::parseEmojiFile(plainEmojiTest);
    QCOMPARE(plainParsed.size(), 2);
    const QVariantList plainRow0 = plainParsed.at(0).toList();
    QCOMPARE(plainRow0.size(), 5);
    QCOMPARE(plainRow0.at(0).toString(), QStringLiteral("\U0001F600"));
    QCOMPARE(plainRow0.at(1).toString(), QStringLiteral("grinning face"));
    QCOMPARE(plainRow0.at(2).toString(), QString());
    QCOMPARE(plainRow0.at(3).toInt(), 0);
    QCOMPARE(plainRow0.at(4).toString(), QStringLiteral("grinning face"));

    const QVariantList plainRow1 = plainParsed.at(1).toList();
    QCOMPARE(plainRow1.at(0).toString(), QStringLiteral("\U0001F436"));
    QCOMPARE(plainRow1.at(1).toString(), QStringLiteral("dog face"));
    QCOMPARE(plainRow1.at(3).toInt(), 2);

    const QString combinedEmoji = QStringLiteral(
        "@@TEST@@\n"
        "# group: Smileys & Emotion\n"
        "1F600 ; fully-qualified # \U0001F600 E1.0 grinning face\n"
        "2764 FE0F ; fully-qualified # \u2764\uFE0F E0.6 red heart\n"
        "@@CLDR@@\n"
        "<annotation cp=\"\U0001F600\">face | grin</annotation>\n"
        "<annotation cp=\"\U0001F600\" type=\"tts\">grinning face</annotation>\n"
        "<annotation cp=\"\u2764\">heart &amp; love</annotation>\n");
    const QVariantList combinedParsed = ClipboardBridge::parseEmojiFile(combinedEmoji);
    QCOMPARE(combinedParsed.size(), 2);
    const QVariantList combRow0 = combinedParsed.at(0).toList();
    QCOMPARE(combRow0.at(0).toString(), QStringLiteral("\U0001F600"));
    QCOMPARE(combRow0.at(2).toString(), QStringLiteral("face grin"));
    QCOMPARE(combRow0.at(4).toString(), QStringLiteral("grinning face face grin"));
    const QVariantList combRow1 = combinedParsed.at(1).toList();
    QCOMPARE(combRow1.at(0).toString(), QStringLiteral("\u2764\uFE0F"));
    QCOMPARE(combRow1.at(2).toString(), QStringLiteral("heart & love"));
    QCOMPARE(combRow1.at(4).toString(), QStringLiteral("red heart heart & love"));

    QVERIFY(ClipboardBridge::parseEmojiFile(QString()).isEmpty());
    QVERIFY(ClipboardBridge::parseEmojiFile(QStringLiteral("@@CLDR@@\n@@TEST@@\n")).isEmpty());

    ScopedEnvVar envWayland("WAYLAND_DISPLAY", "lerp-nonexistent-wayland-test");
    ScopedEnvVar envWaylandSock("WAYLAND_SOCKET", QByteArray());

    ClipboardBridge bridge;
    const QVariantMap fontInfo = bridge.emojiFontInfo();
    QVERIFY(fontInfo.contains(QStringLiteral("family")));
    QVERIFY(fontInfo.contains(QStringLiteral("color")));
    QCOMPARE(fontInfo.value(QStringLiteral("family")).typeId(), QMetaType::QString);
    QCOMPARE(fontInfo.value(QStringLiteral("color")).typeId(), QMetaType::Bool);

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString clipDir = temp.filePath(QStringLiteral("clip"));
    QVERIFY(QDir().mkpath(clipDir));

    auto writeTinyPng = [](const QString &path) {
        QImage img(4, 4, QImage::Format_RGB32);
        img.fill(Qt::blue);
        QVERIFY(img.save(path, "PNG"));
    };

    const QString img1Path = clipDir + QStringLiteral("/1.png");
    const QString img2Path = clipDir + QStringLiteral("/2.png");
    writeTinyPng(img1Path);
    writeTinyPng(img2Path);

    const QJsonObject histRoot{
        {QStringLiteral("version"), 1},
        {QStringLiteral("nextId"), 3},
        {QStringLiteral("entries"),
         QJsonArray{
             QJsonObject{
                 {QStringLiteral("id"), 3},
                 {QStringLiteral("ts"), 1700000300},
                 {QStringLiteral("kind"), QStringLiteral("text")},
                 {QStringLiteral("text"), QStringLiteral("Newest note")},
                 {QStringLiteral("mime"), QStringLiteral("text/plain;charset=utf-8")},
             },
             QJsonObject{
                 {QStringLiteral("id"), 2},
                 {QStringLiteral("ts"), 1700000200},
                 {QStringLiteral("kind"), QStringLiteral("image")},
                 {QStringLiteral("ext"), QStringLiteral("png")},
                 {QStringLiteral("mime"), QStringLiteral("image/png")},
                 {QStringLiteral("dims"), QStringLiteral("4x4")},
             },
             QJsonObject{
                 {QStringLiteral("id"), 1},
                 {QStringLiteral("ts"), 1700000100},
                 {QStringLiteral("kind"), QStringLiteral("image")},
                 {QStringLiteral("ext"), QStringLiteral("png")},
                 {QStringLiteral("mime"), QStringLiteral("image/png")},
                 {QStringLiteral("dims"), QStringLiteral("4x4")},
             },
         }},
    };
    const QString historyFile = temp.filePath(QStringLiteral("clip-history.json"));
    writeFile(historyFile, QJsonDocument(histRoot).toJson(QJsonDocument::Compact));

    QSignalSpy entriesSpy(&bridge, &ClipboardBridge::entriesChanged);
    bridge.start(QStringLiteral("relative/dir"));
    QCOMPARE(bridge.active(), false);
    QCOMPARE(bridge.count(), 0);
    bridge.start(QStringLiteral("/"));
    QCOMPARE(bridge.active(), false);
    QCOMPARE(bridge.count(), 0);

    bridge.start(temp.path());
    auto stopBridge = qScopeGuard([&]() { bridge.stop(); });

    QCOMPARE(bridge.count(), 3);
    bridge.start(QStringLiteral("relative/dir"));
    bridge.start(QStringLiteral("/"));
    QCOMPARE(bridge.count(), 3);

    const QString matPath = bridge.materializeText(3);
    QCOMPARE(matPath, QDir::cleanPath(temp.path()) + QStringLiteral("/open-3.txt"));
    struct stat matSt{};
    QCOMPARE(::lstat(QFile::encodeName(matPath).constData(), &matSt), 0);
    QVERIFY(S_ISREG(matSt.st_mode));
    QCOMPARE(static_cast<int>(matSt.st_mode & 0777), 0600);
    QFile matFile(matPath);
    QVERIFY(matFile.open(QIODevice::ReadOnly));
    QCOMPARE(matFile.readAll(), QByteArrayLiteral("Newest note"));
    matFile.close();
    QCOMPARE(bridge.materializeText(2), QString());
    QCOMPARE(bridge.materializeText(0), QString());
    QCOMPARE(bridge.materializeText(999), QString());
    QCOMPARE(bridge.entries().size(), 3);
    QCOMPARE(bridge.entries().at(0).toMap().value(QStringLiteral("id")).toLongLong(), 3LL);
    QCOMPARE(bridge.entries().at(0).toMap().value(QStringLiteral("text")).toString(),
             QStringLiteral("Newest note"));
    QCOMPARE(bridge.entries().at(1).toMap().value(QStringLiteral("path")).toString(),
             QDir::cleanPath(img2Path));
    QCOMPARE(bridge.entries().at(2).toMap().value(QStringLiteral("path")).toString(),
             QDir::cleanPath(img1Path));
    QVERIFY(entriesSpy.count() >= 1);

    bridge.setMaxEntries(1);
    QCOMPARE(bridge.count(), 1);
    QCOMPARE(bridge.entries().at(0).toMap().value(QStringLiteral("id")).toLongLong(), 3LL);
    QVERIFY(!QFileInfo::exists(img1Path));
    QVERIFY(!QFileInfo::exists(img2Path));

    bridge.stop();
    bridge.setMaxEntries(50);

    const QString img11Path = clipDir + QStringLiteral("/11.png");
    const QString img12Path = clipDir + QStringLiteral("/12.png");
    writeTinyPng(img11Path);
    writeTinyPng(img12Path);

    const QJsonObject histRoot2{
        {QStringLiteral("version"), 1},
        {QStringLiteral("nextId"), 12},
        {QStringLiteral("entries"),
         QJsonArray{
             QJsonObject{
                 {QStringLiteral("id"), 12},
                 {QStringLiteral("ts"), 1700001200},
                 {QStringLiteral("kind"), QStringLiteral("image")},
                 {QStringLiteral("ext"), QStringLiteral("png")},
                 {QStringLiteral("mime"), QStringLiteral("image/png")},
                 {QStringLiteral("dims"), QStringLiteral("4x4")},
             },
             QJsonObject{
                 {QStringLiteral("id"), 11},
                 {QStringLiteral("ts"), 1700001100},
                 {QStringLiteral("kind"), QStringLiteral("image")},
                 {QStringLiteral("ext"), QStringLiteral("png")},
                 {QStringLiteral("mime"), QStringLiteral("image/png")},
                 {QStringLiteral("dims"), QStringLiteral("4x4")},
             },
         }},
    };
    writeFile(historyFile, QJsonDocument(histRoot2).toJson(QJsonDocument::Compact));

    bridge.start(temp.path());
    QCOMPARE(bridge.count(), 2);
    QVERIFY(bridge.removeEntry(11));
    QCOMPARE(bridge.count(), 1);
    QVERIFY(!QFileInfo::exists(img11Path));
    QVERIFY(QFileInfo::exists(img12Path));
    QCOMPARE(bridge.removeEntry(999), false);

    QVERIFY(QFileInfo::exists(matPath));
    bridge.wipe();
    QCOMPARE(bridge.count(), 0);
    QVERIFY(!QFileInfo::exists(img12Path));
    QVERIFY(!QFileInfo::exists(historyFile));
    QVERIFY(!QFileInfo::exists(matPath));
}

void TestSystem::udisks2BridgeHelpersAndMockDBus()
{
    QVERIFY(UDisks2Bridge::isValidUDisksObjectPath(
        QStringLiteral("/org/freedesktop/UDisks2/block_devices/sda1")));
    QVERIFY(UDisks2Bridge::isValidUDisksObjectPath(
        QStringLiteral("/org/freedesktop/UDisks2/drives/foo")));
    QVERIFY(UDisks2Bridge::isValidUDisksObjectPath(
        QStringLiteral("/org/freedesktop/UDisks2/block_devices/sda1"),
        QStringLiteral("/org/freedesktop/UDisks2/block_devices/")));
    QVERIFY(UDisks2Bridge::isValidUDisksObjectPath(
        QStringLiteral("/org/freedesktop/UDisks2/drives/foo"),
        QStringLiteral("/org/freedesktop/UDisks2/drives/")));

    QVERIFY(!UDisks2Bridge::isValidUDisksObjectPath(QString()));
    QVERIFY(!UDisks2Bridge::isValidUDisksObjectPath(QStringLiteral("..")));
    QVERIFY(!UDisks2Bridge::isValidUDisksObjectPath(
        QStringLiteral("/org/freedesktop/UDisks2/block_devices/../sda1")));
    QVERIFY(!UDisks2Bridge::isValidUDisksObjectPath(
        QStringLiteral("/org/freedesktop/Other/block_devices/sda1")));
    QVERIFY(!UDisks2Bridge::isValidUDisksObjectPath(
        QStringLiteral("/org/freedesktop/UDisks2/block_devices/sda1\n")));
    QVERIFY(!UDisks2Bridge::isValidUDisksObjectPath(
        QStringLiteral("/org/freedesktop/UDisks2/block_devices/sda1/")));
    QVERIFY(!UDisks2Bridge::isValidUDisksObjectPath(
        QStringLiteral("/org/freedesktop/UDisks2/drives/foo"),
        QStringLiteral("/org/freedesktop/UDisks2/block_devices/")));
    QVERIFY(!UDisks2Bridge::isValidUDisksObjectPath(
        QStringLiteral("/org/freedesktop/UDisks2/block_devices/a/b"),
        QStringLiteral("/org/freedesktop/UDisks2/block_devices/")));

    QCOMPARE(UDisks2Bridge::unescapeMountField(
                 QStringLiteral("/run/media/user/My\\040USB\\011Drive\\1341")),
             QStringLiteral("/run/media/user/My USB\tDrive\\1"));
    QCOMPARE(UDisks2Bridge::unescapeMountField(QStringLiteral("/mnt/plain")),
             QStringLiteral("/mnt/plain"));

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString mountsFixture = temp.filePath(QStringLiteral("mounts"));
    writeFile(mountsFixture,
              "# comment\n"
              "\n"
              "/dev/nvme0n1p2 / ext4 rw,relatime 0 0\n"
              "/dev/sdb1 /run/media/alice/My\\040USB ext4 rw,nosuid 0 0\n"
              "incomplete_line /only_two\n");
    const QVariantList mounts = UDisks2Bridge::parseMountsFile(mountsFixture);
    QCOMPARE(mounts.size(), 2);
    QCOMPARE(mounts.at(0).toMap().value(QStringLiteral("dev")).toString(),
             QStringLiteral("/dev/nvme0n1p2"));
    QCOMPARE(mounts.at(0).toMap().value(QStringLiteral("mount")).toString(), QStringLiteral("/"));
    QCOMPARE(mounts.at(0).toMap().value(QStringLiteral("fs")).toString(), QStringLiteral("ext4"));
    QCOMPARE(mounts.at(1).toMap().value(QStringLiteral("mount")).toString(),
             QStringLiteral("/run/media/alice/My USB"));
    QCOMPARE(mounts.at(1).toMap().value(QStringLiteral("options")).toString(),
             QStringLiteral("rw,nosuid"));

    {
        QTemporaryDir fakeHome;
        QVERIFY(fakeHome.isValid());
        QVERIFY(QDir().mkpath(fakeHome.filePath(QStringLiteral("Documents"))));
        QVERIFY(QDir().mkpath(fakeHome.filePath(QStringLiteral("Downloads"))));
        writeFile(fakeHome.filePath(QStringLiteral("Documents/readme.txt")), "hello");

        ScopedEnvVar envHome("HOME", fakeHome.path().toUtf8());
        ScopedEnvVar envCfg("XDG_CONFIG_HOME", fakeHome.filePath(QStringLiteral(".config")).toUtf8());
        ScopedEnvVar envData("XDG_DATA_HOME", fakeHome.filePath(QStringLiteral(".local/share")).toUtf8());

        UDisks2Bridge localBridge;
        const QVariantMap summary = localBridge.diskSummary();
        QCOMPARE(summary.value(QStringLiteral("mount")).toString(), QStringLiteral("/"));
        const qint64 total = summary.value(QStringLiteral("total")).toLongLong();
        const qint64 avail = summary.value(QStringLiteral("avail")).toLongLong();
        QVERIFY(total > 0);
        QVERIFY(avail >= 0);
        QVERIFY(avail <= total);

        QSignalSpy breakdownSpy(&localBridge, &UDisks2Bridge::breakdownReady);
        localBridge.refreshBreakdown();
        QTRY_COMPARE_WITH_TIMEOUT(breakdownSpy.count(), 1, 15000);
        const QVariantMap bd = breakdownSpy.at(0).at(0).toMap();
        const QVariantList cats = bd.value(QStringLiteral("categories")).toList();
        QCOMPARE(cats.size(), 7);
        QStringList catKeys;
        for (const QVariant &c : cats)
            catKeys.append(c.toMap().value(QStringLiteral("key")).toString());
        QCOMPARE(catKeys,
                 (QStringList{QStringLiteral("apps"), QStringLiteral("docs"),
                              QStringLiteral("downloads"), QStringLiteral("pictures"),
                              QStringLiteral("videos"), QStringLiteral("music"),
                              QStringLiteral("system")}));
    }

    if (!QDBusConnection::sessionBus().isConnected())
        QSKIP("session D-Bus is unavailable");

    qDBusRegisterMetaType<TestUDisksInterfaceMap>();
    qDBusRegisterMetaType<TestUDisksManagedObjectsMap>();
    qDBusRegisterMetaType<QList<QByteArray>>();

    const QString udisksSvc =
        QStringLiteral("org.lerp.test.p%1.udisks2").arg(QCoreApplication::applicationPid());
    const QString drivePath = QStringLiteral("/org/freedesktop/UDisks2/drives/usb_drive_1");
    const QString sdb1Path = QStringLiteral("/org/freedesktop/UDisks2/block_devices/sdb1");
    const QString sdb2Path = QStringLiteral("/org/freedesktop/UDisks2/block_devices/sdb2");
    const QString sdb3Path = QStringLiteral("/org/freedesktop/UDisks2/block_devices/sdb3");

    TestUDisksManagedObjectsMap managedObjects;
    managedObjects.insert(
        QDBusObjectPath(drivePath),
        TestUDisksInterfaceMap{
            {QStringLiteral("org.freedesktop.UDisks2.Drive"),
             QVariantMap{
                 {QStringLiteral("ConnectionBus"), QStringLiteral("usb")},
                 {QStringLiteral("Removable"), true},
                 {QStringLiteral("MediaRemovable"), true},
                 {QStringLiteral("Ejectable"), true},
                 {QStringLiteral("CanPowerOff"), true},
                 {QStringLiteral("Model"), QStringLiteral("Ultra USB")},
                 {QStringLiteral("Vendor"), QStringLiteral("SanDisk")},
             }},
        });
    managedObjects.insert(
        QDBusObjectPath(sdb1Path),
        TestUDisksInterfaceMap{
            {QStringLiteral("org.freedesktop.UDisks2.Block"),
             QVariantMap{
                 {QStringLiteral("Device"), QByteArray("/dev/sdb1\0", 10)},
                 {QStringLiteral("PreferredDevice"), QByteArray("/dev/sdb1\0", 10)},
                 {QStringLiteral("Drive"), QVariant::fromValue(QDBusObjectPath(drivePath))},
                 {QStringLiteral("IdType"), QStringLiteral("ext4")},
                 {QStringLiteral("IdUsage"), QStringLiteral("filesystem")},
                 {QStringLiteral("IdLabel"), QStringLiteral("MyUSB")},
                 {QStringLiteral("IdUUID"), QStringLiteral("1111-2222")},
                 {QStringLiteral("Size"), static_cast<quint64>(16000000000ULL)},
                 {QStringLiteral("ReadOnly"), false},
                 {QStringLiteral("HintSystem"), false},
                 {QStringLiteral("HintIgnore"), false},
             }},
            {QStringLiteral("org.freedesktop.UDisks2.Filesystem"),
             QVariantMap{
                 {QStringLiteral("MountPoints"),
                  QVariant::fromValue(QList<QByteArray>{QByteArray("/run/media/test/MyUSB\0", 22)})},
             }},
        });
    managedObjects.insert(
        QDBusObjectPath(sdb2Path),
        TestUDisksInterfaceMap{
            {QStringLiteral("org.freedesktop.UDisks2.Block"),
             QVariantMap{
                 {QStringLiteral("Device"), QByteArray("/dev/sdb2\0", 10)},
                 {QStringLiteral("Drive"), QVariant::fromValue(QDBusObjectPath(drivePath))},
                 {QStringLiteral("IdType"), QStringLiteral("crypto_LUKS")},
                 {QStringLiteral("IdUsage"), QStringLiteral("crypto")},
                 {QStringLiteral("IdLabel"), QStringLiteral("SecretVault")},
                 {QStringLiteral("IdUUID"), QStringLiteral("3333-4444")},
                 {QStringLiteral("Size"), static_cast<quint64>(8000000000ULL)},
                 {QStringLiteral("HintIgnore"), false},
             }},
            {QStringLiteral("org.freedesktop.UDisks2.Encrypted"),
             QVariantMap{
                 {QStringLiteral("CleartextDevice"),
                  QVariant::fromValue(QDBusObjectPath(QStringLiteral("/")))},
             }},
        });
    managedObjects.insert(
        QDBusObjectPath(sdb3Path),
        TestUDisksInterfaceMap{
            {QStringLiteral("org.freedesktop.UDisks2.Block"),
             QVariantMap{
                 {QStringLiteral("Device"), QByteArray("/dev/sdb3\0", 10)},
                 {QStringLiteral("HintIgnore"), true},
             }},
            {QStringLiteral("org.freedesktop.UDisks2.Filesystem"), QVariantMap{}},
        });

    struct MockUDisksServerThread : QThread
    {
        QString connName;
        QString serviceName;
        QString drivePath;
        QString sdb1Path;
        QString sdb2Path;
        TestUDisksManagedObjectsMap managedObjects;

        QMutex readyMutex;
        QWaitCondition readyCond;
        bool initialized = false;
        bool ready = false;

        MockUDisksObjectManager *objMgr = nullptr;
        MockUDisksFilesystem *fs = nullptr;
        MockUDisksEncrypted *enc = nullptr;
        MockUDisksDrive *drive = nullptr;

        void run() override
        {
            QDBusConnection bus =
                QDBusConnection::connectToBus(QDBusConnection::SessionBus, connName);
            MockUDisksObjectManager mockMgr;
            mockMgr.objects = managedObjects;
            MockUDisksFilesystem mockFs;
            MockUDisksEncrypted mockEnc;
            MockUDisksDrive mockDrive;

            objMgr = &mockMgr;
            fs = &mockFs;
            enc = &mockEnc;
            drive = &mockDrive;

            QStringList regObjects;
            bool svcReg = false;
            auto cleanup = qScopeGuard([&]() {
                if (bus.isConnected()) {
                    if (svcReg)
                        bus.unregisterService(serviceName);
                    for (const QString &p : regObjects)
                        bus.unregisterObject(p);
                }
                objMgr = nullptr;
                fs = nullptr;
                enc = nullptr;
                drive = nullptr;
                bus = QDBusConnection(QString());
                QDBusConnection::disconnectFromBus(connName);
            });

            auto regObj = [&](const QString &path, QObject *obj) -> bool {
                if (!bus.registerObject(path, obj, QDBusConnection::ExportAllSlots))
                    return false;
                regObjects.append(path);
                return true;
            };

            const bool ok = bus.isConnected()
                && regObj(QStringLiteral("/org/freedesktop/UDisks2"), &mockMgr)
                && regObj(sdb1Path, &mockFs)
                && regObj(sdb2Path, &mockEnc)
                && regObj(drivePath, &mockDrive)
                && (svcReg = bus.registerService(serviceName));

            {
                QMutexLocker lock(&readyMutex);
                ready = ok;
                initialized = true;
                readyCond.wakeAll();
            }

            if (ok)
                exec();
        }
    };

    MockUDisksServerThread server;
    server.connName =
        QStringLiteral("lerp-mock-udisks-p%1").arg(QCoreApplication::applicationPid());
    server.serviceName = udisksSvc;
    server.drivePath = drivePath;
    server.sdb1Path = sdb1Path;
    server.sdb2Path = sdb2Path;
    server.managedObjects = managedObjects;
    server.start();
    auto stopServer = qScopeGuard([&]() {
        server.quit();
        server.wait(3000);
    });

    {
        QMutexLocker lock(&server.readyMutex);
        while (!server.initialized)
            server.readyCond.wait(&server.readyMutex, 3000);
    }
    QVERIFY(server.ready);

    auto readOnServer = [&](auto fn) {
        QMetaObject::invokeMethod(server.objMgr, std::move(fn), Qt::BlockingQueuedConnection);
    };

    ScopedEnvVar envBus("LERP_UDISKS_BUS", "session");
    ScopedEnvVar envSvc("LERP_UDISKS_SERVICE", udisksSvc.toUtf8());

    UDisks2Bridge bridge;
    QVERIFY(bridge.available());

    const QVariantList vols = bridge.volumes();
    QCOMPARE(vols.size(), 2);

    const QVariantMap vol1 = vols.at(0).toMap();
    QCOMPARE(vol1.value(QStringLiteral("objectPath")).toString(), sdb1Path);
    QCOMPARE(vol1.value(QStringLiteral("devPath")).toString(), QStringLiteral("/dev/sdb1"));
    QCOMPARE(vol1.value(QStringLiteral("label")).toString(), QStringLiteral("MyUSB"));
    QCOMPARE(vol1.value(QStringLiteral("mountPoint")).toString(),
             QStringLiteral("/run/media/test/MyUSB"));
    QCOMPARE(vol1.value(QStringLiteral("mounted")).toBool(), true);
    QCOMPARE(vol1.value(QStringLiteral("removable")).toBool(), true);
    QCOMPARE(vol1.value(QStringLiteral("usb")).toBool(), true);
    QCOMPARE(vol1.value(QStringLiteral("ejectable")).toBool(), true);
    QCOMPARE(vol1.value(QStringLiteral("canPowerOff")).toBool(), true);
    QCOMPARE(vol1.value(QStringLiteral("encrypted")).toBool(), false);
    QCOMPARE(vol1.value(QStringLiteral("model")).toString(), QStringLiteral("Ultra USB"));
    QCOMPARE(vol1.value(QStringLiteral("vendor")).toString(), QStringLiteral("SanDisk"));

    const QVariantMap vol2 = vols.at(1).toMap();
    QCOMPARE(vol2.value(QStringLiteral("objectPath")).toString(), sdb2Path);
    QCOMPARE(vol2.value(QStringLiteral("devPath")).toString(), QStringLiteral("/dev/sdb2"));
    QCOMPARE(vol2.value(QStringLiteral("label")).toString(), QStringLiteral("SecretVault"));
    QCOMPARE(vol2.value(QStringLiteral("fsType")).toString(), QStringLiteral("crypto_LUKS"));
    QCOMPARE(vol2.value(QStringLiteral("encrypted")).toBool(), true);
    QCOMPARE(vol2.value(QStringLiteral("locked")).toBool(), true);
    QCOMPARE(vol2.value(QStringLiteral("removable")).toBool(), true);

    QSignalSpy opSpy(&bridge, &UDisks2Bridge::operationFinished);
    QSignalSpy mountedSpy(&bridge, &UDisks2Bridge::mounted);
    QSignalSpy unlockedSpy(&bridge, &UDisks2Bridge::unlocked);

    bridge.mount(QStringLiteral("/bad/path"));
    QCOMPARE(opSpy.count(), 1);
    QCOMPARE(opSpy.at(0).at(2).toBool(), false);
    opSpy.clear();

    bridge.mount(sdb1Path, QVariantMap{
        {QStringLiteral("readOnly"), true},
        {QStringLiteral("options"), QStringLiteral("suid,dev,exec")},
        {QStringLiteral("fstype"), QStringLiteral("ext4")},
    });
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("mount"));
    QCOMPARE(opSpy.at(0).at(1).toString(), sdb1Path);
    QCOMPARE(opSpy.at(0).at(2).toBool(), true);
    QCOMPARE(opSpy.at(0).at(3).toString(), QString());
    QCOMPARE(mountedSpy.count(), 1);
    QCOMPARE(mountedSpy.at(0).at(1).toString(), QStringLiteral("/run/media/test/MyUSB"));
    int mountCalls = 0;
    bool mountPolkit = false;
    QVariantMap mountOpts;
    readOnServer([&]() {
        mountCalls = server.fs->mountCalls;
        mountPolkit = server.fs->lastMountPolkit;
        mountOpts = server.fs->lastMountOptions;
    });
    QCOMPARE(mountCalls, 1);
    QCOMPARE(mountPolkit, true);
    QCOMPARE(mountOpts.size(), 1);
    QCOMPARE(mountOpts.value(QStringLiteral("options")).toString(), QStringLiteral("ro"));
    QVERIFY(!mountOpts.contains(QStringLiteral("fstype")));

    opSpy.clear();
    bridge.unmount(sdb1Path, true);
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("unmount"));
    QCOMPARE(opSpy.at(0).at(1).toString(), sdb1Path);
    QCOMPARE(opSpy.at(0).at(2).toBool(), true);
    QCOMPARE(opSpy.at(0).at(3).toString(), QString());
    int unmountCalls = 0;
    bool unmountPolkit = false;
    QVariantMap unmountOpts;
    readOnServer([&]() {
        unmountCalls = server.fs->unmountCalls;
        unmountPolkit = server.fs->lastUnmountPolkit;
        unmountOpts = server.fs->lastUnmountOptions;
    });
    QCOMPARE(unmountCalls, 1);
    QCOMPARE(unmountPolkit, true);
    QCOMPARE(unmountOpts.value(QStringLiteral("force")).toBool(), true);

    opSpy.clear();
    bridge.unlock(sdb2Path, QStringLiteral("luks-secret-pass"));
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("unlock"));
    QCOMPARE(opSpy.at(0).at(1).toString(), sdb2Path);
    QCOMPARE(opSpy.at(0).at(2).toBool(), true);
    QCOMPARE(opSpy.at(0).at(3).toString(), QString());
    QCOMPARE(unlockedSpy.count(), 1);
    QCOMPARE(unlockedSpy.at(0).at(1).toString(),
             QStringLiteral("/org/freedesktop/UDisks2/block_devices/dm_0"));
    int unlockCalls = 0;
    bool unlockPolkit = false;
    QString unlockPass;
    readOnServer([&]() {
        unlockCalls = server.enc->unlockCalls;
        unlockPolkit = server.enc->lastUnlockPolkit;
        unlockPass = server.enc->lastPassphrase;
    });
    QCOMPARE(unlockCalls, 1);
    QCOMPARE(unlockPolkit, true);
    QCOMPARE(unlockPass, QStringLiteral("luks-secret-pass"));

    opSpy.clear();
    bridge.lock(sdb2Path);
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("lock"));
    QCOMPARE(opSpy.at(0).at(1).toString(), sdb2Path);
    QCOMPARE(opSpy.at(0).at(2).toBool(), true);
    QCOMPARE(opSpy.at(0).at(3).toString(), QString());
    int lockCalls = 0;
    bool lockPolkit = false;
    readOnServer([&]() {
        lockCalls = server.enc->lockCalls;
        lockPolkit = server.enc->lastLockPolkit;
    });
    QCOMPARE(lockCalls, 1);
    QCOMPARE(lockPolkit, true);

    opSpy.clear();
    bridge.eject(drivePath);
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("eject"));
    QCOMPARE(opSpy.at(0).at(1).toString(), drivePath);
    QCOMPARE(opSpy.at(0).at(2).toBool(), true);
    QCOMPARE(opSpy.at(0).at(3).toString(), QString());
    int ejectCalls = 0;
    bool ejectPolkit = false;
    readOnServer([&]() {
        ejectCalls = server.drive->ejectCalls;
        ejectPolkit = server.drive->lastEjectPolkit;
    });
    QCOMPARE(ejectCalls, 1);
    QCOMPARE(ejectPolkit, true);
}

void TestSystem::networkBridgeWifiMockDBus()
{
    QCOMPARE(NetworkBridge::apSecurityLabel(0u, 0u, 0u), QStringLiteral("Open"));
    QCOMPARE(NetworkBridge::apSecurityLabel(0x1u, 0u, 0u), QStringLiteral("WEP"));
    QCOMPARE(NetworkBridge::apSecurityLabel(0x1u, 0x100u, 0u), QStringLiteral("WPA Personal"));
    QCOMPARE(NetworkBridge::apSecurityLabel(0x1u, 0u, 0x100u), QStringLiteral("WPA2 Personal"));
    QCOMPARE(NetworkBridge::apSecurityLabel(0x1u, 0u, 0x400u), QStringLiteral("WPA3 Personal"));
    QCOMPARE(NetworkBridge::apSecurityLabel(0x1u, 0u, 0x200u), QStringLiteral("WPA Enterprise"));
    QCOMPARE(NetworkBridge::apSecurityLabel(0u, 0u, 0x800u), QStringLiteral("OWE"));

    QVERIFY(NetworkBridge::isValidWifiSsid(QStringLiteral("TestNet")));
    QVERIFY(NetworkBridge::isValidWifiSsid(QString(32, QLatin1Char('a'))));
    QVERIFY(!NetworkBridge::isValidWifiSsid(QString()));
    QVERIFY(!NetworkBridge::isValidWifiSsid(QString(33, QLatin1Char('a'))));
    QVERIFY(!NetworkBridge::isValidWifiSsid(QStringLiteral("\u4E2D").repeated(11)));
    QVERIFY(!NetworkBridge::isValidWifiSsid(QStringLiteral("bad\nssid")));
    QVERIFY(!NetworkBridge::isValidWifiSsid(QStringLiteral("bad\x01ssid")));

    QVERIFY(NetworkBridge::isValidWifiPassphrase(QStringLiteral("12345678")));
    QVERIFY(NetworkBridge::isValidWifiPassphrase(QString(63, QLatin1Char('x'))));
    QVERIFY(NetworkBridge::isValidWifiPassphrase(QString(64, QLatin1Char('a'))));
    QVERIFY(NetworkBridge::isValidWifiPassphrase(QString(64, QLatin1Char('F'))));
    QVERIFY(!NetworkBridge::isValidWifiPassphrase(QString()));
    QVERIFY(!NetworkBridge::isValidWifiPassphrase(QStringLiteral("short")));
    QVERIFY(!NetworkBridge::isValidWifiPassphrase(QStringLiteral("1234567")));
    QVERIFY(!NetworkBridge::isValidWifiPassphrase(QString(64, QLatin1Char('g'))));
    QVERIFY(!NetworkBridge::isValidWifiPassphrase(QString(65, QLatin1Char('a'))));
    QVERIFY(!NetworkBridge::isValidWifiPassphrase(QStringLiteral("pass\nword12")));

    QVERIFY(NetworkBridge::isValidSaePassphrase(QStringLiteral("short")));
    QVERIFY(NetworkBridge::isValidSaePassphrase(QStringLiteral("p\u00E4ssw\u00F6rd-\u65E5\u672C\u8A9E")));
    QVERIFY(NetworkBridge::isValidSaePassphrase(QString(256, QLatin1Char('a'))));
    QVERIFY(!NetworkBridge::isValidSaePassphrase(QString()));
    QVERIFY(!NetworkBridge::isValidSaePassphrase(QString(257, QLatin1Char('a'))));
    QVERIFY(!NetworkBridge::isValidSaePassphrase(QStringLiteral("bad\npass")));

    if (!QDBusConnection::sessionBus().isConnected())
        QSKIP("session D-Bus is unavailable");

    qDBusRegisterMetaType<QMap<QString, QVariantMap>>();
    qDBusRegisterMetaType<QList<QDBusObjectPath>>();

    const QString nmSvc =
        QStringLiteral("org.lerp.test.p%1.nmwifi").arg(QCoreApplication::applicationPid());
    const QString devPath = QStringLiteral("/org/freedesktop/NetworkManager/Devices/2");
    const QString ap1Path = QStringLiteral("/org/freedesktop/NetworkManager/AccessPoint/1");
    const QString ap2Path = QStringLiteral("/org/freedesktop/NetworkManager/AccessPoint/2");
    const QString ap3Path = QStringLiteral("/org/freedesktop/NetworkManager/AccessPoint/3");
    const QString ap4Path = QStringLiteral("/org/freedesktop/NetworkManager/AccessPoint/4");
    const QString ap5Path = QStringLiteral("/org/freedesktop/NetworkManager/AccessPoint/5");
    const QString ap6Path = QStringLiteral("/org/freedesktop/NetworkManager/AccessPoint/6");
    const QString ap7Path = QStringLiteral("/org/freedesktop/NetworkManager/AccessPoint/7");
    const QString ap8Path = QStringLiteral("/org/freedesktop/NetworkManager/AccessPoint/8");
    const QString savedConPath = QStringLiteral("/org/freedesktop/NetworkManager/Settings/7");

    struct MockNmWifiServerThread : QThread
    {
        QString connName;
        QString nmSvc;
        QString devPath;
        QString ap1Path;
        QString ap2Path;
        QString ap3Path;
        QString ap4Path;
        QString ap5Path;
        QString ap6Path;
        QString ap7Path;
        QString ap8Path;
        QString savedConPath;

        QMutex readyMutex;
        QWaitCondition readyCond;
        bool initialized = false;
        bool ready = false;

        MockNmManager *mgr = nullptr;
        MockNmWifiDevice *dev = nullptr;

        void run() override
        {
            QDBusConnection bus =
                QDBusConnection::connectToBus(QDBusConnection::SessionBus, connName);

            MockNmManager mockMgr;
            mockMgr.devices = {QDBusObjectPath(devPath)};

            MockNmSettings mockSettings;
            mockSettings.connections = {QDBusObjectPath(savedConPath)};

            MockNmConnection mockSavedCon;
            mockSavedCon.initialSettings = {
                {QStringLiteral("connection"),
                 QVariantMap{
                     {QStringLiteral("id"), QStringLiteral("ActiveNet")},
                     {QStringLiteral("uuid"), QStringLiteral("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee")},
                     {QStringLiteral("type"), QStringLiteral("802-11-wireless")},
                 }},
                {QStringLiteral("802-11-wireless"),
                 QVariantMap{
                     {QStringLiteral("ssid"), QByteArrayLiteral("ActiveNet")},
                 }},
            };

            MockNmWifiDevice mockDev;
            mockDev.activeAccessPoint = QDBusObjectPath(ap1Path);
            mockDev.accessPoints = {
                QDBusObjectPath(ap1Path),
                QDBusObjectPath(ap2Path),
                QDBusObjectPath(ap3Path),
                QDBusObjectPath(ap4Path),
                QDBusObjectPath(ap5Path),
                QDBusObjectPath(ap6Path),
                QDBusObjectPath(ap7Path),
                QDBusObjectPath(ap8Path),
            };
            new MockNmDeviceAdaptor(&mockDev);
            new MockNmWirelessAdaptor(&mockDev);

            MockNmAccessPoint ap1;
            ap1.apSsid = QByteArrayLiteral("ActiveNet");
            ap1.apStrength = 55;
            ap1.apFlags = 0x1u;
            ap1.apRsnFlags = 0x100u;
            ap1.apHwAddress = QStringLiteral("11:11:11:11:11:01");
            ap1.apFrequency = 5180;

            MockNmAccessPoint ap2;
            ap2.apSsid = QByteArrayLiteral("TestNet");
            ap2.apStrength = 40;
            ap2.apFlags = 0x1u;
            ap2.apRsnFlags = 0x100u;
            ap2.apHwAddress = QStringLiteral("22:22:22:22:22:01");
            ap2.apFrequency = 2412;

            MockNmAccessPoint ap3;
            ap3.apSsid = QByteArrayLiteral("TestNet");
            ap3.apStrength = 88;
            ap3.apFlags = 0x1u;
            ap3.apRsnFlags = 0x400u;
            ap3.apHwAddress = QStringLiteral("22:22:22:22:22:02");
            ap3.apFrequency = 5200;

            MockNmAccessPoint ap4;
            ap4.apSsid = QByteArrayLiteral("OpenCafe");
            ap4.apStrength = 70;
            ap4.apFlags = 0u;
            ap4.apWpaFlags = 0u;
            ap4.apRsnFlags = 0u;
            ap4.apHwAddress = QStringLiteral("33:33:33:33:33:01");
            ap4.apFrequency = 2437;

            MockNmAccessPoint ap5;
            ap5.apSsid = QByteArray();
            ap5.apStrength = 95;
            ap5.apHwAddress = QStringLiteral("44:44:44:44:44:01");

            MockNmAccessPoint ap6;
            ap6.apSsid = QByteArrayLiteral("PskOffice");
            ap6.apStrength = 65;
            ap6.apFlags = 0x1u;
            ap6.apRsnFlags = 0x100u;
            ap6.apHwAddress = QStringLiteral("55:55:55:55:55:01");
            ap6.apFrequency = 5220;

            MockNmAccessPoint ap7;
            ap7.apSsid = QByteArrayLiteral("OweGuest");
            ap7.apStrength = 60;
            ap7.apFlags = 0u;
            ap7.apWpaFlags = 0u;
            ap7.apRsnFlags = 0x800u;
            ap7.apHwAddress = QStringLiteral("66:66:66:66:66:01");
            ap7.apFrequency = 5240;

            MockNmAccessPoint ap8;
            ap8.apSsid = QByteArrayLiteral("Corp8021X");
            ap8.apStrength = 50;
            ap8.apFlags = 0x1u;
            ap8.apWpaFlags = 0u;
            ap8.apRsnFlags = 0x200u;
            ap8.apHwAddress = QStringLiteral("77:77:77:77:77:01");
            ap8.apFrequency = 5260;

            mgr = &mockMgr;
            dev = &mockDev;

            QStringList regObjects;
            bool svcReg = false;
            auto cleanup = qScopeGuard([&]() {
                if (bus.isConnected()) {
                    if (svcReg)
                        bus.unregisterService(nmSvc);
                    for (const QString &p : regObjects)
                        bus.unregisterObject(p);
                }
                mgr = nullptr;
                dev = nullptr;
                bus = QDBusConnection(QString());
                QDBusConnection::disconnectFromBus(connName);
            });

            auto regObj = [&](const QString &path, QObject *obj,
                              QDBusConnection::RegisterOptions opts) -> bool {
                if (!bus.registerObject(path, obj, opts))
                    return false;
                regObjects.append(path);
                return true;
            };

            const bool ok = bus.isConnected()
                && regObj(QStringLiteral("/org/freedesktop/NetworkManager"), &mockMgr,
                          QDBusConnection::ExportAllSlots)
                && regObj(QStringLiteral("/org/freedesktop/NetworkManager/Settings"), &mockSettings,
                          QDBusConnection::ExportAllSlots)
                && regObj(savedConPath, &mockSavedCon, QDBusConnection::ExportAllSlots)
                && regObj(devPath, &mockDev, QDBusConnection::ExportAdaptors)
                && regObj(ap1Path, &ap1, QDBusConnection::ExportAllProperties)
                && regObj(ap2Path, &ap2, QDBusConnection::ExportAllProperties)
                && regObj(ap3Path, &ap3, QDBusConnection::ExportAllProperties)
                && regObj(ap4Path, &ap4, QDBusConnection::ExportAllProperties)
                && regObj(ap5Path, &ap5, QDBusConnection::ExportAllProperties)
                && regObj(ap6Path, &ap6, QDBusConnection::ExportAllProperties)
                && regObj(ap7Path, &ap7, QDBusConnection::ExportAllProperties)
                && regObj(ap8Path, &ap8, QDBusConnection::ExportAllProperties)
                && (svcReg = bus.registerService(nmSvc));

            {
                QMutexLocker lock(&readyMutex);
                ready = ok;
                initialized = true;
                readyCond.wakeAll();
            }

            if (ok)
                exec();
        }
    };

    MockNmWifiServerThread server;
    server.connName =
        QStringLiteral("lerp-mock-nmwifi-p%1").arg(QCoreApplication::applicationPid());
    server.nmSvc = nmSvc;
    server.devPath = devPath;
    server.ap1Path = ap1Path;
    server.ap2Path = ap2Path;
    server.ap3Path = ap3Path;
    server.ap4Path = ap4Path;
    server.ap5Path = ap5Path;
    server.ap6Path = ap6Path;
    server.ap7Path = ap7Path;
    server.ap8Path = ap8Path;
    server.savedConPath = savedConPath;
    server.start();
    auto stopServer = qScopeGuard([&]() {
        server.quit();
        server.wait(3000);
    });

    {
        QMutexLocker lock(&server.readyMutex);
        while (!server.initialized)
            server.readyCond.wait(&server.readyMutex, 3000);
    }
    QVERIFY(server.ready);

    auto readOnServer = [&](auto fn) {
        QMetaObject::invokeMethod(server.mgr, std::move(fn), Qt::BlockingQueuedConnection);
    };

    ScopedEnvVar envNetBus("LERP_NETWORK_BUS", "session");
    ScopedEnvVar envNmSvc("LERP_NM_SERVICE", nmSvc.toUtf8());

    NetworkBridge bridge;
    const QVariantList aps = bridge.wifiAccessPoints();
    QCOMPARE(aps.size(), 6);

    const QVariantMap first = aps.at(0).toMap();
    QCOMPARE(first.value(QStringLiteral("ssid")).toString(), QStringLiteral("ActiveNet"));
    QCOMPARE(first.value(QStringLiteral("active")).toBool(), true);
    QCOMPARE(first.value(QStringLiteral("known")).toBool(), true);
    QCOMPARE(first.value(QStringLiteral("signal")).toInt(), 55);

    const QVariantMap second = aps.at(1).toMap();
    QCOMPARE(second.value(QStringLiteral("ssid")).toString(), QStringLiteral("TestNet"));
    QCOMPARE(second.value(QStringLiteral("active")).toBool(), false);
    QCOMPARE(second.value(QStringLiteral("known")).toBool(), false);
    QCOMPARE(second.value(QStringLiteral("signal")).toInt(), 88);
    QCOMPARE(second.value(QStringLiteral("bssid")).toString(), QStringLiteral("22:22:22:22:22:02"));
    QCOMPARE(second.value(QStringLiteral("apPath")).toString(), ap3Path);
    QCOMPARE(second.value(QStringLiteral("security")).toString(), QStringLiteral("WPA3 Personal"));
    QCOMPARE(second.value(QStringLiteral("secure")).toBool(), true);
    QCOMPARE(second.value(QStringLiteral("owe")).toBool(), false);
    QCOMPARE(second.value(QStringLiteral("frequency")).toInt(), 5200);

    const QVariantMap third = aps.at(2).toMap();
    QCOMPARE(third.value(QStringLiteral("ssid")).toString(), QStringLiteral("OpenCafe"));
    QCOMPARE(third.value(QStringLiteral("signal")).toInt(), 70);
    QCOMPARE(third.value(QStringLiteral("security")).toString(), QStringLiteral("Open"));
    QCOMPARE(third.value(QStringLiteral("secure")).toBool(), false);
    QCOMPARE(third.value(QStringLiteral("owe")).toBool(), false);

    const QVariantMap fourth = aps.at(3).toMap();
    QCOMPARE(fourth.value(QStringLiteral("ssid")).toString(), QStringLiteral("PskOffice"));
    QCOMPARE(fourth.value(QStringLiteral("security")).toString(), QStringLiteral("WPA2 Personal"));
    QCOMPARE(fourth.value(QStringLiteral("secure")).toBool(), true);
    QCOMPARE(fourth.value(QStringLiteral("owe")).toBool(), false);

    const QVariantMap fifth = aps.at(4).toMap();
    QCOMPARE(fifth.value(QStringLiteral("ssid")).toString(), QStringLiteral("OweGuest"));
    QCOMPARE(fifth.value(QStringLiteral("security")).toString(), QStringLiteral("OWE"));
    QCOMPARE(fifth.value(QStringLiteral("secure")).toBool(), false);
    QCOMPARE(fifth.value(QStringLiteral("owe")).toBool(), true);

    const QVariantMap sixth = aps.at(5).toMap();
    QCOMPARE(sixth.value(QStringLiteral("ssid")).toString(), QStringLiteral("Corp8021X"));
    QCOMPARE(sixth.value(QStringLiteral("security")).toString(), QStringLiteral("WPA Enterprise"));
    QCOMPARE(sixth.value(QStringLiteral("secure")).toBool(), true);
    QCOMPARE(sixth.value(QStringLiteral("owe")).toBool(), false);

    QSignalSpy opSpy(&bridge, &NetworkBridge::operationFinished);

    bridge.connectWifi(QString(), QStringLiteral("supersecret123"));
    QCOMPARE(opSpy.count(), 1);
    QCOMPARE(opSpy.at(0).at(1).toBool(), false);
    opSpy.clear();

    bridge.connectWifi(QStringLiteral("PskOffice"), QStringLiteral("short"));
    QCOMPARE(opSpy.count(), 1);
    QCOMPARE(opSpy.at(0).at(1).toBool(), false);
    opSpy.clear();

    bridge.connectWifi(QStringLiteral("Corp8021X"), QStringLiteral("supersecret123"));
    QCOMPARE(opSpy.count(), 1);
    QCOMPARE(opSpy.at(0).at(1).toBool(), false);
    QVERIFY(opSpy.at(0).at(2).toString().contains(QStringLiteral("Enterprise (802.1X)")));
    opSpy.clear();

    bridge.requestWifiScan();
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("requestWifiScan"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), true);
    QCOMPARE(opSpy.at(0).at(2).toString(), QString());
    int scanCalls = 0;
    bool scanPolkit = false;
    readOnServer([&]() {
        scanCalls = server.dev->scanCalls;
        scanPolkit = server.dev->lastScanPolkit;
    });
    QCOMPARE(scanCalls, 1);
    QCOMPARE(scanPolkit, true);

    opSpy.clear();
    readOnServer([&]() {
        server.dev->scanErrorName = QStringLiteral("org.freedesktop.NetworkManager.Device.NotAllowed");
        server.dev->scanErrorMessage =
            QStringLiteral("Scanning not allowed immediately following previous scan");
    });
    bridge.requestWifiScan();
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("requestWifiScan"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), true);
    QCOMPARE(opSpy.at(0).at(2).toString(), QString());

    opSpy.clear();
    readOnServer([&]() {
        server.dev->scanErrorName = QStringLiteral("org.freedesktop.NetworkManager.Device.NotAllowed");
        server.dev->scanErrorMessage = QStringLiteral("Scanning not allowed while unavailable");
    });
    bridge.requestWifiScan();
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("requestWifiScan"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), false);
    readOnServer([&]() {
        server.dev->scanErrorName.clear();
        server.dev->scanErrorMessage.clear();
    });

    opSpy.clear();
    const QString utf8SaePass = QStringLiteral("p\u00E4ss-\u65E5\u672C\u8A9E");
    bridge.connectWifi(QStringLiteral("TestNet"), utf8SaePass);
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("connectWifi"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), true);
    QCOMPARE(opSpy.at(0).at(2).toString(), QString());

    int addCalls = 0;
    bool addPolkit = false;
    QString addDev;
    QString addAp;
    QMap<QString, QVariantMap> addSettings;
    readOnServer([&]() {
        addCalls = server.mgr->addAndActivateCalls;
        addPolkit = server.mgr->lastAddAndActivatePolkit;
        addDev = server.mgr->lastDevicePath;
        addAp = server.mgr->lastSpecificObject;
        addSettings = server.mgr->lastAddedSettings;
    });
    QCOMPARE(addCalls, 1);
    QCOMPARE(addPolkit, true);
    QCOMPARE(addDev, devPath);
    QCOMPARE(addAp, ap3Path);

    const QVariantMap conSec = addSettings.value(QStringLiteral("connection"));
    QCOMPARE(conSec.value(QStringLiteral("id")).toString(), QStringLiteral("TestNet"));
    QCOMPARE(conSec.value(QStringLiteral("type")).toString(), QStringLiteral("802-11-wireless"));
    QCOMPARE(conSec.value(QStringLiteral("autoconnect")).toBool(), true);

    const QVariantMap wlSec = addSettings.value(QStringLiteral("802-11-wireless"));
    QCOMPARE(wlSec.value(QStringLiteral("ssid")).toByteArray(), QByteArrayLiteral("TestNet"));
    QCOMPARE(wlSec.value(QStringLiteral("mode")).toString(), QStringLiteral("infrastructure"));

    const QVariantMap secSec = addSettings.value(QStringLiteral("802-11-wireless-security"));
    QCOMPARE(secSec.value(QStringLiteral("key-mgmt")).toString(), QStringLiteral("sae"));
    QCOMPARE(secSec.value(QStringLiteral("psk")).toString(), utf8SaePass);

    opSpy.clear();
    bridge.connectWifi(QStringLiteral("OweGuest"));
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("connectWifi"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), true);
    readOnServer([&]() {
        addAp = server.mgr->lastSpecificObject;
        addSettings = server.mgr->lastAddedSettings;
    });
    QCOMPARE(addAp, ap7Path);
    QCOMPARE(addSettings.value(QStringLiteral("802-11-wireless-security"))
                 .value(QStringLiteral("key-mgmt"))
                 .toString(),
             QStringLiteral("owe"));
}

void TestSystem::imeBridgeAndProcessTerminate()
{
    QVERIFY(ImeBridge::isValidImName(QStringLiteral("keyboard-us")));
    QVERIFY(ImeBridge::isValidImName(QStringLiteral("mozc")));
    QVERIFY(ImeBridge::isValidImName(QStringLiteral("pinyin")));
    QVERIFY(!ImeBridge::isValidImName(QString()));
    QVERIFY(!ImeBridge::isValidImName(QStringLiteral("   ")));
    QVERIFY(!ImeBridge::isValidImName(QString(129, QLatin1Char('a'))));
    QVERIFY(!ImeBridge::isValidImName(QStringLiteral("mozc\n")));
    QVERIFY(!ImeBridge::isValidImName(QStringLiteral("mozc\x01")));

    ProcessInfo procInfo;
    QCOMPARE(procInfo.terminatePid(0, false), false);
    QCOMPARE(procInfo.terminatePid(-1, false), false);
    QCOMPARE(procInfo.terminatePid(1, false), false);
    QCOMPARE(procInfo.terminatePid(static_cast<qint64>(::getpid()), false), false);
    QCOMPARE(procInfo.terminatePid(static_cast<qint64>(::getpid()), true), false);

    {
        QProcess sleeperTerm;
        auto cleanupTerm = qScopeGuard([&]() {
            if (sleeperTerm.state() != QProcess::NotRunning) {
                sleeperTerm.kill();
                sleeperTerm.waitForFinished(1000);
            }
        });
        sleeperTerm.start(QStringLiteral("sleep"), {QStringLiteral("30")});
        QVERIFY(sleeperTerm.waitForStarted(2000));
        const qint64 pidTerm = sleeperTerm.processId();
        QVERIFY(pidTerm > 1);
        QVERIFY(procInfo.terminatePid(pidTerm, false));
        QVERIFY(sleeperTerm.waitForFinished(3000));
        QCOMPARE(sleeperTerm.exitStatus(), QProcess::CrashExit);
    }

    {
        QProcess sleeperKill;
        auto cleanupKill = qScopeGuard([&]() {
            if (sleeperKill.state() != QProcess::NotRunning) {
                sleeperKill.kill();
                sleeperKill.waitForFinished(1000);
            }
        });
        sleeperKill.start(QStringLiteral("sleep"), {QStringLiteral("30")});
        QVERIFY(sleeperKill.waitForStarted(2000));
        const qint64 pidKill = sleeperKill.processId();
        QVERIFY(pidKill > 1);
        QVERIFY(procInfo.terminatePid(pidKill, true));
        QVERIFY(sleeperKill.waitForFinished(3000));
        QCOMPARE(sleeperKill.exitStatus(), QProcess::CrashExit);
    }

    SystemInfo sysInfo;
    QCOMPARE(sysInfo.setDefaultAudioNode(QStringLiteral("bad sink"), false), false);
    QCOMPARE(sysInfo.setDefaultAudioNode(QStringLiteral("foo\"bar"), false), false);
    QCOMPARE(sysInfo.setDefaultAudioNode(QString(), false), false);
    QCOMPARE(sysInfo.setDefaultAudioNode(QStringLiteral("bad\nsink"), true), false);

    if (!QDBusConnection::sessionBus().isConnected())
        QSKIP("session D-Bus is unavailable");

    const QString imeSvc =
        QStringLiteral("org.lerp.test.p%1.fcitx5").arg(QCoreApplication::applicationPid());

    struct MockImeServerThread : QThread
    {
        QString connName;
        QString serviceName;

        QMutex readyMutex;
        QWaitCondition readyCond;
        bool initialized = false;
        bool ready = false;

        MockFcitxController *controller = nullptr;

        void run() override
        {
            QDBusConnection bus =
                QDBusConnection::connectToBus(QDBusConnection::SessionBus, connName);
            MockFcitxController mockCtrl;
            controller = &mockCtrl;

            bool objReg = false;
            bool svcReg = false;
            auto cleanup = qScopeGuard([&]() {
                if (bus.isConnected()) {
                    if (svcReg)
                        bus.unregisterService(serviceName);
                    if (objReg)
                        bus.unregisterObject(QStringLiteral("/controller"));
                }
                controller = nullptr;
                bus = QDBusConnection(QString());
                QDBusConnection::disconnectFromBus(connName);
            });

            const bool ok = bus.isConnected()
                && (objReg = bus.registerObject(QStringLiteral("/controller"), &mockCtrl,
                                                QDBusConnection::ExportAllSlots))
                && (svcReg = bus.registerService(serviceName));

            {
                QMutexLocker lock(&readyMutex);
                ready = ok;
                initialized = true;
                readyCond.wakeAll();
            }

            if (ok)
                exec();
        }
    };

    MockImeServerThread server;
    server.connName =
        QStringLiteral("lerp-mock-ime-p%1").arg(QCoreApplication::applicationPid());
    server.serviceName = imeSvc;
    server.start();
    auto stopServer = qScopeGuard([&]() {
        server.quit();
        server.wait(3000);
    });

    {
        QMutexLocker lock(&server.readyMutex);
        while (!server.initialized)
            server.readyCond.wait(&server.readyMutex, 3000);
    }
    QVERIFY(server.ready);

    auto readOnServer = [&](auto fn) {
        QMetaObject::invokeMethod(server.controller, std::move(fn), Qt::BlockingQueuedConnection);
    };

    ScopedEnvVar envIme("LERP_IME_SERVICE", imeSvc.toUtf8());

    ImeBridge ime;
    QSignalSpy availSpy(&ime, &ImeBridge::availableChanged);
    QSignalSpy imSpy(&ime, &ImeBridge::currentImChanged);

    ime.start();
    QTRY_COMPARE_WITH_TIMEOUT(ime.available(), true, 2000);
    QTRY_COMPARE_WITH_TIMEOUT(ime.currentIm(), QStringLiteral("keyboard-us"), 2000);
    QVERIFY(availSpy.count() >= 1);
    QVERIFY(imSpy.count() >= 1);

    ime.toggle();
    QTRY_COMPARE_WITH_TIMEOUT(ime.currentIm(), QStringLiteral("mozc"), 2000);
    int toggleCalls = 0;
    readOnServer([&]() { toggleCalls = server.controller->toggleCalls; });
    QCOMPARE(toggleCalls, 1);

    ime.setCurrentIm(QStringLiteral("pinyin"));
    QTRY_COMPARE_WITH_TIMEOUT(ime.currentIm(), QStringLiteral("pinyin"), 2000);
    int setCalls = 0;
    QString lastSetIm;
    readOnServer([&]() {
        setCalls = server.controller->setCalls;
        lastSetIm = server.controller->lastSetIm;
    });
    QCOMPARE(setCalls, 1);
    QCOMPARE(lastSetIm, QStringLiteral("pinyin"));

    ime.setCurrentIm(QStringLiteral("bad\nim"));
    QTest::qWait(50);
    readOnServer([&]() { setCalls = server.controller->setCalls; });
    QCOMPARE(setCalls, 1);
}

void TestSystem::securityBridgeHelpersAndMockDBus()
{
    // parseSecureBootBytes
    QCOMPARE(SecurityBridge::parseSecureBootBytes(QByteArray("\0\0\0\0\x01", 5)),
             QStringLiteral("enabled"));
    QCOMPARE(SecurityBridge::parseSecureBootBytes(QByteArray("\x06\0\0\0\x01", 5)),
             QStringLiteral("enabled"));
    QCOMPARE(SecurityBridge::parseSecureBootBytes(QByteArray("\0\0\0\0\0", 5)),
             QStringLiteral("disabled"));
    QCOMPARE(SecurityBridge::parseSecureBootBytes(QByteArray()),
             QStringLiteral("unknown"));
    QCOMPARE(SecurityBridge::parseSecureBootBytes(QByteArray("\0\0\0\0", 4)),
             QStringLiteral("unknown"));
    QCOMPARE(SecurityBridge::parseSecureBootBytes(QByteArray("\0\0\0\0\x02", 5)),
             QStringLiteral("unknown"));
    QCOMPARE(SecurityBridge::parseSecureBootBytes(QByteArray("\0\0\0\0\xff", 5)),
             QStringLiteral("unknown"));

    // parseUfwConf
    {
        const QVariantMap parsed = SecurityBridge::parseUfwConf(QStringLiteral(
            "# /etc/ufw/ufw.conf\n"
            "# ENABLED=no\n"
            "ENABLED=yes\n"
            "LOGLEVEL=low\n"));
        QCOMPARE(parsed.value(QStringLiteral("enabled")).toBool(), true);
        QCOMPARE(parsed.value(QStringLiteral("logLevel")).toString(), QStringLiteral("low"));
        QCOMPARE(parsed.value(QStringLiteral("logging")).toBool(), true);
    }
    {
        const QVariantMap parsed = SecurityBridge::parseUfwConf(QStringLiteral(
            "ENABLED=\"no\" # disabled\n"
            "LOGLEVEL='off' # quiet\n"));
        QCOMPARE(parsed.value(QStringLiteral("enabled")).toBool(), false);
        QCOMPARE(parsed.value(QStringLiteral("logLevel")).toString(), QStringLiteral("off"));
        QCOMPARE(parsed.value(QStringLiteral("logging")).toBool(), false);
    }
    {
        const QVariantMap parsed = SecurityBridge::parseUfwConf(QStringLiteral(
            "ENABLED = \"YES\" # inline comment\n"
            "LOGLEVEL = 'medium' # inline comment\n"));
        QCOMPARE(parsed.value(QStringLiteral("enabled")).toBool(), true);
        QCOMPARE(parsed.value(QStringLiteral("logLevel")).toString(), QStringLiteral("medium"));
        QCOMPARE(parsed.value(QStringLiteral("logging")).toBool(), true);
    }

    // parseDefaultUfw
    QCOMPARE(SecurityBridge::parseDefaultUfw(QStringLiteral(
                 "# default policy\nDEFAULT_INPUT_POLICY=\"ACCEPT\"\n")),
             false);
    QCOMPARE(SecurityBridge::parseDefaultUfw(QStringLiteral(
                 "DEFAULT_INPUT_POLICY=\"DROP\"\n")),
             true);
    QCOMPARE(SecurityBridge::parseDefaultUfw(QStringLiteral(
                 "DEFAULT_INPUT_POLICY='REJECT' # strict\n")),
             true);
    QCOMPARE(SecurityBridge::parseDefaultUfw(QStringLiteral(
                 "# DEFAULT_INPUT_POLICY=\"ACCEPT\"\n")),
             true);

    // parseUfwBeforeRules
    QCOMPARE(SecurityBridge::parseUfwBeforeRules(QStringLiteral(
                 "# ok icmp codes for INPUT\n"
                 "-A ufw-before-input -p icmp --icmp-type echo-request -j DROP\n")),
             true);
    QCOMPARE(SecurityBridge::parseUfwBeforeRules(QStringLiteral(
                 "-A ufw-before-input -p icmp --icmp-type echo-request -j ACCEPT\n")),
             false);
    QCOMPARE(SecurityBridge::parseUfwBeforeRules(QStringLiteral(
                 "# -A ufw-before-input -p icmp --icmp-type echo-request -j DROP\n")),
             false);

    // scanPamForFprintd
    {
        QTemporaryDir pamDir;
        QTemporaryDir outsideDir;
        QVERIFY(pamDir.isValid());
        QVERIFY(outsideDir.isValid());

        // Commented-only file must not match.
        QVERIFY(writeBytes(pamDir.filePath(QStringLiteral("system-auth")),
                           "# auth sufficient pam_fprintd.so\n"
                           "auth required pam_unix.so # pam_fprintd.so\n"));
        QCOMPARE(SecurityBridge::scanPamForFprintd(pamDir.path()), false);

        // Symlink pointing outside pamDir must be rejected (AT_SYMLINK_NOFOLLOW / O_NOFOLLOW).
        const QString outsideFile = outsideDir.filePath(QStringLiteral("evil-pam"));
        QVERIFY(writeBytes(outsideFile, "auth sufficient pam_fprintd.so\n"));
        QVERIFY(QFile::link(outsideFile, pamDir.filePath(QStringLiteral("symlinked-auth"))));
        QCOMPARE(SecurityBridge::scanPamForFprintd(pamDir.path()), false);

        // Regular file with uncommented pam_fprintd.so must match.
        QVERIFY(writeBytes(pamDir.filePath(QStringLiteral("login")),
                           "auth sufficient pam_fprintd.so\n"));
        QCOMPARE(SecurityBridge::scanPamForFprintd(pamDir.path()), true);
    }

    // mapPortalCategory (all 7 categories + audio alias + unknowns)
    QCOMPARE(SecurityBridge::mapPortalCategory(QStringLiteral("location"), QStringLiteral("location")),
             QStringLiteral("location"));
    QCOMPARE(SecurityBridge::mapPortalCategory(QStringLiteral("devices"), QStringLiteral("camera")),
             QStringLiteral("camera"));
    QCOMPARE(SecurityBridge::mapPortalCategory(QStringLiteral("devices"), QStringLiteral("microphone")),
             QStringLiteral("microphone"));
    QCOMPARE(SecurityBridge::mapPortalCategory(QStringLiteral("devices"), QStringLiteral("audio")),
             QStringLiteral("microphone"));
    QCOMPARE(SecurityBridge::mapPortalCategory(QStringLiteral("screencast"), QStringLiteral("screencast")),
             QStringLiteral("screencast"));
    QCOMPARE(SecurityBridge::mapPortalCategory(QStringLiteral("documents"), QStringLiteral("doc1")),
             QStringLiteral("files"));
    QCOMPARE(SecurityBridge::mapPortalCategory(QStringLiteral("background"), QStringLiteral("background")),
             QStringLiteral("background"));
    QCOMPARE(SecurityBridge::mapPortalCategory(QStringLiteral("notifications"), QStringLiteral("notifications")),
             QStringLiteral("notifications"));
    QCOMPARE(SecurityBridge::mapPortalCategory(QStringLiteral("devices"), QStringLiteral("speakers")),
             QString());
    QCOMPARE(SecurityBridge::mapPortalCategory(QStringLiteral("unknown"), QStringLiteral("foo")),
             QString());

    // privacyInfo(), firewallStatus(), fingerprintInfo() with filesystem overrides
    QTemporaryDir efiDir;
    QTemporaryDir etcDir;
    QTemporaryDir pamDir;
    QVERIFY(efiDir.isValid());
    QVERIFY(etcDir.isValid());
    QVERIFY(pamDir.isValid());

    QVERIFY(writeBytes(
        efiDir.filePath(QStringLiteral("SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c")),
        QByteArray("\x06\0\0\0\x01", 5)));
    QVERIFY(QDir().mkpath(etcDir.filePath(QStringLiteral("ufw"))));
    QVERIFY(QDir().mkpath(etcDir.filePath(QStringLiteral("default"))));
    QVERIFY(writeBytes(etcDir.filePath(QStringLiteral("ufw/ufw.conf")),
                       "ENABLED=yes\nLOGLEVEL=medium\n"));
    QVERIFY(writeBytes(etcDir.filePath(QStringLiteral("default/ufw")),
                       "DEFAULT_INPUT_POLICY=\"DROP\"\n"));
    QVERIFY(writeBytes(etcDir.filePath(QStringLiteral("ufw/before.rules")),
                       "-A ufw-before-input -p icmp --icmp-type echo-request -j DROP\n"));
    QVERIFY(writeBytes(pamDir.filePath(QStringLiteral("sudo")),
                       "auth sufficient pam_fprintd.so\n"));

    ScopedEnvVar envSecBus("LERP_SECURITY_BUS", "session");
    ScopedEnvVar envEfi("LERP_EFIVARS_ROOT", efiDir.path().toUtf8());
    ScopedEnvVar envEtc("LERP_ETC_ROOT", etcDir.path().toUtf8());
    ScopedEnvVar envPam("LERP_PAM_DIR", pamDir.path().toUtf8());

    SecurityBridge bridge;
    {
        const QVariantMap fw = bridge.firewallStatus();
        QCOMPARE(fw.value(QStringLiteral("backend")).toString(), QStringLiteral("ufw"));
        QCOMPARE(fw.value(QStringLiteral("active")).toBool(), true);
        QCOMPARE(fw.value(QStringLiteral("blockAll")).toBool(), true);
        QCOMPARE(fw.value(QStringLiteral("stealth")).toBool(), true);
        QCOMPARE(fw.value(QStringLiteral("logging")).toBool(), true);
        QCOMPARE(fw.value(QStringLiteral("loggingLevel")).toString(), QStringLiteral("medium"));

        const QVariantMap fp = bridge.fingerprintInfo();
        QCOMPARE(fp.value(QStringLiteral("pamEnabled")).toBool(), true);
    }

    // Mock session-bus D-Bus test for org.freedesktop.impl.portal.PermissionStore
    if (!QDBusConnection::sessionBus().isConnected())
        QSKIP("session D-Bus is unavailable");

    qDBusRegisterMetaType<TestPermissionMap>();

    struct MockPermissionStoreThread : QThread
    {
        QString connName;
        QMap<QString, QMap<QString, TestPermissionMap>> initialStore;

        QMutex readyMutex;
        QWaitCondition readyCond;
        bool initialized = false;
        bool ready = false;

        MockPermissionStore *permStore = nullptr;

        void run() override
        {
            QDBusConnection bus =
                QDBusConnection::connectToBus(QDBusConnection::SessionBus, connName);
            MockPermissionStore mock;
            mock.store = initialStore;
            permStore = &mock;

            const QString serviceName =
                QStringLiteral("org.freedesktop.impl.portal.PermissionStore");
            const QString objectPath =
                QStringLiteral("/org/freedesktop/impl/portal/PermissionStore");

            bool objReg = false;
            bool svcReg = false;
            auto cleanup = qScopeGuard([&]() {
                if (bus.isConnected()) {
                    if (svcReg)
                        bus.unregisterService(serviceName);
                    if (objReg)
                        bus.unregisterObject(objectPath);
                }
                permStore = nullptr;
                bus = QDBusConnection(QString());
                QDBusConnection::disconnectFromBus(connName);
            });

            const bool ok = bus.isConnected()
                && (objReg = bus.registerObject(objectPath, &mock,
                                                QDBusConnection::ExportAllSlots))
                && (svcReg = bus.registerService(serviceName));

            {
                QMutexLocker lock(&readyMutex);
                ready = ok;
                initialized = true;
                readyCond.wakeAll();
            }

            if (ok)
                exec();
        }
    };

    MockPermissionStoreThread server;
    server.connName =
        QStringLiteral("lerp-mock-permstore-p%1").arg(QCoreApplication::applicationPid());
    server.initialStore[QStringLiteral("devices")][QStringLiteral("camera")][QStringLiteral("org.mozilla.firefox")] =
        {QStringLiteral("yes")};
    server.initialStore[QStringLiteral("devices")][QStringLiteral("microphone")][QStringLiteral("com.obsproject.Studio")] =
        {QStringLiteral("yes")};
    server.initialStore[QStringLiteral("devices")][QStringLiteral("speakers")][QStringLiteral("ignored.App")] =
        {QStringLiteral("yes")};
    server.initialStore[QStringLiteral("location")][QStringLiteral("location")][QStringLiteral("org.gnome.Maps")] =
        {QStringLiteral("EXACT"), QStringLiteral("0")};
    server.start();
    auto stopServer = qScopeGuard([&]() {
        server.quit();
        server.wait(3000);
    });

    {
        QMutexLocker lock(&server.readyMutex);
        while (!server.initialized)
            server.readyCond.wait(&server.readyMutex, 3000);
    }
    QVERIFY(server.ready);

    auto readOnServer = [&](auto fn) {
        QMetaObject::invokeMethod(server.permStore, std::move(fn), Qt::BlockingQueuedConnection);
    };

    const QVariantMap priv = bridge.privacyInfo();
    QCOMPARE(priv.value(QStringLiteral("portalAvailable")).toBool(), true);
    QCOMPARE(priv.value(QStringLiteral("sbState")).toString(), QStringLiteral("enabled"));
    QCOMPARE(priv.value(QStringLiteral("fwBackend")).toString(), QStringLiteral("ufw"));
    QCOMPARE(priv.value(QStringLiteral("fwActive")).toBool(), true);

    const QVariantList perms = priv.value(QStringLiteral("permissions")).toList();
    QCOMPARE(perms.size(), 3);

    auto findPerm = [&](const QString &appId) -> QVariantMap {
        for (const QVariant &v : perms) {
            const QVariantMap m = v.toMap();
            if (m.value(QStringLiteral("appId")).toString() == appId)
                return m;
        }
        return {};
    };

    const QVariantMap mapsPerm = findPerm(QStringLiteral("org.gnome.Maps"));
    QCOMPARE(mapsPerm.value(QStringLiteral("category")).toString(), QStringLiteral("location"));
    QCOMPARE(mapsPerm.value(QStringLiteral("table")).toString(), QStringLiteral("location"));
    QCOMPARE(mapsPerm.value(QStringLiteral("permId")).toString(), QStringLiteral("location"));
    QCOMPARE(mapsPerm.value(QStringLiteral("perms")).toString(), QStringLiteral("EXACT, 0"));

    const QVariantMap ffPerm = findPerm(QStringLiteral("org.mozilla.firefox"));
    QCOMPARE(ffPerm.value(QStringLiteral("category")).toString(), QStringLiteral("camera"));
    QCOMPARE(ffPerm.value(QStringLiteral("table")).toString(), QStringLiteral("devices"));
    QCOMPARE(ffPerm.value(QStringLiteral("permId")).toString(), QStringLiteral("camera"));
    QCOMPARE(ffPerm.value(QStringLiteral("perms")).toString(), QStringLiteral("yes"));

    const QVariantMap obsPerm = findPerm(QStringLiteral("com.obsproject.Studio"));
    QCOMPARE(obsPerm.value(QStringLiteral("category")).toString(), QStringLiteral("microphone"));
    QCOMPARE(obsPerm.value(QStringLiteral("table")).toString(), QStringLiteral("devices"));
    QCOMPARE(obsPerm.value(QStringLiteral("permId")).toString(), QStringLiteral("microphone"));
    QCOMPARE(obsPerm.value(QStringLiteral("perms")).toString(), QStringLiteral("yes"));

    QSignalSpy opSpy(&bridge, &SecurityBridge::operationFinished);
    QSignalSpy privSpy(&bridge, &SecurityBridge::privacyChanged);

    // Invalid params rejected synchronously.
    bridge.revokePortalPermission(QString(), QStringLiteral("camera"),
                                  QStringLiteral("org.mozilla.firefox"));
    QCOMPARE(opSpy.count(), 1);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("revokePortalPermission"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), false);
    opSpy.clear();

    // Valid async DeletePermission call.
    bridge.revokePortalPermission(QStringLiteral("devices"), QStringLiteral("camera"),
                                  QStringLiteral("org.mozilla.firefox"));
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("revokePortalPermission"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), true);
    QCOMPARE(opSpy.at(0).at(2).toString(), QString());
    QCOMPARE(privSpy.count(), 1);

    int deleteCalls = 0;
    QString delTable, delId, delApp;
    readOnServer([&]() {
        deleteCalls = server.permStore->deleteCalls;
        delTable = server.permStore->lastDeletedTable;
        delId = server.permStore->lastDeletedId;
        delApp = server.permStore->lastDeletedApp;
    });
    QCOMPARE(deleteCalls, 1);
    QCOMPARE(delTable, QStringLiteral("devices"));
    QCOMPARE(delId, QStringLiteral("camera"));
    QCOMPARE(delApp, QStringLiteral("org.mozilla.firefox"));

    // Verify revoked entry is gone on subsequent privacyInfo().
    const QVariantList afterPerms =
        bridge.privacyInfo().value(QStringLiteral("permissions")).toList();
    QCOMPARE(afterPerms.size(), 2);
}

void TestSystem::powerBridgeHelpersAndMockDBus()
{
    // isValidPowerProfile
    QVERIFY(PowerBridge::isValidPowerProfile(QStringLiteral("power-saver")));
    QVERIFY(PowerBridge::isValidPowerProfile(QStringLiteral("balanced")));
    QVERIFY(PowerBridge::isValidPowerProfile(QStringLiteral("performance")));
    QVERIFY(!PowerBridge::isValidPowerProfile(QString()));
    QVERIFY(!PowerBridge::isValidPowerProfile(QStringLiteral("turbo")));
    QVERIFY(!PowerBridge::isValidPowerProfile(QStringLiteral("Balanced")));
    QVERIFY(!PowerBridge::isValidPowerProfile(QStringLiteral("power-saver\n")));

    // parseSysfsBattery: empty dir
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QVariantMap info = PowerBridge::parseSysfsBattery(root.path());
        QCOMPARE(info.value(QStringLiteral("present")).toBool(), false);
        QCOMPARE(info.value(QStringLiteral("ac")).toBool(), false);
        QVERIFY(info.value(QStringLiteral("history")).toList().isEmpty());
    }

    // parseSysfsBattery: AC-only + scope=Device skipped + present=0 skipped
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());

        QVERIFY(makeDevice(root.path(), QStringLiteral("AC0")));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("AC0"), QStringLiteral("type"), "Mains\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("AC0"), QStringLiteral("online"), "1\n"));

        QVERIFY(makeDevice(root.path(), QStringLiteral("BAT0_absent")));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0_absent"), QStringLiteral("type"), "Battery\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0_absent"), QStringLiteral("present"), "0\n"));

        QVERIFY(makeDevice(root.path(), QStringLiteral("hidpp_battery_0")));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("hidpp_battery_0"), QStringLiteral("type"), "Battery\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("hidpp_battery_0"), QStringLiteral("scope"), "Device\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("hidpp_battery_0"), QStringLiteral("present"), "1\n"));

        const QVariantMap info = PowerBridge::parseSysfsBattery(root.path());
        QCOMPARE(info.value(QStringLiteral("present")).toBool(), false);
        QCOMPARE(info.value(QStringLiteral("ac")).toBool(), true);
    }

    // parseSysfsBattery: energy_full/energy_full_design health math + charge_control_end_threshold
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());

        QVERIFY(makeDevice(root.path(), QStringLiteral("AC")));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("AC"), QStringLiteral("type"), "Mains\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("AC"), QStringLiteral("online"), "0\n"));

        QVERIFY(makeDevice(root.path(), QStringLiteral("BAT0")));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0"), QStringLiteral("type"), "Battery\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0"), QStringLiteral("present"), "1\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0"), QStringLiteral("capacity"), "67\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0"), QStringLiteral("status"), "Discharging\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0"), QStringLiteral("technology"), "Li-ion\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0"), QStringLiteral("cycle_count"), "142\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0"), QStringLiteral("energy_full"), "40000000\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0"), QStringLiteral("energy_full_design"), "50000000\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0"),
                               QStringLiteral("charge_control_end_threshold"), "80\n"));

        const QVariantMap info = PowerBridge::parseSysfsBattery(root.path());
        QCOMPARE(info.value(QStringLiteral("present")).toBool(), true);
        QCOMPARE(info.value(QStringLiteral("ac")).toBool(), false);
        QCOMPARE(info.value(QStringLiteral("name")).toString(), QStringLiteral("BAT0"));
        QCOMPARE(info.value(QStringLiteral("device")).toString(),
                 QStringLiteral("/org/freedesktop/UPower/devices/battery_BAT0"));
        QCOMPARE(info.value(QStringLiteral("percent")).toInt(), 67);
        QCOMPARE(info.value(QStringLiteral("status")).toString(), QStringLiteral("Discharging"));
        QCOMPARE(info.value(QStringLiteral("technology")).toString(), QStringLiteral("Li-ion"));
        QCOMPARE(info.value(QStringLiteral("cycles")).toString(), QStringLiteral("142"));
        QCOMPARE(info.value(QStringLiteral("health")).toInt(), 80);
        QCOMPARE(info.value(QStringLiteral("limit")).toInt(), 80);
        QCOMPARE(info.value(QStringLiteral("limitPath")).toString(),
                 QDir::cleanPath(root.path()) + QStringLiteral("/BAT0/charge_control_end_threshold"));
    }

    // parseSysfsBattery: charge_full/charge_full_design fallback
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QVERIFY(makeDevice(root.path(), QStringLiteral("BAT1")));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT1"), QStringLiteral("type"), "Battery\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT1"), QStringLiteral("present"), "1\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT1"), QStringLiteral("capacity"), "95\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT1"), QStringLiteral("status"), "Charging\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT1"), QStringLiteral("charge_full"), "4500000\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT1"), QStringLiteral("charge_full_design"), "5000000\n"));

        const QVariantMap info = PowerBridge::parseSysfsBattery(root.path());
        QCOMPARE(info.value(QStringLiteral("present")).toBool(), true);
        QCOMPARE(info.value(QStringLiteral("name")).toString(), QStringLiteral("BAT1"));
        QCOMPARE(info.value(QStringLiteral("health")).toInt(), 90);
        QCOMPARE(info.value(QStringLiteral("limit")).toInt(), -1);
        QCOMPARE(info.value(QStringLiteral("limitPath")).toString(), QString());
    }

    // isValidChargeLimitPath: accepts valid regular file under test root, rejects symlinks,
    // traversal, and wrong filenames
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        ScopedEnvVar envRoot("LERP_POWER_SUPPLY_ROOT", root.path().toUtf8());

        QVERIFY(makeDevice(root.path(), QStringLiteral("BAT0")));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0"),
                               QStringLiteral("charge_control_end_threshold"), "80\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0"),
                               QStringLiteral("charge_stop_threshold"), "80\n"));
        QVERIFY(writeAttribute(root.path(), QStringLiteral("BAT0"),
                               QStringLiteral("capacity"), "67\n"));

        const QString cleanRoot = QDir::cleanPath(root.path());
        const QString validEnd = cleanRoot + QStringLiteral("/BAT0/charge_control_end_threshold");
        const QString validStop = cleanRoot + QStringLiteral("/BAT0/charge_stop_threshold");
        QVERIFY(PowerBridge::isValidChargeLimitPath(validEnd));
        QVERIFY(PowerBridge::isValidChargeLimitPath(validStop));

        // Wrong filenames
        QVERIFY(!PowerBridge::isValidChargeLimitPath(cleanRoot + QStringLiteral("/BAT0/capacity")));
        QVERIFY(!PowerBridge::isValidChargeLimitPath(
            cleanRoot + QStringLiteral("/BAT0/charge_control_start_threshold")));

        // Traversal and non-clean / relative paths
        QVERIFY(!PowerBridge::isValidChargeLimitPath(
            cleanRoot + QStringLiteral("/BAT0/../BAT0/charge_control_end_threshold")));
        QVERIFY(!PowerBridge::isValidChargeLimitPath(
            cleanRoot + QStringLiteral("/../charge_control_end_threshold")));
        QVERIFY(!PowerBridge::isValidChargeLimitPath(
            QStringLiteral("BAT0/charge_control_end_threshold")));
        QVERIFY(!PowerBridge::isValidChargeLimitPath(QString()));

        // Symlink rejected (lstat checks S_ISREG)
        QVERIFY(makeDevice(root.path(), QStringLiteral("BAT1")));
        const QString symlinkPath = cleanRoot + QStringLiteral("/BAT1/charge_control_end_threshold");
        QCOMPARE(::symlink(QFile::encodeName(validEnd).constData(),
                           QFile::encodeName(symlinkPath).constData()),
                 0);
        QVERIFY(!PowerBridge::isValidChargeLimitPath(symlinkPath));

        // Missing file rejected
        QVERIFY(!PowerBridge::isValidChargeLimitPath(
            cleanRoot + QStringLiteral("/BAT1/charge_stop_threshold")));
    }

    // Mock session-bus D-Bus test for UPower.PowerProfiles + UPower.Device.GetHistory
    if (!QDBusConnection::sessionBus().isConnected())
        QSKIP("session D-Bus is unavailable");

    qDBusRegisterMetaType<TestPowerProfileList>();
    qDBusRegisterMetaType<TestUPowerHistoryItem>();
    qDBusRegisterMetaType<QList<TestUPowerHistoryItem>>();

    struct MockPowerServerThread : QThread
    {
        QString connName;
        QList<TestUPowerHistoryItem> history;

        QMutex readyMutex;
        QWaitCondition readyCond;
        bool initialized = false;
        bool ready = false;

        MockPowerProfiles *profiles = nullptr;
        MockUPowerDevice *device = nullptr;

        void run() override
        {
            QDBusConnection bus =
                QDBusConnection::connectToBus(QDBusConnection::SessionBus, connName);
            MockPowerProfiles mockProfiles;
            MockUPowerDevice mockDevice;
            mockDevice.historyItems = history;

            profiles = &mockProfiles;
            device = &mockDevice;

            const QString profilesSvc = QStringLiteral("org.freedesktop.UPower.PowerProfiles");
            const QString profilesPath = QStringLiteral("/org/freedesktop/UPower/PowerProfiles");
            const QString upowerSvc = QStringLiteral("org.freedesktop.UPower");
            const QString batPath = QStringLiteral("/org/freedesktop/UPower/devices/battery_BAT0");

            QStringList regObjects;
            QStringList regServices;
            auto cleanup = qScopeGuard([&]() {
                if (bus.isConnected()) {
                    for (const QString &s : regServices)
                        bus.unregisterService(s);
                    for (const QString &p : regObjects)
                        bus.unregisterObject(p);
                }
                profiles = nullptr;
                device = nullptr;
                bus = QDBusConnection(QString());
                QDBusConnection::disconnectFromBus(connName);
            });

            auto regObj = [&](const QString &p, QObject *obj,
                              QDBusConnection::RegisterOptions opts) -> bool {
                if (!bus.registerObject(p, obj, opts))
                    return false;
                regObjects.append(p);
                return true;
            };
            auto regSvc = [&](const QString &s) -> bool {
                if (!bus.registerService(s))
                    return false;
                regServices.append(s);
                return true;
            };

            const bool ok = bus.isConnected()
                && regObj(profilesPath, &mockProfiles, QDBusConnection::ExportAllProperties)
                && regObj(batPath, &mockDevice,
                          QDBusConnection::ExportAllSlots | QDBusConnection::ExportAllProperties)
                && regSvc(profilesSvc)
                && regSvc(upowerSvc);

            {
                QMutexLocker lock(&readyMutex);
                ready = ok;
                initialized = true;
                readyCond.wakeAll();
            }

            if (ok)
                exec();
        }
    };

    MockPowerServerThread server;
    server.connName =
        QStringLiteral("lerp-mock-power-p%1").arg(QCoreApplication::applicationPid());
    server.history = {
        {300U, 82.5, 2U},
        {100U, 91.0, 2U},
        {200U, 86.25, 1U},
    };
    server.start();
    auto stopServer = qScopeGuard([&]() {
        server.quit();
        server.wait(3000);
    });

    {
        QMutexLocker lock(&server.readyMutex);
        while (!server.initialized)
            server.readyCond.wait(&server.readyMutex, 3000);
    }
    QVERIFY(server.ready);

    auto readOnServer = [&](auto fn) {
        QMetaObject::invokeMethod(server.profiles, std::move(fn), Qt::BlockingQueuedConnection);
    };

    QTemporaryDir sysfsRoot;
    QVERIFY(sysfsRoot.isValid());
    QVERIFY(makeDevice(sysfsRoot.path(), QStringLiteral("BAT0")));
    QVERIFY(writeAttribute(sysfsRoot.path(), QStringLiteral("BAT0"), QStringLiteral("type"), "Battery\n"));
    QVERIFY(writeAttribute(sysfsRoot.path(), QStringLiteral("BAT0"), QStringLiteral("present"), "1\n"));
    QVERIFY(writeAttribute(sysfsRoot.path(), QStringLiteral("BAT0"), QStringLiteral("capacity"), "82\n"));
    QVERIFY(writeAttribute(sysfsRoot.path(), QStringLiteral("BAT0"), QStringLiteral("status"), "Discharging\n"));

    ScopedEnvVar envPowerBus("LERP_POWER_BUS", "session");
    ScopedEnvVar envPowerRoot("LERP_POWER_SUPPLY_ROOT", sysfsRoot.path().toUtf8());

    PowerBridge bridge;

    // powerProfileStatus()
    const QVariantMap status = bridge.powerProfileStatus();
    QCOMPARE(status.value(QStringLiteral("available")).toBool(), true);
    QCOMPARE(status.value(QStringLiteral("activeProfile")).toString(), QStringLiteral("balanced"));
    QCOMPARE(status.value(QStringLiteral("profiles")).toStringList(),
             QStringList({QStringLiteral("power-saver"),
                          QStringLiteral("balanced"),
                          QStringLiteral("performance")}));
    QCOMPARE(status.value(QStringLiteral("error")).toString(), QString());

    // setPowerProfile() invalid rejected synchronously
    QSignalSpy opSpy(&bridge, &PowerBridge::operationFinished);
    QSignalSpy profSpy(&bridge, &PowerBridge::powerProfileChanged);
    bridge.setPowerProfile(QStringLiteral("invalid-mode"));
    QCOMPARE(opSpy.count(), 1);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setPowerProfile"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), false);
    opSpy.clear();

    // setPowerProfile("power-saver") async D-Bus call
    bridge.setPowerProfile(QStringLiteral("power-saver"));
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setPowerProfile"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), true);
    QCOMPARE(opSpy.at(0).at(2).toString(), QString());
    QVERIFY(profSpy.count() >= 1);

    int setCalls = 0;
    QString lastProfile;
    bool lastPolkit = false;
    bool lastCalledFromDBus = false;
    readOnServer([&]() {
        setCalls = server.profiles->setCalls;
        lastProfile = server.profiles->lastSetProfile;
        lastPolkit = server.profiles->lastSetPolkit;
        lastCalledFromDBus = server.profiles->lastSetCalledFromDBus;
    });
    QCOMPARE(setCalls, 1);
    QCOMPARE(lastProfile, QStringLiteral("power-saver"));
    // Qt 6.4 does not set QDBusContext::calledFromDBus() inside Q_PROPERTY setters
    // invoked via org.freedesktop.DBus.Properties.Set; verify when populated (Qt 6.5+).
    if (lastCalledFromDBus)
        QCOMPARE(lastPolkit, true);
    QCOMPARE(bridge.powerProfileStatus().value(QStringLiteral("activeProfile")).toString(),
             QStringLiteral("power-saver"));

    // batteryInfo() demarshals UPower.Device.GetHistory a(udu) sorted ascending by ts
    const QVariantMap bat = bridge.batteryInfo();
    QCOMPARE(bat.value(QStringLiteral("present")).toBool(), true);
    const QVariantList hist = bat.value(QStringLiteral("history")).toList();
    QCOMPARE(hist.size(), 3);
    QCOMPARE(hist.at(0).toMap().value(QStringLiteral("ts")).toUInt(), 100U);
    QCOMPARE(hist.at(0).toMap().value(QStringLiteral("pct")).toDouble(), 91.0);
    QCOMPARE(hist.at(0).toMap().value(QStringLiteral("state")).toUInt(), 2U);
    QCOMPARE(hist.at(1).toMap().value(QStringLiteral("ts")).toUInt(), 200U);
    QCOMPARE(hist.at(1).toMap().value(QStringLiteral("pct")).toDouble(), 86.25);
    QCOMPARE(hist.at(1).toMap().value(QStringLiteral("state")).toUInt(), 1U);
    QCOMPARE(hist.at(2).toMap().value(QStringLiteral("ts")).toUInt(), 300U);
    QCOMPARE(hist.at(2).toMap().value(QStringLiteral("pct")).toDouble(), 82.5);
    QCOMPARE(hist.at(2).toMap().value(QStringLiteral("state")).toUInt(), 2U);

    int histCalls = 0;
    QString histType;
    readOnServer([&]() {
        histCalls = server.device->getHistoryCalls;
        histType = server.device->lastType;
    });
    QCOMPARE(histCalls, 1);
    QCOMPARE(histType, QStringLiteral("charge"));

    // batteryInfo() exposes UPower.Device ChargeThreshold properties
    QCOMPARE(bat.value(QStringLiteral("chargeThresholdSupported")).toBool(), true);
    QCOMPARE(bat.value(QStringLiteral("chargeThresholdEnabled")).toBool(), false);
    QCOMPARE(bat.value(QStringLiteral("chargeStartThreshold")).toInt(), 75);
    QCOMPARE(bat.value(QStringLiteral("chargeEndThreshold")).toInt(), 80);

    // setChargeThreshold(30) rejects out-of-range percentage synchronously
    QSignalSpy batSpy(&bridge, &PowerBridge::batteryChanged);
    opSpy.clear();
    bridge.setChargeThreshold(30);
    QCOMPARE(opSpy.count(), 1);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setChargeThreshold"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), false);
    QVERIFY(!opSpy.at(0).at(2).toString().isEmpty());
    QCOMPARE(batSpy.count(), 0);

    // setChargeThreshold(80) invokes EnableChargeThreshold(true) with interactive auth
    opSpy.clear();
    batSpy.clear();
    bridge.setChargeThreshold(80);
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setChargeThreshold"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), true);
    QCOMPARE(opSpy.at(0).at(2).toString(), QString());
    QCOMPARE(batSpy.count(), 1);

    int enableCalls = 0;
    bool lastEnable = false;
    bool lastEnablePolkit = false;
    readOnServer([&]() {
        enableCalls = server.device->enableThresholdCalls;
        lastEnable = server.device->lastEnableThreshold;
        lastEnablePolkit = server.device->lastEnableThresholdPolkit;
    });
    QCOMPARE(enableCalls, 1);
    QCOMPARE(lastEnable, true);
    QCOMPARE(lastEnablePolkit, true);
    QCOMPARE(bridge.batteryInfo().value(QStringLiteral("chargeThresholdEnabled")).toBool(), true);

    // setChargeThreshold(100) invokes EnableChargeThreshold(false) with interactive auth
    opSpy.clear();
    batSpy.clear();
    bridge.setChargeThreshold(100);
    QTRY_COMPARE_WITH_TIMEOUT(opSpy.count(), 1, 2000);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setChargeThreshold"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), true);
    QCOMPARE(opSpy.at(0).at(2).toString(), QString());
    QCOMPARE(batSpy.count(), 1);

    readOnServer([&]() {
        enableCalls = server.device->enableThresholdCalls;
        lastEnable = server.device->lastEnableThreshold;
        lastEnablePolkit = server.device->lastEnableThresholdPolkit;
    });
    QCOMPARE(enableCalls, 2);
    QCOMPARE(lastEnable, false);
    QCOMPARE(lastEnablePolkit, true);
    QCOMPARE(bridge.batteryInfo().value(QStringLiteral("chargeThresholdEnabled")).toBool(), false);
}

void TestSystem::printersBridgeHelpersAndPaperSize()
{
    // normalizePaperSize
    QCOMPARE(PrintersBridge::normalizePaperSize(QStringLiteral("A4")), QStringLiteral("A4"));
    QCOMPARE(PrintersBridge::normalizePaperSize(QStringLiteral("a4")), QStringLiteral("A4"));
    QCOMPARE(PrintersBridge::normalizePaperSize(QStringLiteral("iso_a4_210x297mm")),
             QStringLiteral("A4"));
    QCOMPARE(PrintersBridge::normalizePaperSize(QStringLiteral("na_letter_8.5x11in")),
             QStringLiteral("Letter"));
    QCOMPARE(PrintersBridge::normalizePaperSize(QStringLiteral("Legal")), QStringLiteral("Legal"));
    QCOMPARE(PrintersBridge::normalizePaperSize(QStringLiteral("na_legal_8.5x14in")),
             QStringLiteral("Legal"));
    QCOMPARE(PrintersBridge::normalizePaperSize(QStringLiteral("Tabloid")), QString());
    QCOMPARE(PrintersBridge::normalizePaperSize(QString()), QString());
    QCOMPARE(PrintersBridge::normalizePaperSize(QStringLiteral("a4\nbad")), QString());
    QCOMPARE(PrintersBridge::normalizePaperSize(QStringLiteral("a4\x01")), QString());

    // isValidQueueName
    QVERIFY(PrintersBridge::isValidQueueName(QStringLiteral("HP_LaserJet-4000")));
    QVERIFY(PrintersBridge::isValidQueueName(QStringLiteral("office.printer1")));
    QVERIFY(!PrintersBridge::isValidQueueName(QString()));
    QVERIFY(!PrintersBridge::isValidQueueName(QStringLiteral(".")));
    QVERIFY(!PrintersBridge::isValidQueueName(QStringLiteral("..")));
    QVERIFY(!PrintersBridge::isValidQueueName(QStringLiteral("bad/queue")));
    QVERIFY(!PrintersBridge::isValidQueueName(QStringLiteral("bad queue")));
    QVERIFY(!PrintersBridge::isValidQueueName(QStringLiteral("bad#queue")));
    QVERIFY(!PrintersBridge::isValidQueueName(QStringLiteral("bad\nqueue")));
    QVERIFY(!PrintersBridge::isValidQueueName(QStringLiteral("bad\x01queue")));
    QVERIFY(!PrintersBridge::isValidQueueName(QString(128, QLatin1Char('p'))));

    // setPaperSize + detectPaperSize round-trip with temp XDG_CONFIG_HOME
    QTemporaryDir cfgDir;
    QVERIFY(cfgDir.isValid());
    ScopedEnvVar envCfg("XDG_CONFIG_HOME", cfgDir.path().toUtf8());

    PrintersBridge bridge;
    QSignalSpy opSpy(&bridge, &PrintersBridge::operationFinished);
    QSignalSpy chSpy(&bridge, &PrintersBridge::printersChanged);

    bridge.setPaperSize(QStringLiteral("Letter"));
    QCOMPARE(opSpy.count(), 1);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setPaperSize"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), true);
    QCOMPARE(opSpy.at(0).at(2).toString(), QString());
    QCOMPARE(chSpy.count(), 1);
    QCOMPARE(bridge.detectPaperSize(), QStringLiteral("Letter"));

    opSpy.clear();
    bridge.setPaperSize(QStringLiteral("Legal"));
    QCOMPARE(opSpy.count(), 1);
    QCOMPARE(opSpy.at(0).at(1).toBool(), true);
    QCOMPARE(bridge.detectPaperSize(), QStringLiteral("Legal"));

    // Invalid size rejected and does not overwrite persisted preference
    opSpy.clear();
    bridge.setPaperSize(QStringLiteral("Tabloid"));
    QCOMPARE(opSpy.count(), 1);
    QCOMPARE(opSpy.at(0).at(0).toString(), QStringLiteral("setPaperSize"));
    QCOMPARE(opSpy.at(0).at(1).toBool(), false);
    QVERIFY(!opSpy.at(0).at(2).toString().isEmpty());
    QCOMPARE(bridge.detectPaperSize(), QStringLiteral("Legal"));
}

void TestSystem::printersBridgeSaneScanners()
{
    // formatScannerName: vendor+model+type
    QCOMPARE(PrintersBridge::formatScannerName(QStringLiteral("Epson"),
                                               QStringLiteral("Perfection V600"),
                                               QStringLiteral("flatbed scanner"),
                                               QStringLiteral("epson2:libusb:001:002")),
             QStringLiteral("Epson Perfection V600 (flatbed scanner)"));

    // formatScannerName: empty vendor and "Noname" vendor
    QCOMPARE(PrintersBridge::formatScannerName(QString(),
                                               QStringLiteral("CanoScan LiDE 400"),
                                               QStringLiteral("flatbed scanner"),
                                               QStringLiteral("pixma:04A91912")),
             QStringLiteral("CanoScan LiDE 400 (flatbed scanner)"));
    QCOMPARE(PrintersBridge::formatScannerName(QStringLiteral("Noname"),
                                               QStringLiteral("Virtual Scanner"),
                                               QString(),
                                               QStringLiteral("test:0")),
             QStringLiteral("Virtual Scanner"));

    // formatScannerName: deduped vendor prefix (case-insensitive)
    QCOMPARE(PrintersBridge::formatScannerName(QStringLiteral("Brother"),
                                               QStringLiteral("Brother ADS-1700W"),
                                               QStringLiteral("sheetfed scanner"),
                                               QStringLiteral("airscan:e0:Brother")),
             QStringLiteral("Brother ADS-1700W (sheetfed scanner)"));
    QCOMPARE(PrintersBridge::formatScannerName(QStringLiteral("hp"),
                                               QStringLiteral("HP ScanJet Pro"),
                                               QStringLiteral("flatbed scanner"),
                                               QStringLiteral("hpaio:/usb/scanjet")),
             QStringLiteral("HP ScanJet Pro (flatbed scanner)"));

    // formatScannerName: empty everything falls back to device name
    QCOMPARE(PrintersBridge::formatScannerName(QString(),
                                               QString(),
                                               QString(),
                                               QStringLiteral("escl:http://127.0.0.1:8080")),
             QStringLiteral("escl:http://127.0.0.1:8080"));
    QCOMPARE(PrintersBridge::formatScannerName(QStringLiteral("   "),
                                               QStringLiteral(" "),
                                               QStringLiteral("\t"),
                                               QStringLiteral("  airscan:w0:demo  ")),
             QStringLiteral("airscan:w0:demo"));

    // Initial scanner properties on a fresh PrintersBridge
    PrintersBridge bridge;
    QVERIFY(bridge.scanners().isEmpty());
    QCOMPARE(bridge.scanning(), false);
}

void TestSystem::a11yBridgeHelpersStateAndHyprSocket()
{
    // parseEnvFile
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString envPath = tmp.filePath(QStringLiteral("sample.env"));
        QVERIFY(writeBytes(envPath, "alpha=one\r\nbeta=two=three\nempty=\ninvalidline\n"));
        const QHash<QString, QString> parsed = A11yBridge::parseEnvFile(envPath);
        QCOMPARE(parsed.value(QStringLiteral("alpha")), QStringLiteral("one"));
        QCOMPARE(parsed.value(QStringLiteral("beta")), QStringLiteral("two=three"));
        QVERIFY(parsed.contains(QStringLiteral("empty")));
        QCOMPARE(parsed.value(QStringLiteral("empty")), QString());
        QVERIFY(!parsed.contains(QStringLiteral("invalidline")));
        QVERIFY(A11yBridge::parseEnvFile(tmp.filePath(QStringLiteral("missing.env"))).isEmpty());
    }

    // parseHyprOptionJson (float, int, str, bool as bool and as 0/1 int)
    QCOMPARE(A11yBridge::parseHyprOptionJson(R"({"float": 2.5})", QStringLiteral("float")).toDouble(),
             2.5);
    QCOMPARE(A11yBridge::parseHyprOptionJson(R"({"int": 3})", QStringLiteral("int")).toInt(), 3);
    QCOMPARE(A11yBridge::parseHyprOptionJson(R"({"str": "/tmp/shader.glsl"})", QStringLiteral("str"))
                 .toString(),
             QStringLiteral("/tmp/shader.glsl"));
    QCOMPARE(A11yBridge::parseHyprOptionJson(R"({"bool": true})", QStringLiteral("bool")).toBool(),
             true);
    QCOMPARE(A11yBridge::parseHyprOptionJson(R"({"bool": false})", QStringLiteral("bool")).toBool(),
             false);
    QCOMPARE(A11yBridge::parseHyprOptionJson(R"({"int": 1})", QStringLiteral("bool")).toBool(),
             true);
    QCOMPARE(A11yBridge::parseHyprOptionJson(R"({"int": 0})", QStringLiteral("bool")).toBool(),
             false);
    QCOMPARE(A11yBridge::parseHyprOptionJson(R"({"float": 1.75})").toDouble(), 1.75);
    QVERIFY(!A11yBridge::parseHyprOptionJson(QByteArray("not-json"), QStringLiteral("float")).isValid());
    QVERIFY(!A11yBridge::parseHyprOptionJson(QByteArray()).isValid());

    // parseEspeakLangDir
    {
        QTemporaryDir langDir;
        QVERIFY(langDir.isValid());
        QVERIFY(writeBytes(langDir.filePath(QStringLiteral("en")),
                           "name English (Great Britain)\nlanguage en-gb 2\n"));
        QVERIFY(writeBytes(langDir.filePath(QStringLiteral("en-us")),
                           "name English (America)\nlanguage en-us 1\n"));
        QVERIFY(writeBytes(langDir.filePath(QStringLiteral("en-gb")),
                           "name English (UK)\nlanguage en-gb 3\n"));
        QVERIFY(writeBytes(langDir.filePath(QStringLiteral("en-029")),
                           "name English (Caribbean)\n"));
        QVERIFY(writeBytes(langDir.filePath(QStringLiteral("de")),
                           "name German\nlanguage de 1\n"));

        const QStringList voices = A11yBridge::parseEspeakLangDir(langDir.path());
        QCOMPARE(voices, QStringList({QStringLiteral("en-us"),
                                      QStringLiteral("en-gb"),
                                      QStringLiteral("en-029")}));
        QVERIFY(A11yBridge::parseEspeakLangDir(langDir.filePath(QStringLiteral("nonexistent")))
                    .isEmpty());
    }

    // shortcutStatus / setShortcutItems / setShortcutSpeak / saveSpeech round-trip
    QTemporaryDir stateDir;
    QVERIFY(stateDir.isValid());
    ScopedEnvVar envState("XDG_STATE_HOME", stateDir.path().toUtf8());

    A11yBridge bridge;
    {
        const QVariantMap initial = bridge.shortcutStatus();
        QVERIFY(initial.value(QStringLiteral("items")).toStringList().size() >= 10);
        QCOMPARE(initial.value(QStringLiteral("speak")).toBool(), false);

        QVERIFY(bridge.setShortcutItems({QStringLiteral("zoom"), QStringLiteral("invert")}));
        QVERIFY(bridge.setShortcutSpeak(true));
        const QVariantMap updated = bridge.shortcutStatus();
        QCOMPARE(updated.value(QStringLiteral("items")).toStringList(),
                 QStringList({QStringLiteral("zoom"), QStringLiteral("invert")}));
        QCOMPARE(updated.value(QStringLiteral("speak")).toBool(), true);

        // Empty items=[] must persist as "items=" and NOT revert to defaults!
        QVERIFY(bridge.setShortcutItems({}));
        const QString shortcutFile =
            stateDir.filePath(QStringLiteral("lerp/a11y-shortcuts.env"));
        const QString rawFile = readTextFile(shortcutFile);
        QVERIFY(rawFile.contains(QStringLiteral("items=\n")));
        const QVariantMap cleared = bridge.shortcutStatus();
        QVERIFY(cleared.value(QStringLiteral("items")).toStringList().isEmpty());
        QCOMPARE(cleared.value(QStringLiteral("speak")).toBool(), true);

        // Reject comma/newline in shortcut item
        QVERIFY(!bridge.setShortcutItems({QStringLiteral("zoom,bad")}));

        // saveSpeech round-trip
        QVERIFY(bridge.saveSpeech(QStringLiteral("speak_selection"), QStringLiteral("1")));
        QVERIFY(bridge.saveSpeech(QStringLiteral("rate"), QStringLiteral("220")));
        QVERIFY(bridge.saveSpeech(QStringLiteral("voice"), QStringLiteral("en-us")));
        QVERIFY(!bridge.saveSpeech(QStringLiteral("unknown_key"), QStringLiteral("1")));
        QVERIFY(!bridge.saveSpeech(QStringLiteral("voice"), QStringLiteral("bad\nval")));

        const QHash<QString, QString> speechEnv =
            A11yBridge::parseEnvFile(stateDir.filePath(QStringLiteral("lerp/a11y-speech.env")));
        QCOMPARE(speechEnv.value(QStringLiteral("speak_selection")), QStringLiteral("1"));
        QCOMPARE(speechEnv.value(QStringLiteral("rate")), QStringLiteral("220"));
        QCOMPARE(speechEnv.value(QStringLiteral("voice")), QStringLiteral("en-us"));

        const QVariantMap speech = bridge.speechStatus();
        QCOMPARE(speech.value(QStringLiteral("speakSelection")).toBool(), true);
        QCOMPARE(speech.value(QStringLiteral("rate")).toInt(), 220);
        QCOMPARE(speech.value(QStringLiteral("voice")).toString(), QStringLiteral("en-us"));
    }

    // Mock Unix socket (QLocalServer + LERP_HYPR_SOCKET)
    QTemporaryDir sockDir;
    QVERIFY(sockDir.isValid());
    const QString sockPath = sockDir.filePath(QStringLiteral("a11y-hypr.sock"));

    MockA11yHyprServer server;
    server.path = sockPath;
    server.replies.insert(QStringLiteral("j/getoption cursor:zoom_factor"),
                          QByteArrayLiteral(R"({"float": 2.25})"));
    server.replies.insert(QStringLiteral("j/getoption cursor:zoom_rigid"),
                          QByteArrayLiteral(R"({"int": 1})"));
    server.replies.insert(QStringLiteral("j/getoption decoration:screen_shader"),
                          QByteArrayLiteral(R"({"str": "/opt/lerp/a11y-invert-smart.glsl"})"));
    server.replies.insert(QStringLiteral("j/getoption general:border_size"),
                          QByteArrayLiteral(R"({"int": 2})"));
    server.start();
    auto stopServer = qScopeGuard([&]() {
        server.quit();
        server.wait(3000);
    });

    {
        QMutexLocker lock(&server.readyMutex);
        while (!server.initialized)
            server.readyCond.wait(&server.readyMutex, 3000);
    }
    QVERIFY(server.ready);

    ScopedEnvVar envSock("LERP_HYPR_SOCKET", sockPath.toUtf8());

    const QVariantMap hypr = bridge.hyprStatus();
    QCOMPARE(hypr.value(QStringLiteral("hypr")).toBool(), true);
    QCOMPARE(hypr.value(QStringLiteral("zoom")).toDouble(), 2.25);
    QCOMPARE(hypr.value(QStringLiteral("zoomRigid")).toBool(), true);
    QCOMPARE(hypr.value(QStringLiteral("shader")).toString(),
             QStringLiteral("/opt/lerp/a11y-invert-smart.glsl"));
    QCOMPARE(hypr.value(QStringLiteral("invert")).toBool(), true);
    QCOMPARE(hypr.value(QStringLiteral("invertMode")).toString(), QStringLiteral("smart"));
    QCOMPARE(hypr.value(QStringLiteral("borderSize")).toInt(), 2);
    QCOMPARE(hypr.value(QStringLiteral("showBorders")).toBool(), true);

    {
        QMutexLocker lock(&server.mutex);
        server.receivedCommands.clear();
    }

    QTemporaryDir assetsDir;
    QVERIFY(assetsDir.isValid());

    QVERIFY(bridge.setZoom(3.5));
    QVERIFY(!bridge.setZoom(std::numeric_limits<double>::quiet_NaN()));
    QVERIFY(bridge.setZoomRigid(true));
    QVERIFY(bridge.setShader(QStringLiteral("smart"), assetsDir.path()));
    QVERIFY(!bridge.setShader(QStringLiteral("invalid-mode")));
    QVERIFY(bridge.setBorders(true));

    QStringList cmds;
    {
        QMutexLocker lock(&server.mutex);
        cmds = server.receivedCommands;
    }

    QVERIFY(cmds.contains(QStringLiteral("eval hl.config({ cursor = { zoom_factor = 3.50 } })")));
    QVERIFY(cmds.contains(QStringLiteral("eval hl.config({ cursor = { zoom_rigid = true } })")));
    QVERIFY(std::any_of(cmds.cbegin(), cmds.cend(), [](const QString &c) {
        return c.startsWith(QStringLiteral("eval hl.config({ decoration = { screen_shader = \""))
            && c.contains(QStringLiteral("a11y-invert-smart.glsl"));
    }));
    QVERIFY(std::any_of(cmds.cbegin(), cmds.cend(), [](const QString &c) {
        return c.startsWith(QStringLiteral("eval hl.config({ general = { border_size = 2,"));
    }));

    const QHash<QString, QString> a11yEnv =
        A11yBridge::parseEnvFile(stateDir.filePath(QStringLiteral("lerp/a11y.env")));
    QCOMPARE(a11yEnv.value(QStringLiteral("zoom_rigid")), QStringLiteral("1"));
    QCOMPARE(a11yEnv.value(QStringLiteral("invert")), QStringLiteral("1"));
    QCOMPARE(a11yEnv.value(QStringLiteral("invert_mode")), QStringLiteral("smart"));
    QCOMPARE(a11yEnv.value(QStringLiteral("show_borders")), QStringLiteral("1"));
}

void TestSystem::a11yBridgeSsipSpeech()
{
    // mapWpmToSsipRate
    QCOMPARE(A11yBridge::mapWpmToSsipRate(80), -65);
    QCOMPARE(A11yBridge::mapWpmToSsipRate(175), 0);
    QCOMPARE(A11yBridge::mapWpmToSsipRate(320), 100);
    QCOMPARE(A11yBridge::mapWpmToSsipRate(0), -100);
    QCOMPARE(A11yBridge::mapWpmToSsipRate(-500), -100);
    QCOMPARE(A11yBridge::mapWpmToSsipRate(999), 100);

    // dotStuffSsipText
    QCOMPARE(A11yBridge::dotStuffSsipText(QStringLiteral(".")), QByteArrayLiteral(".."));
    QCOMPARE(A11yBridge::dotStuffSsipText(QStringLiteral("first\n.\n.lead\nmid.dot")),
             QByteArrayLiteral("first\r\n..\r\n..lead\r\nmid.dot"));
    QCOMPARE(A11yBridge::dotStuffSsipText(QStringLiteral("a\r\n.b\rc")),
             QByteArrayLiteral("a\r\n..b\r\nc"));
    QCOMPARE(A11yBridge::dotStuffSsipText(QString::fromLatin1("hi\0there\n.end", 13)),
             QByteArrayLiteral("hithere\r\n..end"));

    // Mock QLocalServer SSIP server (LERP_SPEECHD_SOCKET)
    QTemporaryDir sockDir;
    QVERIFY(sockDir.isValid());
    const QString sockPath = sockDir.filePath(QStringLiteral("speechd.sock"));

    MockSsipServer server;
    server.path = sockPath;
    server.start();
    auto stopServer = qScopeGuard([&]() {
        server.quit();
        server.wait(3000);
    });

    {
        QMutexLocker lock(&server.readyMutex);
        while (!server.initialized)
            server.readyCond.wait(&server.readyMutex, 3000);
    }
    QVERIFY(server.ready);

    QTemporaryDir stateDir;
    QVERIFY(stateDir.isValid());
    QTemporaryDir emptyBinDir;
    QVERIFY(emptyBinDir.isValid());

    ScopedEnvVar envState("XDG_STATE_HOME", stateDir.path().toUtf8());
    ScopedEnvVar envPath("PATH", emptyBinDir.path().toUtf8());
    ScopedEnvVar envSpdSock("LERP_SPEECHD_SOCKET", sockPath.toUtf8());

    A11yBridge bridge;
    QVERIFY(bridge.saveSpeech(QStringLiteral("rate"), QStringLiteral("220")));
    QVERIFY(bridge.saveSpeech(QStringLiteral("voice"), QStringLiteral("en-gb")));

    // speechStatus() queries SSIP directly with zero spd-say fork
    const QVariantMap status = bridge.speechStatus();
    QCOMPARE(status.value(QStringLiteral("hasSpd")).toBool(), true);
    QCOMPARE(status.value(QStringLiteral("engine")).toString(),
             QStringLiteral("speech-dispatcher"));
    const QStringList voices = status.value(QStringLiteral("voices")).toStringList();
    QVERIFY(voices.contains(QStringLiteral("en-us")));
    QVERIFY(voices.contains(QStringLiteral("en-gb")));
    QCOMPARE(voices, QStringList({QStringLiteral("en-us"), QStringLiteral("en-gb")}));

    {
        QMutexLocker lock(&server.mutex);
        QCOMPARE(server.receivedCommands,
                 QStringList({QStringLiteral("SET SELF CLIENT_NAME lerp:settings:a11y"),
                              QStringLiteral("LIST SYNTHESIS_VOICES"),
                              QStringLiteral("QUIT")}));
        server.receivedCommands.clear();
        server.receivedData.clear();
    }

    // speak("sample") sends exact SSIP commands and emits speakFinished(true, "") asynchronously
    QSignalSpy speakSpy(&bridge, &A11yBridge::speakFinished);
    bridge.speak(QStringLiteral("sample"));
    QTRY_COMPARE_WITH_TIMEOUT(speakSpy.count(), 1, 2000);
    QCOMPARE(speakSpy.at(0).at(0).toBool(), true);
    QCOMPARE(speakSpy.at(0).at(1).toString(), QString());

    QStringList speakCmds;
    QList<QByteArray> speakData;
    {
        QMutexLocker lock(&server.mutex);
        speakCmds = server.receivedCommands;
        speakData = server.receivedData;
    }

    QCOMPARE(speakCmds,
             QStringList({QStringLiteral("SET SELF CLIENT_NAME lerp:settings:a11y"),
                          QStringLiteral("SET SELF RATE %1").arg(A11yBridge::mapWpmToSsipRate(220)),
                          QStringLiteral("SET SELF SYNTHESIS_VOICE en-gb"),
                          QStringLiteral("SPEAK"),
                          QStringLiteral("QUIT")}));
    QCOMPARE(speakData.size(), 1);
    QCOMPARE(speakData.at(0), QByteArrayLiteral("Lerp Read and Speak voice preview."));
}

void TestSystem::evdevLayoutsKbdBacklightAndIpv4()
{
    // SystemInfo::parseEvdevLayouts (temp evdev.lst + missing file fallback)
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString lstPath = tmp.filePath(QStringLiteral("evdev.lst"));
        QVERIFY(writeBytes(lstPath,
                           "! model\n"
                           "  pc105           Generic 105-key PC\n"
                           "\n"
                           "! layout\n"
                           "  us              English (US)\n"
                           "  de              German\n"
                           "  jp              Japanese\n"
                           "\n"
                           "! variant\n"
                           "  dvorak          us: English (Dvorak)\n"));

        const QVariantList layouts = SystemInfo::parseEvdevLayouts(lstPath);
        QCOMPARE(layouts.size(), 3);
        QCOMPARE(layouts.at(0).toMap().value(QStringLiteral("code")).toString(),
                 QStringLiteral("us"));
        QCOMPARE(layouts.at(0).toMap().value(QStringLiteral("name")).toString(),
                 QStringLiteral("English (US)"));
        QCOMPARE(layouts.at(1).toMap().value(QStringLiteral("code")).toString(),
                 QStringLiteral("de"));
        QCOMPARE(layouts.at(1).toMap().value(QStringLiteral("name")).toString(),
                 QStringLiteral("German"));
        QCOMPARE(layouts.at(2).toMap().value(QStringLiteral("code")).toString(),
                 QStringLiteral("jp"));
        QCOMPARE(layouts.at(2).toMap().value(QStringLiteral("name")).toString(),
                 QStringLiteral("Japanese"));

        const QVariantList fallback =
            SystemInfo::parseEvdevLayouts(tmp.filePath(QStringLiteral("missing.lst")));
        QCOMPARE(fallback.size(), 8);
        QCOMPARE(fallback.at(0).toMap().value(QStringLiteral("code")).toString(),
                 QStringLiteral("us"));
    }

    // Brightness::kbdBacklightStatus + setKbdBacklight with temp LERP_LEDS_ROOT
    {
        QTemporaryDir backlightDir;
        QTemporaryDir ledsDir;
        QVERIFY(backlightDir.isValid());
        QVERIFY(ledsDir.isValid());

        ScopedEnvVar envBacklight("LERP_BACKLIGHT_ROOT", backlightDir.path().toUtf8());
        ScopedEnvVar envLeds("LERP_LEDS_ROOT", ledsDir.path().toUtf8());
        ScopedEnvVar envLogind("LERP_LOGIND_BUS", "session");

        Brightness brightness;
        const QVariantMap emptyStatus = brightness.kbdBacklightStatus();
        QCOMPARE(emptyStatus.value(QStringLiteral("available")).toBool(), false);
        QCOMPARE(emptyStatus.value(QStringLiteral("device")).toString(), QString());
        QCOMPARE(emptyStatus.value(QStringLiteral("percent")).toInt(), 0);

        // Non-keyboard LED should be ignored; keyboard backlight should be selected.
        QVERIFY(makeDevice(ledsDir.path(), QStringLiteral("input0::capslock")));
        QVERIFY(writeAttribute(ledsDir.path(), QStringLiteral("input0::capslock"),
                               QStringLiteral("max_brightness"), "1\n"));
        QVERIFY(writeAttribute(ledsDir.path(), QStringLiteral("input0::capslock"),
                               QStringLiteral("brightness"), "1\n"));

        QVERIFY(makeDevice(ledsDir.path(), QStringLiteral("tpacpi::kbd_backlight")));
        QVERIFY(writeAttribute(ledsDir.path(), QStringLiteral("tpacpi::kbd_backlight"),
                               QStringLiteral("max_brightness"), "2\n"));
        QVERIFY(writeAttribute(ledsDir.path(), QStringLiteral("tpacpi::kbd_backlight"),
                               QStringLiteral("brightness"), "1\n"));

        const QVariantMap kbd = brightness.kbdBacklightStatus();
        QCOMPARE(kbd.value(QStringLiteral("available")).toBool(), true);
        QCOMPARE(kbd.value(QStringLiteral("device")).toString(),
                 QStringLiteral("tpacpi::kbd_backlight"));
        QCOMPARE(kbd.value(QStringLiteral("percent")).toInt(), 50);

        // setKbdBacklight falls back to sysfs write when logind is not on the test session bus.
        brightness.setKbdBacklight(100);
        QTRY_COMPARE_WITH_TIMEOUT(
            brightness.kbdBacklightStatus().value(QStringLiteral("percent")).toInt(), 100, 2000);
        QCOMPARE(readTextFile(ledsDir.filePath(QStringLiteral("tpacpi::kbd_backlight/brightness")))
                     .trimmed(),
                 QStringLiteral("2"));

        brightness.setKbdBacklight(0);
        QTRY_COMPARE_WITH_TIMEOUT(
            brightness.kbdBacklightStatus().value(QStringLiteral("percent")).toInt(), 0, 2000);
        QCOMPARE(readTextFile(ledsDir.filePath(QStringLiteral("tpacpi::kbd_backlight/brightness")))
                     .trimmed(),
                 QStringLiteral("0"));
    }

    // NetworkHelpers::ipv4Addresses() returns a valid QVariantMap
    {
        NetworkHelpers net;
        const QVariantMap addrs = net.ipv4Addresses();
        QVERIFY(!addrs.contains(QStringLiteral("lo")));
        for (auto it = addrs.cbegin(); it != addrs.cend(); ++it) {
            QVERIFY(!it.key().isEmpty());
            const QHostAddress ip(it.value().toString());
            QCOMPARE(ip.protocol(), QAbstractSocket::IPv4Protocol);
            QVERIFY(!ip.isNull());
            QVERIFY(!ip.isLoopback());
            QVERIFY(!ip.isLinkLocal());
        }
    }
}

void TestSystem::updatesBridgeHelpersAndNativeProbes()
{
    // parsePacmanConfRepos: comments, [options] skipped, repos extracted and deduped
    const QString conf = QStringLiteral(
        "# Global configuration\n"
        "# [commented-out]\n"
        "[options]\n"
        "HoldPkg = pacman glibc\n"
        "Architecture = auto\n"
        "\n"
        "[Options]\n"
        "Color\n"
        "\n"
        "  [core]  \n"
        "Include = /etc/pacman.d/mirrorlist\n"
        "\n"
        "[extra] # standard extra repo\n"
        "Include = /etc/pacman.d/mirrorlist\n"
        "\n"
        "[cachyos]\n"
        "Include = /etc/pacman.d/cachyos-mirrorlist\n"
        "\n"
        "# Duplicate and malformed entries\n"
        "[extra]\n"
        "[core] # duplicate\n"
        "[]\n"
        "[bad] trailing\n");

    const QStringList repos = UpdatesBridge::parsePacmanConfRepos(conf);
    QCOMPARE(repos, QStringList({QStringLiteral("core"),
                                 QStringLiteral("extra"),
                                 QStringLiteral("cachyos")}));
    QVERIFY(UpdatesBridge::parsePacmanConfRepos(QString()).isEmpty());

    UpdatesBridge bridge;

    // osAndKernel() returns non-empty os and kernel
    const QVariantMap osKernel = bridge.osAndKernel();
    QVERIFY(osKernel.contains(QStringLiteral("os")));
    QVERIFY(osKernel.contains(QStringLiteral("kernel")));
    QVERIFY(!osKernel.value(QStringLiteral("os")).toString().trimmed().isEmpty());
    QVERIFY(!osKernel.value(QStringLiteral("kernel")).toString().trimmed().isEmpty());

    // systemdAutoTimer() returns valid map with bool systemdOk, string autoUnit, bool autoEnabled
    const QVariantMap timer = bridge.systemdAutoTimer();
    QVERIFY(timer.contains(QStringLiteral("systemdOk")));
    QVERIFY(timer.contains(QStringLiteral("autoUnit")));
    QVERIFY(timer.contains(QStringLiteral("autoEnabled")));
    QCOMPARE(timer.value(QStringLiteral("systemdOk")).typeId(), QMetaType::Bool);
    QCOMPARE(timer.value(QStringLiteral("autoUnit")).typeId(), QMetaType::QString);
    QCOMPARE(timer.value(QStringLiteral("autoEnabled")).typeId(), QMetaType::Bool);
    if (!timer.value(QStringLiteral("systemdOk")).toBool()) {
        QCOMPARE(timer.value(QStringLiteral("autoEnabled")).toBool(), false);
        QVERIFY(timer.value(QStringLiteral("autoUnit")).toString().isEmpty());
    }

    // parseLedgerChannel & parseLedgerVersion
    QCOMPARE(UpdatesBridge::parseLedgerChannel(
                 QByteArrayLiteral("{\"version\":\"nightly-20260417-abc1234\",\"channel\":\"nightly\"}")),
             QStringLiteral("nightly"));
    QCOMPARE(UpdatesBridge::parseLedgerVersion(
                 QByteArrayLiteral("{\"version\":\" nightly-20260417-abc1234\\n\",\"channel\":\"nightly\"}")),
             QStringLiteral("nightly-20260417-abc1234"));
    QCOMPARE(UpdatesBridge::parseLedgerChannel(
                 QByteArrayLiteral("{\"version\":\"1.2.3\",\"channel\":\"stable\"}")),
             QStringLiteral("stable"));
    QCOMPARE(UpdatesBridge::parseLedgerVersion(
                 QByteArrayLiteral("{\"version\":\"1.2.3\",\"channel\":\"stable\"}")),
             QStringLiteral("1.2.3"));
    QCOMPARE(UpdatesBridge::parseLedgerChannel(
                 QByteArrayLiteral("{\"version\":\"1.0.0\"}")),
             QStringLiteral("stable"));
    QCOMPARE(UpdatesBridge::parseLedgerChannel(
                 QByteArrayLiteral("{\"manifest_url\":\"https://github.com/thelerp/lerp/releases/download/nightly/release-manifest.json\"}")),
             QStringLiteral("nightly"));
    QCOMPARE(UpdatesBridge::parseLedgerChannel(QByteArrayLiteral("not-json")),
             QStringLiteral("stable"));
    QCOMPARE(UpdatesBridge::parseLedgerVersion(QByteArrayLiteral("not-json")),
             QString());

    // classifyLerpInstall: lerp-up (stable & nightly, wins precedence over native/git)
    {
        UpdatesBridge::LerpInstallProbe p;
        p.hasLedger = true;
        p.ledgerChannel = QStringLiteral("nightly");
        p.ledgerVersion = QStringLiteral("nightly-20260417-abc1234");
        p.lerpUpPath = QStringLiteral("/usr/local/bin/lerp-up");
        p.hasNativeInstall = true;
        p.pacmanPackage = QStringLiteral("lerp");
        p.lerpUpdatePath = QStringLiteral("/opt/mock-user/bin/lerp-update");

        const QVariantMap res = UpdatesBridge::classifyLerpInstall(p);
        QCOMPARE(res.value(QStringLiteral("lerpInstallMode")).toString(), QStringLiteral("lerp-up"));
        QCOMPARE(res.value(QStringLiteral("lerpMode")).toString(), QStringLiteral("release"));
        QCOMPARE(res.value(QStringLiteral("lerpChannel")).toString(), QStringLiteral("nightly"));
        QCOMPARE(res.value(QStringLiteral("lerpCanSwitchChannel")).toBool(), true);
        QCOMPARE(res.value(QStringLiteral("lerpUpdateCommand")).toString(), QStringLiteral("lerp-up update"));
        QCOMPARE(res.value(QStringLiteral("lerpAvailable")).toBool(), true);
        QCOMPARE(res.value(QStringLiteral("lerpVersion")).toString(), QStringLiteral("nightly-20260417-abc1234"));
    }

    // classifyLerpInstall: native-pacman stable & nightly & no AUR helper
    {
        UpdatesBridge::LerpInstallProbe p;
        p.hasNativeInstall = true;
        p.nativeVersion = QStringLiteral("0.2.0");
        p.pacmanPackage = QStringLiteral("lerp");
        p.preferredAurHelper = QStringLiteral("paru");
        const QVariantMap res = UpdatesBridge::classifyLerpInstall(p);
        QCOMPARE(res.value(QStringLiteral("lerpInstallMode")).toString(), QStringLiteral("native-pacman"));
        QCOMPARE(res.value(QStringLiteral("lerpMode")).toString(), QStringLiteral("native-pacman"));
        QCOMPARE(res.value(QStringLiteral("lerpChannel")).toString(), QStringLiteral("stable"));
        QCOMPARE(res.value(QStringLiteral("lerpCanSwitchChannel")).toBool(), false);
        QCOMPARE(res.value(QStringLiteral("lerpUpdateCommand")).toString(), QStringLiteral("paru -Syu lerp"));
        QCOMPARE(res.value(QStringLiteral("lerpAvailable")).toBool(), true);
        QCOMPARE(res.value(QStringLiteral("lerpVersion")).toString(), QStringLiteral("0.2.0"));

        p.pacmanPackage = QStringLiteral("lerp-git");
        p.preferredAurHelper = QStringLiteral("yay");
        const QVariantMap nightlyRes = UpdatesBridge::classifyLerpInstall(p);
        QCOMPARE(nightlyRes.value(QStringLiteral("lerpChannel")).toString(), QStringLiteral("nightly"));
        QCOMPARE(nightlyRes.value(QStringLiteral("lerpUpdateCommand")).toString(), QStringLiteral("yay -Syu lerp-git"));

        p.preferredAurHelper.clear();
        const QVariantMap bareRes = UpdatesBridge::classifyLerpInstall(p);
        QCOMPARE(bareRes.value(QStringLiteral("lerpUpdateCommand")).toString(), QStringLiteral("sudo pacman -Syu"));
    }

    // classifyLerpInstall: native-dnf stable & nightly
    {
        UpdatesBridge::LerpInstallProbe p;
        p.hasNativeInstall = true;
        p.nativeVersion = QStringLiteral("0.2.0");
        p.rpmRelease = QStringLiteral("0.2.0-1.fc42");
        const QVariantMap stableRes = UpdatesBridge::classifyLerpInstall(p);
        QCOMPARE(stableRes.value(QStringLiteral("lerpInstallMode")).toString(), QStringLiteral("native-dnf"));
        QCOMPARE(stableRes.value(QStringLiteral("lerpMode")).toString(), QStringLiteral("native-dnf"));
        QCOMPARE(stableRes.value(QStringLiteral("lerpChannel")).toString(), QStringLiteral("stable"));
        QCOMPARE(stableRes.value(QStringLiteral("lerpCanSwitchChannel")).toBool(), false);
        QCOMPARE(stableRes.value(QStringLiteral("lerpUpdateCommand")).toString(), QStringLiteral("sudo dnf upgrade lerp"));
        QCOMPARE(stableRes.value(QStringLiteral("lerpAvailable")).toBool(), true);

        p.rpmRelease = QStringLiteral("0.2.0~nightly.20260417-1.fc42");
        const QVariantMap nightlyRes = UpdatesBridge::classifyLerpInstall(p);
        QCOMPARE(nightlyRes.value(QStringLiteral("lerpChannel")).toString(), QStringLiteral("nightly"));

        p.isSuse = true;
        const QVariantMap suseRes = UpdatesBridge::classifyLerpInstall(p);
        QCOMPARE(suseRes.value(QStringLiteral("lerpInstallMode")).toString(), QStringLiteral("native-zypper"));
        QCOMPARE(suseRes.value(QStringLiteral("lerpMode")).toString(), QStringLiteral("native-zypper"));
        QCOMPARE(suseRes.value(QStringLiteral("lerpChannel")).toString(), QStringLiteral("nightly"));
        QCOMPARE(suseRes.value(QStringLiteral("lerpUpdateCommand")).toString(), QStringLiteral("sudo zypper dup"));
    }

    // classifyLerpInstall: native-apt
    {
        UpdatesBridge::LerpInstallProbe p;
        p.hasNativeInstall = true;
        p.nativeVersion = QStringLiteral("0.1.0-1");
        p.debVersion = QStringLiteral("0.1.0-1");
        const QVariantMap debRes = UpdatesBridge::classifyLerpInstall(p);
        QCOMPARE(debRes.value(QStringLiteral("lerpInstallMode")).toString(), QStringLiteral("native-apt"));
        QCOMPARE(debRes.value(QStringLiteral("lerpMode")).toString(), QStringLiteral("native-apt"));
        QCOMPARE(debRes.value(QStringLiteral("lerpChannel")).toString(), QStringLiteral("stable"));
        QCOMPARE(debRes.value(QStringLiteral("lerpUpdateCommand")).toString(), QStringLiteral("sudo apt update && sudo apt upgrade"));

        p.debVersion = QStringLiteral("0.1.0~nightly-1");
        const QVariantMap debNightlyRes = UpdatesBridge::classifyLerpInstall(p);
        QCOMPARE(debNightlyRes.value(QStringLiteral("lerpChannel")).toString(), QStringLiteral("nightly"));
    }

    // classifyLerpInstall: nix, git-checkout & none
    {
        UpdatesBridge::LerpInstallProbe nixProbe;
        nixProbe.isNix = true;
        const QVariantMap nixRes = UpdatesBridge::classifyLerpInstall(nixProbe);
        QCOMPARE(nixRes.value(QStringLiteral("lerpInstallMode")).toString(), QStringLiteral("nix"));
        QCOMPARE(nixRes.value(QStringLiteral("lerpMode")).toString(), QStringLiteral("nix"));
        QCOMPARE(nixRes.value(QStringLiteral("lerpUpdateCommand")).toString(), QStringLiteral("nix flake update"));
        QCOMPARE(nixRes.value(QStringLiteral("lerpAvailable")).toBool(), true);
    }
    {
        UpdatesBridge::LerpInstallProbe p;
        p.lerpUpdatePath = QStringLiteral("/opt/mock-user/bin/lerp-update");
        const QVariantMap gitRes = UpdatesBridge::classifyLerpInstall(p);
        QCOMPARE(gitRes.value(QStringLiteral("lerpInstallMode")).toString(), QStringLiteral("git-checkout"));
        QCOMPARE(gitRes.value(QStringLiteral("lerpMode")).toString(), QStringLiteral("checkout"));
        QCOMPARE(gitRes.value(QStringLiteral("lerpChannel")).toString(), QString());
        QCOMPARE(gitRes.value(QStringLiteral("lerpCanSwitchChannel")).toBool(), false);
        QCOMPARE(gitRes.value(QStringLiteral("lerpUpdateCommand")).toString(), QStringLiteral("lerp update"));
        QCOMPARE(gitRes.value(QStringLiteral("lerpAvailable")).toBool(), true);

        const QVariantMap noneRes = UpdatesBridge::classifyLerpInstall(UpdatesBridge::LerpInstallProbe{});
        QCOMPARE(noneRes.value(QStringLiteral("lerpInstallMode")).toString(), QStringLiteral("none"));
        QCOMPARE(noneRes.value(QStringLiteral("lerpMode")).toString(), QStringLiteral("none"));
        QCOMPARE(noneRes.value(QStringLiteral("lerpAvailable")).toBool(), false);
    }

    // live lerpStatus() always includes the extended schema keys with expected types
    const QVariantMap liveLerp = bridge.lerpStatus();
    QVERIFY(liveLerp.contains(QStringLiteral("lerpInstallMode")));
    QVERIFY(liveLerp.contains(QStringLiteral("lerpChannel")));
    QVERIFY(liveLerp.contains(QStringLiteral("lerpCanSwitchChannel")));
    QVERIFY(liveLerp.contains(QStringLiteral("lerpUpdateCommand")));
    QCOMPARE(liveLerp.value(QStringLiteral("lerpInstallMode")).typeId(), QMetaType::QString);
    QCOMPARE(liveLerp.value(QStringLiteral("lerpChannel")).typeId(), QMetaType::QString);
    QCOMPARE(liveLerp.value(QStringLiteral("lerpCanSwitchChannel")).typeId(), QMetaType::Bool);
    QCOMPARE(liveLerp.value(QStringLiteral("lerpUpdateCommand")).typeId(), QMetaType::QString);
}

void TestSystem::shortcutsBridgePersistenceAndHyprSocket()
{
    QTemporaryDir cfgDir;
    QVERIFY(cfgDir.isValid());
    QTemporaryDir sockDir;
    QVERIFY(sockDir.isValid());
    const QString sockPath = sockDir.filePath(QStringLiteral("shortcuts-hypr.sock"));

    MockA11yHyprServer server;
    server.path = sockPath;
    server.start();
    auto stopServer = qScopeGuard([&]() {
        server.quit();
        server.wait(3000);
    });

    {
        QMutexLocker lock(&server.readyMutex);
        while (!server.initialized)
            server.readyCond.wait(&server.readyMutex, 3000);
    }
    QVERIFY(server.ready);

    ScopedEnvVar envCfg("XDG_CONFIG_HOME", cfgDir.path().toUtf8());
    ScopedEnvVar envSock("LERP_HYPR_SOCKET", sockPath.toUtf8());

    ShortcutsBridge bridge;
    QSignalSpy changedSpy(&bridge, &ShortcutsBridge::shortcutsChanged);
    QSignalSpy errorSpy(&bridge, &ShortcutsBridge::errorOccurred);

    auto findById = [](const QVariantList &items, const QString &id) -> QVariantMap {
        for (const QVariant &v : items) {
            const QVariantMap m = v.toMap();
            if (m.value(QStringLiteral("id")).toString() == id)
                return m;
        }
        return {};
    };

    auto takeServerCmds = [&server]() -> QStringList {
        QMutexLocker lock(&server.mutex);
        QStringList out = server.receivedCommands;
        server.receivedCommands.clear();
        return out;
    };

    // Initial list returns 33 builtins
    const QVariantList initial = bridge.list();
    QCOMPARE(initial.size(), 33);
    const QVariantMap initialWinClose = findById(initial, QStringLiteral("win.close"));
    QVERIFY(!initialWinClose.isEmpty());
    QCOMPARE(initialWinClose.value(QStringLiteral("chord")).toString(),
             QStringLiteral("SUPER + W"));
    QCOMPARE(initialWinClose.value(QStringLiteral("defaultChord")).toString(),
             QStringLiteral("SUPER + W"));
    QCOMPARE(initialWinClose.value(QStringLiteral("enabled")).toBool(), true);
    QCOMPARE(initialWinClose.value(QStringLiteral("modified")).toBool(), false);
    QCOMPARE(initialWinClose.value(QStringLiteral("custom")).toBool(), false);

    // setShortcut("win.close", "SUPER + X", true)
    const QVariantList afterSet =
        bridge.setShortcut(QStringLiteral("win.close"), QStringLiteral("SUPER + X"), true);
    QCOMPARE(changedSpy.count(), 1);
    QCOMPARE(errorSpy.count(), 0);
    QCOMPARE(afterSet.size(), 33);

    const QVariantMap updatedWinClose = findById(afterSet, QStringLiteral("win.close"));
    QCOMPARE(updatedWinClose.value(QStringLiteral("modified")).toBool(), true);
    QCOMPARE(updatedWinClose.value(QStringLiteral("chord")).toString(),
             QStringLiteral("SUPER + X"));
    QCOMPARE(updatedWinClose.value(QStringLiteral("enabled")).toBool(), true);

    // Verify persisted shortcuts.json (0600) and shortcuts.lua (0644)
    const QString jsonPath = cfgDir.filePath(QStringLiteral("lerp/shortcuts.json"));
    const QString luaPath = cfgDir.filePath(QStringLiteral("lerp/shortcuts.lua"));
    QVERIFY(QFileInfo::exists(jsonPath));
    QVERIFY(QFileInfo::exists(luaPath));

    struct stat jsonSt{};
    QCOMPARE(::stat(QFile::encodeName(jsonPath).constData(), &jsonSt), 0);
    QCOMPARE(static_cast<unsigned int>(jsonSt.st_mode & 0777u), 0600u);

    struct stat luaSt{};
    QCOMPARE(::stat(QFile::encodeName(luaPath).constData(), &luaSt), 0);
    QCOMPARE(static_cast<unsigned int>(luaSt.st_mode & 0777u), 0644u);

    const QJsonDocument persistedDoc =
        QJsonDocument::fromJson(readTextFile(jsonPath).toUtf8());
    QVERIFY(persistedDoc.isObject());
    QCOMPARE(persistedDoc.object()
                 .value(QStringLiteral("overrides"))
                 .toObject()
                 .value(QStringLiteral("win.close"))
                 .toObject()
                 .value(QStringLiteral("chord"))
                 .toString(),
             QStringLiteral("SUPER + X"));

    const QString luaText = readTextFile(luaPath);
    QVERIFY(luaText.contains(QStringLiteral("pcall(hl.unbind, \"SUPER + W\")")));
    QVERIFY(luaText.contains(QStringLiteral("hl.bind(\"SUPER + X\", hl.dsp.window.close())")));

    // Verify Hyprland socket received eval rebind command
    const QStringList setCmds = takeServerCmds();
    QCOMPARE(setCmds.size(), 1);
    QVERIFY(setCmds.at(0).startsWith(QStringLiteral("eval ")));
    QVERIFY(setCmds.at(0).contains(QStringLiteral("pcall(hl.unbind, \"SUPER + W\")")));
    QVERIFY(setCmds.at(0).contains(QStringLiteral("hl.bind(\"SUPER + X\", hl.dsp.window.close())")));

    // addCustom("My App", "SUPER + K", "kitty")
    const QVariantList afterAdd =
        bridge.addCustom(QStringLiteral("My App"), QStringLiteral("SUPER + K"),
                         QStringLiteral("kitty"));
    QCOMPARE(changedSpy.count(), 2);
    QCOMPARE(errorSpy.count(), 0);
    QCOMPARE(afterAdd.size(), 34);

    QVariantMap customItem;
    for (const QVariant &v : afterAdd) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("custom")).toBool()
            && m.value(QStringLiteral("title")).toString() == QLatin1String("My App")) {
            customItem = m;
            break;
        }
    }
    QVERIFY(!customItem.isEmpty());
    const QString customId = customItem.value(QStringLiteral("id")).toString();
    QVERIFY(customId.startsWith(QStringLiteral("custom.")));
    QCOMPARE(customItem.value(QStringLiteral("chord")).toString(), QStringLiteral("SUPER + K"));
    QCOMPARE(customItem.value(QStringLiteral("command")).toString(), QStringLiteral("kitty"));
    QCOMPARE(customItem.value(QStringLiteral("enabled")).toBool(), true);

    const QStringList addCmds = takeServerCmds();
    QCOMPARE(addCmds.size(), 1);
    QVERIFY(addCmds.at(0).startsWith(QStringLiteral("eval ")));
    QVERIFY(addCmds.at(0).contains(
        QStringLiteral("hl.bind(\"SUPER + K\", hl.dsp.exec_cmd(\"kitty\"))")));
    QVERIFY(readTextFile(luaPath).contains(
        QStringLiteral("hl.bind(\"SUPER + K\", hl.dsp.exec_cmd(\"kitty\"))")));

    // removeCustom(id) removes and unbinds it
    const QVariantList afterRemove = bridge.removeCustom(customId);
    QCOMPARE(changedSpy.count(), 3);
    QCOMPARE(errorSpy.count(), 0);
    QCOMPARE(afterRemove.size(), 33);
    QVERIFY(findById(afterRemove, customId).isEmpty());

    const QStringList removeCmds = takeServerCmds();
    QCOMPARE(removeCmds.size(), 1);
    QCOMPARE(removeCmds.at(0), QStringLiteral("eval pcall(hl.unbind, \"SUPER + K\")"));
    QVERIFY(!readTextFile(luaPath).contains(QStringLiteral("hl.dsp.exec_cmd(\"kitty\")")));

    // Add a custom shortcut that must survive restoreDefaults()
    const QVariantList withKeptCustom =
        bridge.addCustom(QStringLiteral("Kept App"), QStringLiteral("SUPER + M"),
                         QStringLiteral("alacritty"));
    QCOMPARE(withKeptCustom.size(), 34);
    QCOMPARE(changedSpy.count(), 4);
    QString keptCustomId;
    for (const QVariant &v : withKeptCustom) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("custom")).toBool()) {
            keptCustomId = m.value(QStringLiteral("id")).toString();
            break;
        }
    }
    QVERIFY(!keptCustomId.isEmpty());
    takeServerCmds();

    // restoreDefaults() clears builtin overrides, keeps remaining custom shortcuts, rebinds defaults
    const QVariantList afterRestore = bridge.restoreDefaults();
    QCOMPARE(changedSpy.count(), 5);
    QCOMPARE(errorSpy.count(), 0);
    QCOMPARE(afterRestore.size(), 34);

    const QVariantMap restoredWinClose = findById(afterRestore, QStringLiteral("win.close"));
    QCOMPARE(restoredWinClose.value(QStringLiteral("modified")).toBool(), false);
    QCOMPARE(restoredWinClose.value(QStringLiteral("chord")).toString(),
             QStringLiteral("SUPER + W"));
    QCOMPARE(restoredWinClose.value(QStringLiteral("enabled")).toBool(), true);
    QVERIFY(!findById(afterRestore, keptCustomId).isEmpty());

    const QStringList restoreCmds = takeServerCmds();
    QCOMPARE(restoreCmds.size(), 1);
    QVERIFY(restoreCmds.at(0).startsWith(QStringLiteral("eval ")));
    QVERIFY(restoreCmds.at(0).contains(QStringLiteral("pcall(hl.unbind, \"SUPER + X\")")));
    QVERIFY(restoreCmds.at(0).contains(
        QStringLiteral("hl.bind(\"SUPER + W\", hl.dsp.window.close())")));

    const QJsonDocument restoredDoc =
        QJsonDocument::fromJson(readTextFile(jsonPath).toUtf8());
    QVERIFY(restoredDoc.object().value(QStringLiteral("overrides")).toObject().isEmpty());
    QCOMPARE(restoredDoc.object().value(QStringLiteral("custom")).toArray().size(), 1);

    // Control-char input is rejected with errorOccurred and does not emit shortcutsChanged
    const int changesBeforeBad = changedSpy.count();
    bridge.setShortcut(QStringLiteral("win.close"), QStringLiteral("SUPER + \nX"), true);
    QCOMPARE(errorSpy.count(), 1);
    QCOMPARE(changedSpy.count(), changesBeforeBad);

    bridge.setShortcut(QStringLiteral("win.close\t"), QStringLiteral("SUPER + X"), true);
    QCOMPARE(errorSpy.count(), 2);
    QCOMPARE(changedSpy.count(), changesBeforeBad);

    bridge.addCustom(QStringLiteral("Bad\nTitle"), QStringLiteral("SUPER + Z"),
                     QStringLiteral("kitty"));
    QCOMPARE(errorSpy.count(), 3);
    QCOMPARE(changedSpy.count(), changesBeforeBad);

    bridge.addCustom(QStringLiteral("Good Title"), QStringLiteral("SUPER + Z"),
                     QStringLiteral("kitty\x01"));
    QCOMPARE(errorSpy.count(), 4);
    QCOMPARE(changedSpy.count(), changesBeforeBad);

    bridge.removeCustom(QStringLiteral("custom.1\n"));
    QCOMPARE(errorSpy.count(), 5);
    QCOMPARE(changedSpy.count(), changesBeforeBad);
    QVERIFY(takeServerCmds().isEmpty());
}

void TestSystem::recorderBridgeHelpersAndEncoderProbe()
{
    auto makeVfsCap = [](uint32_t magicEtc, uint32_t permitted0, qsizetype totalSize) {
        QByteArray raw(totalSize, '\0');
        auto writeLe32 = [&](qsizetype offset, uint32_t v) {
            if (offset + 4 <= raw.size()) {
                raw[offset + 0] = static_cast<char>(v & 0xFFu);
                raw[offset + 1] = static_cast<char>((v >> 8) & 0xFFu);
                raw[offset + 2] = static_cast<char>((v >> 16) & 0xFFu);
                raw[offset + 3] = static_cast<char>((v >> 24) & 0xFFu);
            }
        };
        writeLe32(0, magicEtc);
        writeLe32(4, permitted0);
        return raw;
    };

    constexpr uint32_t kSysAdminBit = 1u << static_cast<unsigned int>(CAP_SYS_ADMIN);
    static_assert(CAP_SYS_ADMIN == 21, "CAP_SYS_ADMIN expected to be bit 21");

    // parseVfsCapHasSysAdmin: v2 / v3 with bit 21 set vs clear, v1 / truncated / empty
    QVERIFY(RecorderBridge::parseVfsCapHasSysAdmin(
        makeVfsCap(VFS_CAP_REVISION_2 | VFS_CAP_FLAGS_EFFECTIVE, kSysAdminBit, XATTR_CAPS_SZ_2)));
    QVERIFY(!RecorderBridge::parseVfsCapHasSysAdmin(
        makeVfsCap(VFS_CAP_REVISION_2 | VFS_CAP_FLAGS_EFFECTIVE, 1u << 20, XATTR_CAPS_SZ_2)));
    QVERIFY(!RecorderBridge::parseVfsCapHasSysAdmin(
        makeVfsCap(VFS_CAP_REVISION_2, 0u, XATTR_CAPS_SZ_2)));

    QVERIFY(RecorderBridge::parseVfsCapHasSysAdmin(
        makeVfsCap(VFS_CAP_REVISION_3 | VFS_CAP_FLAGS_EFFECTIVE, kSysAdminBit, XATTR_CAPS_SZ_3)));
    QVERIFY(!RecorderBridge::parseVfsCapHasSysAdmin(
        makeVfsCap(VFS_CAP_REVISION_3 | VFS_CAP_FLAGS_EFFECTIVE, ~kSysAdminBit, XATTR_CAPS_SZ_3)));
    QVERIFY(!RecorderBridge::parseVfsCapHasSysAdmin(
        makeVfsCap(VFS_CAP_REVISION_3 | VFS_CAP_FLAGS_EFFECTIVE, kSysAdminBit, XATTR_CAPS_SZ_2)));

    QVERIFY(!RecorderBridge::parseVfsCapHasSysAdmin(
        makeVfsCap(VFS_CAP_REVISION_1 | VFS_CAP_FLAGS_EFFECTIVE, kSysAdminBit, XATTR_CAPS_SZ_1)));
    QVERIFY(!RecorderBridge::parseVfsCapHasSysAdmin(
        makeVfsCap(VFS_CAP_REVISION_1 | VFS_CAP_FLAGS_EFFECTIVE, kSysAdminBit, XATTR_CAPS_SZ_2)));
    QVERIFY(!RecorderBridge::parseVfsCapHasSysAdmin(
        makeVfsCap(VFS_CAP_REVISION_2 | VFS_CAP_FLAGS_EFFECTIVE, kSysAdminBit,
                   XATTR_CAPS_SZ_2 - 1)));
    QVERIFY(!RecorderBridge::parseVfsCapHasSysAdmin(QByteArray()));

    // isValidTargetPath
    QVERIFY(RecorderBridge::isValidTargetPath(QStringLiteral("/tmp/out.mp4")));
    QVERIFY(RecorderBridge::isValidTargetPath(QStringLiteral("/home/user/Videos/clip.mkv")));
    QVERIFY(!RecorderBridge::isValidTargetPath(QStringLiteral("out.mp4")));
    QVERIFY(!RecorderBridge::isValidTargetPath(QStringLiteral("relative/out.mp4")));
    QVERIFY(!RecorderBridge::isValidTargetPath(QStringLiteral("/tmp/../etc/out.mp4")));
    QVERIFY(!RecorderBridge::isValidTargetPath(QStringLiteral("/tmp/sub/../out.mp4")));
    QVERIFY(!RecorderBridge::isValidTargetPath(QStringLiteral("/tmp/out\n.mp4")));
    QVERIFY(!RecorderBridge::isValidTargetPath(QStringLiteral("/tmp/out\x01.mp4")));
    QVERIFY(!RecorderBridge::isValidTargetPath(QString::fromLatin1("/tmp/a\0b.mp4", 12)));
    QVERIFY(!RecorderBridge::isValidTargetPath(QStringLiteral("/")));
    QVERIFY(!RecorderBridge::isValidTargetPath(QString()));

    // isRecorderComm
    QVERIFY(RecorderBridge::isRecorderComm(QStringLiteral("wf-recorder")));
    QVERIFY(RecorderBridge::isRecorderComm(QStringLiteral("gpu-screen-reco")));
    QVERIFY(RecorderBridge::isRecorderComm(QStringLiteral("gpu-screen-recorder")));
    QVERIFY(!RecorderBridge::isRecorderComm(QStringLiteral("bash")));
    QVERIFY(!RecorderBridge::isRecorderComm(QStringLiteral("ffmpeg")));
    QVERIFY(!RecorderBridge::isRecorderComm(QString()));

    // parseProcStatPpid
    QCOMPARE(RecorderBridge::parseProcStatPpid(
                 QByteArrayLiteral("1234 (gpu (screen) rec) S 1 1234 1234 0 -1 4194304")),
             static_cast<pid_t>(1));
    QCOMPARE(RecorderBridge::parseProcStatPpid(
                 QByteArrayLiteral("42 (wf-recorder) S 9876 42 42 0 -1")),
             static_cast<pid_t>(9876));
    QCOMPARE(RecorderBridge::parseProcStatPpid(QByteArrayLiteral("1234 (no-close S 1")),
             static_cast<pid_t>(-1));
    QCOMPARE(RecorderBridge::parseProcStatPpid(QByteArrayLiteral("1234 (rec) S abc")),
             static_cast<pid_t>(-1));
    QCOMPARE(RecorderBridge::parseProcStatPpid(QByteArray()), static_cast<pid_t>(-1));

    // probeBestEncoder(true) and initial running() state
    RecorderBridge bridge;
    QCOMPARE(bridge.running(), false);

    const QVariantMap swProbe = bridge.probeBestEncoder(true);
    const QString encoder = swProbe.value(QStringLiteral("encoder")).toString();
    const QString codecName = swProbe.value(QStringLiteral("codecName")).toString();
    const QString vaapiDevice = swProbe.value(QStringLiteral("vaapiDevice")).toString();

    const QStringList swEncoders = {
        QStringLiteral("sw"),
        QStringLiteral("openh264"),
        QStringLiteral("vp9"),
        QStringLiteral("mpeg4"),
    };
    const QStringList swCodecs = {
        QStringLiteral("libx264"),
        QStringLiteral("libopenh264"),
        QStringLiteral("libvpx-vp9"),
        QStringLiteral("mpeg4"),
    };
    QVERIFY2(swEncoders.contains(encoder), qPrintable(QStringLiteral("Unexpected encoder: ") + encoder));
    QVERIFY2(swCodecs.contains(codecName), qPrintable(QStringLiteral("Unexpected codecName: ") + codecName));
    QVERIFY(vaapiDevice.isEmpty());
    QCOMPARE(bridge.probeBestEncoder(true), swProbe);
}

void TestSystem::keyedListModelSurgicalDiff()
{
    KeyedListModel model(QStringLiteral("id"));
    QCOMPARE(model.rowCount(), 0);
    QCOMPARE(model.property("count").toInt(), 0);
    QCOMPARE(model.roleNames().value(KeyedListModel::EntryRole), QByteArrayLiteral("modelData"));
    QCOMPARE(model.roleNames().value(KeyedListModel::KeyRole), QByteArrayLiteral("itemKey"));

    QSignalSpy insertedSpy(&model, &QAbstractItemModel::rowsInserted);
    QSignalSpy removedSpy(&model, &QAbstractItemModel::rowsRemoved);
    QSignalSpy movedSpy(&model, &QAbstractItemModel::rowsMoved);
    QSignalSpy dataSpy(&model, &QAbstractItemModel::dataChanged);
    QSignalSpy resetSpy(&model, &QAbstractItemModel::modelReset);
    QSignalSpy countSpy(&model, &KeyedListModel::countChanged);

    auto clearSpies = [&]() {
        insertedSpy.clear();
        removedSpy.clear();
        movedSpy.clear();
        dataSpy.clear();
        resetSpy.clear();
        countSpy.clear();
    };

    auto makeItem = [](const QString &id, const QString &label, int val) -> QVariantMap {
        return QVariantMap{
            {QStringLiteral("id"), id},
            {QStringLiteral("label"), label},
            {QStringLiteral("val"), val},
        };
    };

    const QVariantMap itemA = makeItem(QStringLiteral("a"), QStringLiteral("Alpha"), 1);
    const QVariantMap itemB = makeItem(QStringLiteral("b"), QStringLiteral("Beta"), 2);
    const QVariantMap itemC = makeItem(QStringLiteral("c"), QStringLiteral("Gamma"), 3);

    // 1. Initial populate [a, b, c]
    model.update(QVariantList{itemA, itemB, itemC});
    QCOMPARE(model.rowCount(), 3);
    QCOMPARE(model.property("count").toInt(), 3);
    QCOMPARE(insertedSpy.count(), 3);
    QCOMPARE(insertedSpy.at(0).at(1).toInt(), 0);
    QCOMPARE(insertedSpy.at(0).at(2).toInt(), 0);
    QCOMPARE(insertedSpy.at(1).at(1).toInt(), 1);
    QCOMPARE(insertedSpy.at(1).at(2).toInt(), 1);
    QCOMPARE(insertedSpy.at(2).at(1).toInt(), 2);
    QCOMPARE(insertedSpy.at(2).at(2).toInt(), 2);
    QCOMPARE(removedSpy.count(), 0);
    QCOMPARE(movedSpy.count(), 0);
    QCOMPARE(dataSpy.count(), 0);
    QCOMPARE(resetSpy.count(), 0);
    QCOMPARE(countSpy.count(), 1);

    QCOMPARE(model.get(0), itemA);
    QCOMPARE(model.get(1), itemB);
    QCOMPARE(model.get(2), itemC);
    QCOMPARE(model.get(-1), QVariantMap());
    QCOMPARE(model.get(3), QVariantMap());
    QCOMPARE(model.data(model.index(0), KeyedListModel::EntryRole).toMap(), itemA);
    QCOMPARE(model.data(model.index(1), Qt::DisplayRole).toMap(), itemB);
    QCOMPARE(model.data(model.index(2), KeyedListModel::KeyRole).toString(), QStringLiteral("c"));
    QVERIFY(!model.data(model.index(3), KeyedListModel::EntryRole).isValid());
    QCOMPARE(model.toVariantList(), (QVariantList{itemA, itemB, itemC}));

    // 2. In-place update on b only -> dataChanged ONLY for row 1
    clearSpies();
    const QVariantMap itemB2 = makeItem(QStringLiteral("b"), QStringLiteral("Beta-Updated"), 20);
    model.update(QVariantList{itemA, itemB2, itemC});
    QCOMPARE(dataSpy.count(), 1);
    QCOMPARE(dataSpy.at(0).at(0).value<QModelIndex>().row(), 1);
    QCOMPARE(dataSpy.at(0).at(1).value<QModelIndex>().row(), 1);
    QCOMPARE(dataSpy.at(0).at(2).value<QList<int>>(), QList<int>{KeyedListModel::EntryRole});
    QCOMPARE(insertedSpy.count(), 0);
    QCOMPARE(removedSpy.count(), 0);
    QCOMPARE(movedSpy.count(), 0);
    QCOMPARE(resetSpy.count(), 0);
    QCOMPARE(countSpy.count(), 0);
    QCOMPARE(model.get(1), itemB2);

    // 3. Reorder [c, a, b2] -> rowsMoved emitted, zero inserts/removes/resets
    clearSpies();
    model.update(QVariantList{itemC, itemA, itemB2});
    QCOMPARE(movedSpy.count(), 1);
    QCOMPARE(movedSpy.at(0).at(1).toInt(), 2);
    QCOMPARE(movedSpy.at(0).at(2).toInt(), 2);
    QCOMPARE(movedSpy.at(0).at(4).toInt(), 0);
    QCOMPARE(insertedSpy.count(), 0);
    QCOMPARE(removedSpy.count(), 0);
    QCOMPARE(dataSpy.count(), 0);
    QCOMPARE(resetSpy.count(), 0);
    QCOMPARE(countSpy.count(), 0);
    QCOMPARE(model.get(0), itemC);
    QCOMPARE(model.get(1), itemA);
    QCOMPARE(model.get(2), itemB2);

    // 4. Mixed remove (a) + insert (d) + update (b2 -> b3): [c, d, b3]
    clearSpies();
    const QVariantMap itemD = makeItem(QStringLiteral("d"), QStringLiteral("Delta"), 4);
    const QVariantMap itemB3 = makeItem(QStringLiteral("b"), QStringLiteral("Beta-Final"), 200);
    model.update(QVariantList{itemC, itemD, itemB3});
    QCOMPARE(model.rowCount(), 3);
    QCOMPARE(removedSpy.count(), 1);
    QCOMPARE(removedSpy.at(0).at(1).toInt(), 1);
    QCOMPARE(removedSpy.at(0).at(2).toInt(), 1);
    QCOMPARE(insertedSpy.count(), 1);
    QCOMPARE(insertedSpy.at(0).at(1).toInt(), 1);
    QCOMPARE(insertedSpy.at(0).at(2).toInt(), 1);
    QCOMPARE(dataSpy.count(), 1);
    QCOMPARE(dataSpy.at(0).at(0).value<QModelIndex>().row(), 2);
    QCOMPARE(dataSpy.at(0).at(1).value<QModelIndex>().row(), 2);
    QCOMPARE(movedSpy.count(), 0);
    QCOMPARE(resetSpy.count(), 0);
    QCOMPARE(countSpy.count(), 0);
    QCOMPARE(model.get(0), itemC);
    QCOMPARE(model.get(1), itemD);
    QCOMPARE(model.get(2), itemB3);

    // 5. No-op update with identical list -> zero signals emitted
    clearSpies();
    model.update(QVariantList{itemC, itemD, itemB3});
    QCOMPARE(insertedSpy.count(), 0);
    QCOMPARE(removedSpy.count(), 0);
    QCOMPARE(movedSpy.count(), 0);
    QCOMPARE(dataSpy.count(), 0);
    QCOMPARE(resetSpy.count(), 0);
    QCOMPARE(countSpy.count(), 0);

    // 6. Clear to empty [] -> rowsRemoved (0..2), count == 0, modelReset == 0
    clearSpies();
    model.update(QVariantList{});
    QCOMPARE(model.rowCount(), 0);
    QCOMPARE(model.property("count").toInt(), 0);
    QCOMPARE(removedSpy.count(), 3);
    QCOMPARE(insertedSpy.count(), 0);
    QCOMPARE(movedSpy.count(), 0);
    QCOMPARE(dataSpy.count(), 0);
    QCOMPARE(resetSpy.count(), 0);
    QCOMPARE(countSpy.count(), 1);
}

void TestSystem::asyncRunnerGenerationCancellation()
{
    QThreadPool *pool = QThreadPool::globalInstance();
    const int prevMaxThreads = pool->maxThreadCount();
    if (prevMaxThreads < 4)
        pool->setMaxThreadCount(4);
    auto restoreThreads = qScopeGuard([&]() {
        pool->waitForDone(5000);
        if (prevMaxThreads < 4)
            pool->setMaxThreadCount(prevMaxThreads);
    });

    struct Gate
    {
        QMutex mutex;
        QWaitCondition startedCond;
        QWaitCondition releaseCond;
        QWaitCondition finishedCond;
        bool started = false;
        bool released = false;
        bool finished = false;

        void markStartedAndWait()
        {
            QMutexLocker lock(&mutex);
            started = true;
            startedCond.wakeAll();
            while (!released) {
                if (!releaseCond.wait(&mutex, 5000))
                    break;
            }
        }

        void markFinished()
        {
            QMutexLocker lock(&mutex);
            finished = true;
            finishedCond.wakeAll();
        }

        bool waitStarted(int timeoutMs = 3000)
        {
            QMutexLocker lock(&mutex);
            while (!started) {
                if (!startedCond.wait(&mutex, timeoutMs))
                    return false;
            }
            return true;
        }

        void release()
        {
            QMutexLocker lock(&mutex);
            released = true;
            releaseCond.wakeAll();
        }

        bool waitFinished(int timeoutMs = 3000)
        {
            QMutexLocker lock(&mutex);
            while (!finished) {
                if (!finishedCond.wait(&mutex, timeoutMs))
                    return false;
            }
            return true;
        }
    };

    const QThread *guiThread = QThread::currentThread();

    // 1. Single task runs off-thread and delivers callback on owner's thread
    {
        QObject owner;
        LerpAsync::Runner runner(&owner);

        bool done = false;
        int value = 0;
        const QThread *workThread = nullptr;
        const QThread *doneThread = nullptr;

        runner.run(
            QStringLiteral("single"),
            [&]() {
                workThread = QThread::currentThread();
                return 42;
            },
            [&](int result) {
                doneThread = QThread::currentThread();
                value = result;
                done = true;
            });

        QTRY_COMPARE_WITH_TIMEOUT(done, true, 3000);
        QCOMPARE(value, 42);
        QCOMPARE(doneThread, guiThread);
        QVERIFY(workThread != nullptr);
        QVERIFY(workThread != guiThread);
    }

    // 2. Superseding task on same slot drops slow stale result
    {
        QObject owner;
        LerpAsync::Runner runner(&owner);

        auto slowGate = std::make_shared<Gate>();
        QList<int> received;

        runner.run(
            QStringLiteral("slot"),
            [slowGate]() {
                slowGate->markStartedAndWait();
                slowGate->markFinished();
                return 100;
            },
            [&](int result) { received.append(result); });

        QVERIFY(slowGate->waitStarted());

        // Immediately supersede on the same slot with a fast task.
        runner.run(
            QStringLiteral("slot"),
            []() { return 200; },
            [&](int result) { received.append(result); });

        QTRY_COMPARE_WITH_TIMEOUT(received.size(), 1, 3000);
        QCOMPARE(received.at(0), 200);

        slowGate->release();
        QVERIFY(slowGate->waitFinished());
        QCoreApplication::processEvents();
        QTest::qWait(30);
        QCOMPARE(received, QList<int>{200});
    }

    // 3. cancel("slot") and cancelAll() drop in-flight callbacks cleanly
    {
        QObject owner;
        LerpAsync::Runner runner(&owner);

        auto gateA = std::make_shared<Gate>();
        int callbackA = 0;
        runner.run(
            QStringLiteral("slotA"),
            [gateA]() {
                gateA->markStartedAndWait();
                gateA->markFinished();
                return 1;
            },
            [&](int) { ++callbackA; });

        QVERIFY(gateA->waitStarted());
        runner.cancel(QStringLiteral("slotA"));
        gateA->release();
        QVERIFY(gateA->waitFinished());
        QCoreApplication::processEvents();
        QTest::qWait(30);
        QCOMPARE(callbackA, 0);

        auto gateB = std::make_shared<Gate>();
        auto gateC = std::make_shared<Gate>();
        int callbackB = 0;
        int callbackC = 0;
        runner.run(
            QStringLiteral("slotB"),
            [gateB]() {
                gateB->markStartedAndWait();
                gateB->markFinished();
                return 2;
            },
            [&](int) { ++callbackB; });
        runner.run(
            QStringLiteral("slotC"),
            [gateC]() {
                gateC->markStartedAndWait();
                gateC->markFinished();
                return 3;
            },
            [&](int) { ++callbackC; });

        QVERIFY(gateB->waitStarted());
        QVERIFY(gateC->waitStarted());
        runner.cancelAll();
        gateB->release();
        gateC->release();
        QVERIFY(gateB->waitFinished());
        QVERIFY(gateC->waitFinished());
        QCoreApplication::processEvents();
        QTest::qWait(30);
        QCOMPARE(callbackB, 0);
        QCOMPARE(callbackC, 0);
    }

    // 4. Destroying the owner QObject while a worker is still running drops callback safely
    {
        struct AsyncOwner : QObject
        {
            LerpAsync::Runner runner{this};
        };

        auto gateD = std::make_shared<Gate>();
        auto callbackInvoked = std::make_shared<std::atomic<bool>>(false);

        auto owner = std::make_unique<AsyncOwner>();
        owner->runner.run(
            QStringLiteral("destroy"),
            [gateD]() {
                gateD->markStartedAndWait();
                gateD->markFinished();
                return 999;
            },
            [callbackInvoked](int) { callbackInvoked->store(true, std::memory_order_relaxed); });

        QVERIFY(gateD->waitStarted());
        owner.reset();
        gateD->release();
        QVERIFY(gateD->waitFinished());
        QCoreApplication::processEvents();
        QTest::qWait(30);
        QCOMPARE(callbackInvoked->load(std::memory_order_relaxed), false);
    }
}

void TestSystem::sysHelperValidatorsAndPolkitAuth()
{
    // 1. SysHelper::isValidBatteryName
    QVERIFY(SysHelper::isValidBatteryName(QStringLiteral("BAT0")));
    QVERIFY(SysHelper::isValidBatteryName(QStringLiteral("BATT")));
    QVERIFY(SysHelper::isValidBatteryName(QStringLiteral("BAT1")));
    QVERIFY(SysHelper::isValidBatteryName(QStringLiteral("macsmc-battery")));
    QVERIFY(SysHelper::isValidBatteryName(QStringLiteral("BAT_0.1")));
    QVERIFY(SysHelper::isValidBatteryName(QString(255, QLatin1Char('A'))));

    QVERIFY(!SysHelper::isValidBatteryName(QString()));
    QVERIFY(!SysHelper::isValidBatteryName(QStringLiteral(".")));
    QVERIFY(!SysHelper::isValidBatteryName(QStringLiteral("..")));
    QVERIFY(!SysHelper::isValidBatteryName(QStringLiteral("../foo")));
    QVERIFY(!SysHelper::isValidBatteryName(QStringLiteral("../etc/passwd")));
    QVERIFY(!SysHelper::isValidBatteryName(QStringLiteral("BAT/0")));
    QVERIFY(!SysHelper::isValidBatteryName(QStringLiteral("-BAT0")));
    QVERIFY(!SysHelper::isValidBatteryName(QStringLiteral("BAT 0")));
    QVERIFY(!SysHelper::isValidBatteryName(QStringLiteral("BAT0\n")));
    QVERIFY(!SysHelper::isValidBatteryName(QStringLiteral("BAT0\x01")));
    QVERIFY(!SysHelper::isValidBatteryName(QString(256, QLatin1Char('A'))));

    // 2. SysHelper::rewriteUfwBeforeRules (idempotent toggle preserving comments & unrelated rules)
    const QByteArray sampleRules = QByteArrayLiteral(
        "# ok icmp codes for INPUT\n"
        "-A ufw-before-input -p icmp --icmp-type destination-unreachable -j ACCEPT\n"
        "# -A ufw-before-input -p icmp --icmp-type echo-request -j ACCEPT\n"
        "-A ufw-before-input -p icmp --icmp-type echo-request -j ACCEPT\n"
        "-A ufw-before-input -p icmp --icmp-type time-exceeded -j ACCEPT\r\n"
        "COMMIT\n");
    const QByteArray expectedStealth = QByteArrayLiteral(
        "# ok icmp codes for INPUT\n"
        "-A ufw-before-input -p icmp --icmp-type destination-unreachable -j ACCEPT\n"
        "# -A ufw-before-input -p icmp --icmp-type echo-request -j ACCEPT\n"
        "-A ufw-before-input -p icmp --icmp-type echo-request -j DROP\n"
        "-A ufw-before-input -p icmp --icmp-type time-exceeded -j ACCEPT\r\n"
        "COMMIT\n");

    const QByteArray stealthOnce = SysHelper::rewriteUfwBeforeRules(sampleRules, true);
    QCOMPARE(stealthOnce, expectedStealth);
    QCOMPARE(SysHelper::rewriteUfwBeforeRules(stealthOnce, true), expectedStealth);

    const QByteArray unstealthOnce = SysHelper::rewriteUfwBeforeRules(stealthOnce, false);
    QCOMPARE(unstealthOnce, sampleRules);
    QCOMPARE(SysHelper::rewriteUfwBeforeRules(unstealthOnce, false), sampleRules);

    QCOMPARE(SysHelper::ufwDefaultIncomingArgs(true),
             (QStringList{QStringLiteral("default"), QStringLiteral("deny"), QStringLiteral("incoming")}));
    QCOMPARE(SysHelper::ufwDefaultIncomingArgs(false),
             (QStringList{QStringLiteral("default"), QStringLiteral("allow"), QStringLiteral("incoming")}));

    {
        ScopedEnvVar envBus("LERP_SYSHELPER_BUS", "session");
        QCOMPARE(SysHelper::defaultBus().name(), QDBusConnection::sessionBus().name());
    }

    if (!QDBusConnection::sessionBus().isConnected())
        QSKIP("session D-Bus is unavailable");

    qDBusRegisterMetaType<QMap<QString, QString>>();
    qDBusRegisterMetaType<TestPolkitSubject>();
    qDBusRegisterMetaType<TestPolkitAuthResult>();

    // 3. Real SysHelper + mock org.freedesktop.PolicyKit1 on dedicated session-bus threads
    {
        struct MockPolkitThread : QThread
        {
            QString connName;
            QMutex readyMutex;
            QWaitCondition readyCond;
            bool initialized = false;
            bool ready = false;
            MockPolkitAuthority *authority = nullptr;

            void run() override
            {
                QDBusConnection bus =
                    QDBusConnection::connectToBus(QDBusConnection::SessionBus, connName);
                MockPolkitAuthority mock;
                authority = &mock;

                const QString svc = QStringLiteral("org.freedesktop.PolicyKit1");
                const QString path = QStringLiteral("/org/freedesktop/PolicyKit1/Authority");

                bool objReg = false;
                bool svcReg = false;
                auto cleanup = qScopeGuard([&]() {
                    if (bus.isConnected()) {
                        if (svcReg)
                            bus.unregisterService(svc);
                        if (objReg)
                            bus.unregisterObject(path);
                    }
                    authority = nullptr;
                    bus = QDBusConnection(QString());
                    QDBusConnection::disconnectFromBus(connName);
                });

                const bool ok = bus.isConnected()
                    && (objReg = bus.registerObject(path, &mock, QDBusConnection::ExportAllSlots))
                    && (svcReg = bus.registerService(svc));

                {
                    QMutexLocker lock(&readyMutex);
                    ready = ok;
                    initialized = true;
                    readyCond.wakeAll();
                }

                if (ok)
                    exec();
            }
        };

        struct RealSysHelperThread : QThread
        {
            QString connName;
            QMutex readyMutex;
            QWaitCondition readyCond;
            bool initialized = false;
            bool ready = false;

            void run() override
            {
                QDBusConnection bus =
                    QDBusConnection::connectToBus(QDBusConnection::SessionBus, connName);
                SysHelper helper(bus);
                helper.setIdleTimeoutMs(0);

                const QString svc = QString::fromLatin1(SysHelper::kServiceName);
                const QString path = QString::fromLatin1(SysHelper::kObjectPath);

                bool objReg = false;
                bool svcReg = false;
                auto cleanup = qScopeGuard([&]() {
                    if (bus.isConnected()) {
                        if (svcReg)
                            bus.unregisterService(svc);
                        if (objReg)
                            bus.unregisterObject(path);
                    }
                    bus = QDBusConnection(QString());
                    QDBusConnection::disconnectFromBus(connName);
                });

                const bool ok = bus.isConnected()
                    && (objReg = bus.registerObject(path, &helper,
                                                    QDBusConnection::ExportScriptableSlots))
                    && (svcReg = bus.registerService(svc));

                {
                    QMutexLocker lock(&readyMutex);
                    ready = ok;
                    initialized = true;
                    readyCond.wakeAll();
                }

                if (ok)
                    exec();
            }
        };

        MockPolkitThread polkitThread;
        polkitThread.connName =
            QStringLiteral("lerp-mock-polkit-p%1").arg(QCoreApplication::applicationPid());
        polkitThread.start();
        auto stopPolkit = qScopeGuard([&]() {
            polkitThread.quit();
            polkitThread.wait(3000);
        });
        {
            QMutexLocker lock(&polkitThread.readyMutex);
            while (!polkitThread.initialized)
                polkitThread.readyCond.wait(&polkitThread.readyMutex, 3000);
        }
        QVERIFY(polkitThread.ready);

        RealSysHelperThread helperThread;
        helperThread.connName =
            QStringLiteral("lerp-real-syshelper-p%1").arg(QCoreApplication::applicationPid());
        helperThread.start();
        auto stopHelper = qScopeGuard([&]() {
            helperThread.quit();
            helperThread.wait(3000);
        });
        {
            QMutexLocker lock(&helperThread.readyMutex);
            while (!helperThread.initialized)
                helperThread.readyCond.wait(&helperThread.readyMutex, 3000);
        }
        QVERIFY(helperThread.ready);

        auto onPolkit = [&](auto fn) {
            QMetaObject::invokeMethod(polkitThread.authority, std::move(fn),
                                      Qt::BlockingQueuedConnection);
        };

        auto callHelper = [](const QString &method, const QVariantList &args) -> QDBusMessage {
            QDBusMessage msg = QDBusMessage::createMethodCall(
                QString::fromLatin1(SysHelper::kServiceName),
                QString::fromLatin1(SysHelper::kObjectPath),
                QString::fromLatin1(SysHelper::kInterfaceName),
                method);
            msg.setArguments(args);
            return QDBusConnection::sessionBus().call(msg, QDBus::Block, 5000);
        };

        // Polkit denies -> AccessDenied for all privileged methods
        onPolkit([&]() { polkitThread.authority->authorizeNext = false; });

        const QDBusMessage deniedCharge =
            callHelper(QStringLiteral("SetChargeThreshold"), {QStringLiteral("BAT0"), 80u});
        QCOMPARE(deniedCharge.type(), QDBusMessage::ErrorMessage);
        QCOMPARE(deniedCharge.errorName(), QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"));

        int polkitCalls = 0;
        QString actionId;
        QString subjectKind;
        QString callerName;
        quint32 flags = 0;
        onPolkit([&]() {
            polkitCalls = polkitThread.authority->callCount;
            actionId = polkitThread.authority->lastActionId;
            subjectKind = polkitThread.authority->lastSubjectKind;
            callerName = polkitThread.authority->lastCallerName;
            flags = polkitThread.authority->lastFlags;
        });
        QCOMPARE(polkitCalls, 1);
        QCOMPARE(actionId, QString::fromLatin1(SysHelper::kActionChargeThreshold));
        QCOMPARE(subjectKind, QStringLiteral("system-bus-name"));
        QVERIFY(!callerName.isEmpty());
        QCOMPARE(flags, 1u);

        const QDBusMessage deniedUfw =
            callHelper(QStringLiteral("SetUfwEnabled"), {true});
        QCOMPARE(deniedUfw.type(), QDBusMessage::ErrorMessage);
        QCOMPARE(deniedUfw.errorName(), QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"));
        onPolkit([&]() { actionId = polkitThread.authority->lastActionId; });
        QCOMPARE(actionId, QString::fromLatin1(SysHelper::kActionFirewall));

        const QDBusMessage deniedOpts =
            callHelper(QStringLiteral("SetUfwOptions"), {true, true, true});
        QCOMPARE(deniedOpts.type(), QDBusMessage::ErrorMessage);
        QCOMPARE(deniedOpts.errorName(), QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"));

        // Polkit approves -> invalid battery name and invalid thresholds rejected cleanly
        onPolkit([&]() { polkitThread.authority->authorizeNext = true; });

        const QDBusMessage badBat = callHelper(
            QStringLiteral("SetChargeThreshold"), {QStringLiteral("../etc/passwd"), 80u});
        QCOMPARE(badBat.type(), QDBusMessage::ErrorMessage);
        QCOMPARE(badBat.errorName(), QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"));

        const QDBusMessage badSlashBat = callHelper(
            QStringLiteral("SetChargeThreshold"), {QStringLiteral("BAT/0"), 80u});
        QCOMPARE(badSlashBat.type(), QDBusMessage::ErrorMessage);
        QCOMPARE(badSlashBat.errorName(), QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"));

        const QDBusMessage tooHigh = callHelper(
            QStringLiteral("SetChargeThreshold"), {QStringLiteral("BAT0"), 150u});
        QCOMPARE(tooHigh.type(), QDBusMessage::ErrorMessage);
        QCOMPARE(tooHigh.errorName(), QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"));

        const QDBusMessage tooLow = callHelper(
            QStringLiteral("SetChargeThreshold"), {QStringLiteral("BAT0"), 0u});
        QCOMPARE(tooLow.type(), QDBusMessage::ErrorMessage);
        QCOMPARE(tooLow.errorName(), QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"));

        // Valid args pass Polkit and argument validation and reach sysfs open (never AccessDenied/InvalidArgs)
        const QDBusMessage validCharge = callHelper(
            QStringLiteral("SetChargeThreshold"), {QStringLiteral("BAT0"), 80u});
        if (validCharge.type() == QDBusMessage::ErrorMessage) {
            QVERIFY(validCharge.errorName()
                    != QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"));
            QVERIFY(validCharge.errorName()
                    != QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"));
        }
    }

    // 4. Bridges calling mock org.lerp.SysHelper on session bus never spawn pkexec on AccessDenied or success
    {
        QTemporaryDir binDir;
        QVERIFY(binDir.isValid());
        const QString canaryPath = binDir.filePath(QStringLiteral("pkexec-invoked"));
        const QString fakePkexec = binDir.filePath(QStringLiteral("pkexec"));
        QVERIFY(writeBytes(
            fakePkexec,
            QByteArrayLiteral("#!/bin/sh\necho invoked > \"") + canaryPath.toUtf8()
                + QByteArrayLiteral("\"\nexit 1\n")));
        QCOMPARE(::chmod(QFile::encodeName(fakePkexec).constData(), 0755), 0);

        struct MockSysHelperThread : QThread
        {
            QString connName;
            QMutex readyMutex;
            QWaitCondition readyCond;
            bool initialized = false;
            bool ready = false;
            MockSysHelper *helper = nullptr;

            void run() override
            {
                QDBusConnection bus =
                    QDBusConnection::connectToBus(QDBusConnection::SessionBus, connName);
                MockSysHelper mock;
                helper = &mock;

                const QString svc = QString::fromLatin1(SysHelper::kServiceName);
                const QString path = QString::fromLatin1(SysHelper::kObjectPath);

                bool objReg = false;
                bool svcReg = false;
                auto cleanup = qScopeGuard([&]() {
                    if (bus.isConnected()) {
                        if (svcReg)
                            bus.unregisterService(svc);
                        if (objReg)
                            bus.unregisterObject(path);
                    }
                    helper = nullptr;
                    bus = QDBusConnection(QString());
                    QDBusConnection::disconnectFromBus(connName);
                });

                const bool ok = bus.isConnected()
                    && (objReg = bus.registerObject(path, &mock,
                                                    QDBusConnection::ExportScriptableSlots))
                    && (svcReg = bus.registerService(svc));

                {
                    QMutexLocker lock(&readyMutex);
                    ready = ok;
                    initialized = true;
                    readyCond.wakeAll();
                }

                if (ok)
                    exec();
            }
        };

        MockSysHelperThread server;
        server.connName =
            QStringLiteral("lerp-mock-syshelper-p%1").arg(QCoreApplication::applicationPid());
        server.start();
        auto stopServer = qScopeGuard([&]() {
            server.quit();
            server.wait(3000);
        });
        {
            QMutexLocker lock(&server.readyMutex);
            while (!server.initialized)
                server.readyCond.wait(&server.readyMutex, 3000);
        }
        QVERIFY(server.ready);

        auto onHelper = [&](auto fn) {
            QMetaObject::invokeMethod(server.helper, std::move(fn), Qt::BlockingQueuedConnection);
        };

        ScopedEnvVar envPath("PATH", binDir.path().toUtf8());
        ScopedEnvVar envSecBus("LERP_SECURITY_BUS", "session");
        ScopedEnvVar envPowerBus("LERP_POWER_BUS", "session");

        // SecurityBridge::setFirewallEnabled / setFirewallOptions -> AccessDenied does not fall back to pkexec
        SecurityBridge secBridge;
        QSignalSpy secOpSpy(&secBridge, &SecurityBridge::operationFinished);
        QSignalSpy fwChangedSpy(&secBridge, &SecurityBridge::firewallChanged);

        onHelper([&]() { server.helper->denyNext = true; });
        secBridge.setFirewallEnabled(QStringLiteral("ufw"), true);
        QTRY_COMPARE_WITH_TIMEOUT(secOpSpy.count(), 1, 2000);
        QCOMPARE(secOpSpy.at(0).at(0).toString(), QStringLiteral("setFirewallEnabled"));
        QCOMPARE(secOpSpy.at(0).at(1).toBool(), false);
        QCOMPARE(secOpSpy.at(0).at(2).toString(), QStringLiteral("Authentication was cancelled."));
        QCOMPARE(fwChangedSpy.count(), 0);
        QVERIFY(!QFileInfo::exists(canaryPath));

        int ufwEnabledCalls = 0;
        bool lastUfwEnabled = false;
        bool lastPolkit = false;
        onHelper([&]() {
            ufwEnabledCalls = server.helper->ufwEnabledCalls;
            lastUfwEnabled = server.helper->lastUfwEnabled;
            lastPolkit = server.helper->lastPolkit;
        });
        QCOMPARE(ufwEnabledCalls, 1);
        QCOMPARE(lastUfwEnabled, true);
        QCOMPARE(lastPolkit, true);

        // SecurityBridge::setFirewallEnabled -> success emits operationFinished(true, "") without pkexec
        secOpSpy.clear();
        onHelper([&]() { server.helper->denyNext = false; });
        secBridge.setFirewallEnabled(QStringLiteral("ufw"), false);
        QTRY_COMPARE_WITH_TIMEOUT(secOpSpy.count(), 1, 2000);
        QCOMPARE(secOpSpy.at(0).at(0).toString(), QStringLiteral("setFirewallEnabled"));
        QCOMPARE(secOpSpy.at(0).at(1).toBool(), true);
        QCOMPARE(secOpSpy.at(0).at(2).toString(), QString());
        QCOMPARE(fwChangedSpy.count(), 1);
        QVERIFY(!QFileInfo::exists(canaryPath));

        // SecurityBridge::setFirewallOptions -> AccessDenied and success without pkexec
        secOpSpy.clear();
        onHelper([&]() { server.helper->denyNext = true; });
        secBridge.setFirewallOptions(QStringLiteral("ufw"), true, true, false);
        QTRY_COMPARE_WITH_TIMEOUT(secOpSpy.count(), 1, 2000);
        QCOMPARE(secOpSpy.at(0).at(0).toString(), QStringLiteral("setFirewallOptions"));
        QCOMPARE(secOpSpy.at(0).at(1).toBool(), false);
        QCOMPARE(secOpSpy.at(0).at(2).toString(), QStringLiteral("Authentication was cancelled."));
        QVERIFY(!QFileInfo::exists(canaryPath));

        secOpSpy.clear();
        onHelper([&]() { server.helper->denyNext = false; });
        secBridge.setFirewallOptions(QStringLiteral("ufw"), true, false, true);
        QTRY_COMPARE_WITH_TIMEOUT(secOpSpy.count(), 1, 2000);
        QCOMPARE(secOpSpy.at(0).at(0).toString(), QStringLiteral("setFirewallOptions"));
        QCOMPARE(secOpSpy.at(0).at(1).toBool(), true);
        QCOMPARE(secOpSpy.at(0).at(2).toString(), QString());
        QVERIFY(!QFileInfo::exists(canaryPath));

        secOpSpy.clear();
        onHelper([&]() { server.helper->denyNext = false; });
        secBridge.setFirewallOptions(QStringLiteral("ufw"), false, false, false);
        QTRY_COMPARE_WITH_TIMEOUT(secOpSpy.count(), 1, 2000);
        QCOMPARE(secOpSpy.at(0).at(0).toString(), QStringLiteral("setFirewallOptions"));
        QCOMPARE(secOpSpy.at(0).at(1).toBool(), true);
        QCOMPARE(secOpSpy.at(0).at(2).toString(), QString());
        bool lastBlockAll = true;
        onHelper([&]() { lastBlockAll = server.helper->lastBlockAll; });
        QCOMPARE(lastBlockAll, false);
        QVERIFY(!QFileInfo::exists(canaryPath));

        // PowerBridge::setChargeThreshold rejects env-overridden sysfs paths before SysHelper/pkexec
        QTemporaryDir fakeSysfs;
        QVERIFY(fakeSysfs.isValid());
        QVERIFY(makeDevice(fakeSysfs.path(), QStringLiteral("BAT0")));
        QVERIFY(writeAttribute(fakeSysfs.path(), QStringLiteral("BAT0"), QStringLiteral("type"), "Battery\n"));
        QVERIFY(writeAttribute(fakeSysfs.path(), QStringLiteral("BAT0"), QStringLiteral("present"), "1\n"));
        QVERIFY(writeAttribute(fakeSysfs.path(), QStringLiteral("BAT0"), QStringLiteral("capacity"), "70\n"));
        QVERIFY(writeAttribute(fakeSysfs.path(), QStringLiteral("BAT0"),
                               QStringLiteral("charge_control_end_threshold"), "80\n"));
        ScopedEnvVar envPowerRoot("LERP_POWER_SUPPLY_ROOT", fakeSysfs.path().toUtf8());

        PowerBridge powerBridge;
        QSignalSpy powerOpSpy(&powerBridge, &PowerBridge::operationFinished);
        powerBridge.setChargeThreshold(75);
        QCOMPARE(powerOpSpy.count(), 1);
        QCOMPARE(powerOpSpy.at(0).at(0).toString(), QStringLiteral("setChargeThreshold"));
        QCOMPARE(powerOpSpy.at(0).at(1).toBool(), false);
        int chargeCalls = 0;
        onHelper([&]() { chargeCalls = server.helper->chargeThresholdCalls; });
        QCOMPARE(chargeCalls, 0);
        QVERIFY(!QFileInfo::exists(canaryPath));
    }
}

void TestSystem::liveDbusSignalSubscriptions()
{
    if (!QDBusConnection::sessionBus().isConnected())
        QSKIP("session D-Bus is unavailable");

    qDBusRegisterMetaType<TestPermissionMap>();

    struct LiveSignalServerThread : QThread
    {
        QString connName;
        QMutex readyMutex;
        QWaitCondition readyCond;
        bool initialized = false;
        bool ready = false;
        MockSignalEmitter *emitter = nullptr;
        QStringList registeredServices;

        void run() override
        {
            QDBusConnection bus =
                QDBusConnection::connectToBus(QDBusConnection::SessionBus, connName);
            MockSignalEmitter localEmitter;
            emitter = &localEmitter;

            const QStringList services = {
                QStringLiteral("org.freedesktop.UPower"),
                QStringLiteral("org.freedesktop.impl.portal.PermissionStore"),
                QStringLiteral("org.fedoraproject.FirewallD1"),
            };

            auto cleanup = qScopeGuard([&]() {
                if (bus.isConnected()) {
                    for (const QString &svc : registeredServices)
                        bus.unregisterService(svc);
                }
                emitter = nullptr;
                bus = QDBusConnection(QString());
                QDBusConnection::disconnectFromBus(connName);
            });

            bool ok = bus.isConnected();
            if (ok) {
                for (const QString &svc : services) {
                    if (!bus.registerService(svc)) {
                        ok = false;
                        break;
                    }
                    registeredServices.append(svc);
                }
            }

            {
                QMutexLocker lock(&readyMutex);
                ready = ok;
                initialized = true;
                readyCond.wakeAll();
            }

            if (ok)
                exec();
        }
    };

    LiveSignalServerThread server;
    server.connName =
        QStringLiteral("lerp-live-signals-p%1").arg(QCoreApplication::applicationPid());
    server.start();
    auto stopServer = qScopeGuard([&]() {
        server.quit();
        server.wait(3000);
    });

    {
        QMutexLocker lock(&server.readyMutex);
        while (!server.initialized)
            server.readyCond.wait(&server.readyMutex, 3000);
    }
    QVERIFY(server.ready);

    auto sendFromServer = [&](const QDBusMessage &msg) {
        QMetaObject::invokeMethod(
            server.emitter,
            [connName = server.connName, msg]() { QDBusConnection(connName).send(msg); },
            Qt::BlockingQueuedConnection);
    };

    // 1. PowerBridge::subscribe() reacts to UPower DeviceAdded, DeviceRemoved, and Device PropertiesChanged
    {
        ScopedEnvVar envPowerBus("LERP_POWER_BUS", "session");

        PowerBridge powerBridge;
        powerBridge.subscribe();
        powerBridge.subscribe();

        QSignalSpy batterySpy(&powerBridge, &PowerBridge::batteryChanged);
        const QDBusObjectPath devPath(QStringLiteral("/org/freedesktop/UPower/devices/battery_BAT0"));

        QDBusMessage addedSig = QDBusMessage::createSignal(
            QStringLiteral("/org/freedesktop/UPower"),
            QStringLiteral("org.freedesktop.UPower"),
            QStringLiteral("DeviceAdded"));
        addedSig << QVariant::fromValue(devPath);
        sendFromServer(addedSig);
        QTRY_COMPARE_WITH_TIMEOUT(batterySpy.count(), 1, 2000);

        QDBusMessage removedSig = QDBusMessage::createSignal(
            QStringLiteral("/org/freedesktop/UPower"),
            QStringLiteral("org.freedesktop.UPower"),
            QStringLiteral("DeviceRemoved"));
        removedSig << QVariant::fromValue(devPath);
        sendFromServer(removedSig);
        QTRY_COMPARE_WITH_TIMEOUT(batterySpy.count(), 2, 2000);

        QDBusMessage propSig = QDBusMessage::createSignal(
            devPath.path(),
            QStringLiteral("org.freedesktop.DBus.Properties"),
            QStringLiteral("PropertiesChanged"));
        propSig << QStringLiteral("org.freedesktop.UPower.Device")
                << QVariantMap{{QStringLiteral("Percentage"), 75.0}}
                << QStringList{};
        sendFromServer(propSig);
        QTRY_COMPARE_WITH_TIMEOUT(batterySpy.count(), 3, 2000);

        // Unrelated interface or empty change set should not trigger batteryChanged()
        QDBusMessage ignoredPropSig = QDBusMessage::createSignal(
            devPath.path(),
            QStringLiteral("org.freedesktop.DBus.Properties"),
            QStringLiteral("PropertiesChanged"));
        ignoredPropSig << QStringLiteral("org.freedesktop.UPower")
                       << QVariantMap{{QStringLiteral("OnBattery"), true}}
                       << QStringList{};
        sendFromServer(ignoredPropSig);
        QTest::qWait(50);
        QCOMPARE(batterySpy.count(), 3);
    }

    // 2. SecurityBridge::subscribe() reacts to PermissionStore Changed and FirewallD1 Reloaded / DefaultZoneChanged
    {
        ScopedEnvVar envSecBus("LERP_SECURITY_BUS", "session");

        SecurityBridge secBridge;
        secBridge.subscribe();
        secBridge.subscribe();

        QSignalSpy privacySpy(&secBridge, &SecurityBridge::privacyChanged);
        QSignalSpy firewallSpy(&secBridge, &SecurityBridge::firewallChanged);

        QDBusMessage permSig = QDBusMessage::createSignal(
            QStringLiteral("/org/freedesktop/impl/portal/PermissionStore"),
            QStringLiteral("org.freedesktop.impl.portal.PermissionStore"),
            QStringLiteral("Changed"));
        permSig << QStringLiteral("devices")
                << QStringLiteral("camera")
                << false
                << QVariant::fromValue(QDBusVariant(QString()))
                << QVariant::fromValue(TestPermissionMap{});
        sendFromServer(permSig);
        QTRY_COMPARE_WITH_TIMEOUT(privacySpy.count(), 1, 2000);
        QCOMPARE(firewallSpy.count(), 0);

        QDBusMessage reloadedSig = QDBusMessage::createSignal(
            QStringLiteral("/org/fedoraproject/FirewallD1"),
            QStringLiteral("org.fedoraproject.FirewallD1"),
            QStringLiteral("Reloaded"));
        sendFromServer(reloadedSig);
        QTRY_COMPARE_WITH_TIMEOUT(firewallSpy.count(), 1, 2000);

        QDBusMessage zoneSig = QDBusMessage::createSignal(
            QStringLiteral("/org/fedoraproject/FirewallD1"),
            QStringLiteral("org.fedoraproject.FirewallD1"),
            QStringLiteral("DefaultZoneChanged"));
        zoneSig << QStringLiteral("drop");
        sendFromServer(zoneSig);
        QTRY_COMPARE_WITH_TIMEOUT(firewallSpy.count(), 2, 2000);

        // Empty table or empty zone signals are ignored cleanly
        QDBusMessage emptyPermSig = QDBusMessage::createSignal(
            QStringLiteral("/org/freedesktop/impl/portal/PermissionStore"),
            QStringLiteral("org.freedesktop.impl.portal.PermissionStore"),
            QStringLiteral("Changed"));
        emptyPermSig << QString();
        sendFromServer(emptyPermSig);

        QDBusMessage emptyZoneSig = QDBusMessage::createSignal(
            QStringLiteral("/org/fedoraproject/FirewallD1"),
            QStringLiteral("org.fedoraproject.FirewallD1"),
            QStringLiteral("DefaultZoneChanged"));
        emptyZoneSig << QString();
        sendFromServer(emptyZoneSig);

        QTest::qWait(50);
        QCOMPARE(privacySpy.count(), 1);
        QCOMPARE(firewallSpy.count(), 2);
    }
}

void TestSystem::asyncRefreshAndReactiveModels()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString efiDir = temp.filePath(QStringLiteral("efivars"));
    const QString etcDir = temp.filePath(QStringLiteral("etc"));
    const QString pamDir = temp.filePath(QStringLiteral("pam"));
    const QString powerDir = temp.filePath(QStringLiteral("power_supply"));
    const QString cfgDir = temp.filePath(QStringLiteral("config"));
    const QString dataDir = temp.filePath(QStringLiteral("data"));
    const QString stateDir = temp.filePath(QStringLiteral("state"));
    const QString emptyBinDir = temp.filePath(QStringLiteral("empty-bin"));
    QVERIFY(QDir().mkpath(efiDir));
    QVERIFY(QDir().mkpath(etcDir));
    QVERIFY(QDir().mkpath(pamDir));
    QVERIFY(QDir().mkpath(powerDir));
    QVERIFY(QDir().mkpath(cfgDir));
    QVERIFY(QDir().mkpath(dataDir));
    QVERIFY(QDir().mkpath(stateDir));
    QVERIFY(QDir().mkpath(emptyBinDir));

    writeFile(etcDir + QStringLiteral("/group"),
              "wheel:x:10:alice\n");
    writeFile(etcDir + QStringLiteral("/passwd"),
              "alice:x:1001:1001:Alice User:/home/user:/bin/bash\n"
              "bob:x:1002:1002:Bob User:/home/you:/bin/zsh\n");

    ScopedEnvVar envCfg("XDG_CONFIG_HOME", cfgDir.toUtf8());
    ScopedEnvVar envData("XDG_DATA_HOME", dataDir.toUtf8());
    ScopedEnvVar envState("XDG_STATE_HOME", stateDir.toUtf8());
    ScopedEnvVar envPath("PATH", emptyBinDir.toUtf8());
    ScopedEnvVar envSkipGs("LERP_SKIP_GSETTINGS", "1");
    ScopedEnvVar envHyprSock("LERP_HYPR_SOCKET", temp.filePath(QStringLiteral("missing-hypr.sock")).toUtf8());
    ScopedEnvVar envSpdSock("LERP_SPEECHD_SOCKET", temp.filePath(QStringLiteral("missing-spd.sock")).toUtf8());
    ScopedEnvVar envSecBus("LERP_SECURITY_BUS", "session");
    ScopedEnvVar envEfi("LERP_EFIVARS_ROOT", efiDir.toUtf8());
    ScopedEnvVar envEtc("LERP_ETC_ROOT", etcDir.toUtf8());
    ScopedEnvVar envPam("LERP_PAM_DIR", pamDir.toUtf8());
    ScopedEnvVar envPowerBus("LERP_POWER_BUS", "session");
    ScopedEnvVar envPowerRoot("LERP_POWER_SUPPLY_ROOT", powerDir.toUtf8());
    ScopedEnvVar envAccountsBus("LERP_ACCOUNTS_BUS", "session");
    ScopedEnvVar envAccountsSvc("LERP_ACCOUNTS_SERVICE", "org.lerp.test.nonexistent.accounts");
    ScopedEnvVar envSystemdBus("LERP_SYSTEMD_BUS", "session");
    ScopedEnvVar envTimedateSvc("LERP_TIMEDATE_SERVICE", "org.lerp.test.nonexistent.timedate1");
    ScopedEnvVar envHostnameSvc("LERP_HOSTNAME_SERVICE", "org.lerp.test.nonexistent.hostname1");
    ScopedEnvVar envLocaleSvc("LERP_LOCALE_SERVICE", "org.lerp.test.nonexistent.locale1");
    ScopedEnvVar envSystemdSvc("LERP_SYSTEMD_SERVICE", "org.lerp.test.nonexistent.systemd1");
    ScopedEnvVar envUDisksBus("LERP_UDISKS_BUS", "session");
    ScopedEnvVar envUDisksSvc("LERP_UDISKS_SERVICE", "org.lerp.test.nonexistent.udisks2");
    ScopedEnvVar envNetBus("LERP_NETWORK_BUS", "session");
    ScopedEnvVar envNmSvc("LERP_NM_SERVICE", "org.lerp.test.nonexistent.nm");
    ScopedEnvVar envBluezSvc("LERP_BLUEZ_SERVICE", "org.lerp.test.nonexistent.bluez");

    auto waitPool = qScopeGuard([&]() {
        QThreadPool::globalInstance()->waitForDone(5000);
        QCoreApplication::processEvents();
    });

    const QThread *guiThread = QThread::currentThread();

    // 1. SecurityBridge async refreshes
    {
        SecurityBridge bridge;
        const QThread *privThread = nullptr;
        const QThread *fpThread = nullptr;
        const QThread *fwThread = nullptr;
        connect(&bridge, &SecurityBridge::privacyReady, this,
                [&](const QVariantMap &) { privThread = QThread::currentThread(); });
        connect(&bridge, &SecurityBridge::fingerprintReady, this,
                [&](const QVariantMap &) { fpThread = QThread::currentThread(); });
        connect(&bridge, &SecurityBridge::firewallReady, this,
                [&](const QVariantMap &) { fwThread = QThread::currentThread(); });

        QSignalSpy privSpy(&bridge, &SecurityBridge::privacyReady);
        QSignalSpy fpSpy(&bridge, &SecurityBridge::fingerprintReady);
        QSignalSpy fwSpy(&bridge, &SecurityBridge::firewallReady);

        bridge.refreshPrivacy();
        bridge.refreshFingerprint();
        bridge.refreshFirewall();

        QTRY_COMPARE_WITH_TIMEOUT(privSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(fpSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(fwSpy.count(), 1, 5000);
        QCOMPARE(privThread, guiThread);
        QCOMPARE(fpThread, guiThread);
        QCOMPARE(fwThread, guiThread);
        QVERIFY(privSpy.at(0).at(0).toMap().contains(QStringLiteral("sbState")));
        QVERIFY(fpSpy.at(0).at(0).toMap().contains(QStringLiteral("pamEnabled")));
        QVERIFY(fwSpy.at(0).at(0).toMap().contains(QStringLiteral("backend")));

        bridge.cancelPending();
    }

    // 2. PowerBridge async refreshes
    {
        PowerBridge bridge;
        const QThread *batThread = nullptr;
        const QThread *profThread = nullptr;
        connect(&bridge, &PowerBridge::batteryReady, this,
                [&](const QVariantMap &) { batThread = QThread::currentThread(); });
        connect(&bridge, &PowerBridge::powerProfileReady, this,
                [&](const QVariantMap &) { profThread = QThread::currentThread(); });

        QSignalSpy batSpy(&bridge, &PowerBridge::batteryReady);
        QSignalSpy profSpy(&bridge, &PowerBridge::powerProfileReady);

        bridge.refreshBattery();
        bridge.refreshPowerProfile();

        QTRY_COMPARE_WITH_TIMEOUT(batSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(profSpy.count(), 1, 5000);
        QCOMPARE(batThread, guiThread);
        QCOMPARE(profThread, guiThread);
        QVERIFY(batSpy.at(0).at(0).toMap().contains(QStringLiteral("present")));
        QVERIFY(profSpy.at(0).at(0).toMap().contains(QStringLiteral("available")));

        bridge.cancelPending();
    }

    // 3. PrintersBridge async refresh + queuesModel
    {
        PrintersBridge bridge;
        auto *queuesModel = qobject_cast<KeyedListModel *>(bridge.queuesModel());
        QVERIFY(queuesModel != nullptr);

        const QThread *statusThread = nullptr;
        connect(&bridge, &PrintersBridge::statusReady, this,
                [&](const QVariantMap &) { statusThread = QThread::currentThread(); });
        QSignalSpy statusSpy(&bridge, &PrintersBridge::statusReady);

        bridge.refreshStatus();
        QTRY_COMPARE_WITH_TIMEOUT(statusSpy.count(), 1, 5000);
        QCOMPARE(statusThread, guiThread);
        const QVariantMap st = statusSpy.at(0).at(0).toMap();
        QVERIFY(st.contains(QStringLiteral("queues")));
        QCOMPARE(queuesModel->rowCount(), st.value(QStringLiteral("queues")).toList().size());

        bridge.cancelPending();
    }

    // 4. AccountsBridge async refresh + usersModel
    {
        AccountsBridge bridge;
        auto *usersModel = qobject_cast<KeyedListModel *>(bridge.usersModel());
        QVERIFY(usersModel != nullptr);

        const QThread *usersThread = nullptr;
        connect(&bridge, &AccountsBridge::usersReady, this,
                [&](const QVariantMap &) { usersThread = QThread::currentThread(); });
        QSignalSpy usersSpy(&bridge, &AccountsBridge::usersReady);

        bridge.refreshUsers();
        QTRY_COMPARE_WITH_TIMEOUT(usersSpy.count(), 1, 5000);
        QCOMPARE(usersThread, guiThread);
        const QVariantMap info = usersSpy.at(0).at(0).toMap();
        QVERIFY(info.contains(QStringLiteral("users")));
        const QVariantList users = info.value(QStringLiteral("users")).toList();
        QCOMPARE(users.size(), 2);
        QCOMPARE(usersModel->rowCount(), users.size());
        QCOMPARE(usersModel->toVariantList(), users);
        QCOMPARE(usersModel->data(usersModel->index(0), KeyedListModel::KeyRole).toString(),
                 users.at(0).toMap().value(QStringLiteral("uid")).toString());

        bridge.cancelPending();
    }

    // 5. SystemdBridge async refreshes (including unitStatus & timezones)
    {
        SystemdBridge bridge;
        const QThread *tdThread = nullptr;
        const QThread *tzThread = nullptr;
        const QThread *hnThread = nullptr;
        const QThread *locThread = nullptr;
        const QThread *shThread = nullptr;
        const QThread *unitThread = nullptr;
        connect(&bridge, &SystemdBridge::timedateReady, this,
                [&](const QVariantMap &) { tdThread = QThread::currentThread(); });
        connect(&bridge, &SystemdBridge::timezonesReady, this,
                [&](const QStringList &) { tzThread = QThread::currentThread(); });
        connect(&bridge, &SystemdBridge::hostnameReady, this,
                [&](const QVariantMap &) { hnThread = QThread::currentThread(); });
        connect(&bridge, &SystemdBridge::localeReady, this,
                [&](const QVariantMap &) { locThread = QThread::currentThread(); });
        connect(&bridge, &SystemdBridge::sharingReady, this,
                [&](const QVariantMap &) { shThread = QThread::currentThread(); });
        connect(&bridge, &SystemdBridge::unitStatusReady, this,
                [&](const QString &, const QVariantMap &) { unitThread = QThread::currentThread(); });

        QSignalSpy tdSpy(&bridge, &SystemdBridge::timedateReady);
        QSignalSpy tzSpy(&bridge, &SystemdBridge::timezonesReady);
        QSignalSpy hnSpy(&bridge, &SystemdBridge::hostnameReady);
        QSignalSpy locSpy(&bridge, &SystemdBridge::localeReady);
        QSignalSpy shSpy(&bridge, &SystemdBridge::sharingReady);
        QSignalSpy unitSpy(&bridge, &SystemdBridge::unitStatusReady);

        bridge.refreshTimedate();
        bridge.refreshTimezones();
        bridge.refreshHostname();
        bridge.refreshLocale();
        bridge.refreshSharing();
        bridge.refreshUnitStatus(QStringLiteral("sshd.service"));

        QTRY_COMPARE_WITH_TIMEOUT(tdSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(tzSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(hnSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(locSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(shSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(unitSpy.count(), 1, 5000);
        QCOMPARE(tdThread, guiThread);
        QCOMPARE(tzThread, guiThread);
        QCOMPARE(hnThread, guiThread);
        QCOMPARE(locThread, guiThread);
        QCOMPARE(shThread, guiThread);
        QCOMPARE(unitThread, guiThread);
        QCOMPARE(unitSpy.at(0).at(0).toString(), QStringLiteral("sshd.service"));
        QVERIFY(unitSpy.at(0).at(1).toMap().contains(QStringLiteral("exists")));

        bridge.cancelPending();

        // Immediate cancelPending() drops queued callbacks cleanly
        SystemdBridge cancelBridge;
        QSignalSpy cancelTzSpy(&cancelBridge, &SystemdBridge::timezonesReady);
        QSignalSpy cancelUnitSpy(&cancelBridge, &SystemdBridge::unitStatusReady);
        cancelBridge.refreshTimezones();
        cancelBridge.refreshUnitStatus(QStringLiteral("sshd.service"));
        cancelBridge.cancelPending();
        QThreadPool::globalInstance()->waitForDone(3000);
        QCoreApplication::processEvents();
        QCOMPARE(cancelTzSpy.count(), 0);
        QCOMPARE(cancelUnitSpy.count(), 0);
    }

    // 6. UDisks2Bridge async refreshes (volumes + diskSummary) + volumesModel
    {
        UDisks2Bridge bridge;
        auto *volumesModel = qobject_cast<KeyedListModel *>(bridge.volumesModel());
        QVERIFY(volumesModel != nullptr);

        const QThread *volThread = nullptr;
        const QThread *diskThread = nullptr;
        connect(&bridge, &UDisks2Bridge::volumesReady, this,
                [&](const QVariantList &) { volThread = QThread::currentThread(); });
        connect(&bridge, &UDisks2Bridge::diskSummaryReady, this,
                [&](const QVariantMap &) { diskThread = QThread::currentThread(); });
        QSignalSpy volSpy(&bridge, &UDisks2Bridge::volumesReady);
        QSignalSpy diskSpy(&bridge, &UDisks2Bridge::diskSummaryReady);

        bridge.refreshVolumes();
        bridge.refreshDiskSummary();
        QTRY_COMPARE_WITH_TIMEOUT(volSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(diskSpy.count(), 1, 5000);
        QCOMPARE(volThread, guiThread);
        QCOMPARE(diskThread, guiThread);
        QCOMPARE(volumesModel->rowCount(), volSpy.at(0).at(0).toList().size());
        const QVariantMap disk = diskSpy.at(0).at(0).toMap();
        QCOMPARE(disk.value(QStringLiteral("mount")).toString(), QStringLiteral("/"));
        QVERIFY(disk.contains(QStringLiteral("total")));
        QVERIFY(disk.contains(QStringLiteral("used")));

        bridge.cancelPending();

        UDisks2Bridge cancelBridge;
        QSignalSpy cancelDiskSpy(&cancelBridge, &UDisks2Bridge::diskSummaryReady);
        cancelBridge.refreshDiskSummary();
        cancelBridge.cancelPending();
        QThreadPool::globalInstance()->waitForDone(3000);
        QCoreApplication::processEvents();
        QCOMPARE(cancelDiskSpy.count(), 0);
    }

    // 7. NetworkBridge async refreshes + wifiModel / servicesModel / vpnModel
    {
        NetworkBridge bridge;
        auto *wifiModel = qobject_cast<KeyedListModel *>(bridge.wifiModel());
        auto *servicesModel = qobject_cast<KeyedListModel *>(bridge.servicesModel());
        auto *vpnModel = qobject_cast<KeyedListModel *>(bridge.vpnModel());
        QVERIFY(wifiModel != nullptr);
        QVERIFY(servicesModel != nullptr);
        QVERIFY(vpnModel != nullptr);

        const QThread *wsThread = nullptr;
        const QThread *advThread = nullptr;
        const QThread *wdThread = nullptr;
        const QThread *svcThread = nullptr;
        const QThread *vpnThread = nullptr;
        const QThread *vdThread = nullptr;
        const QThread *apThread = nullptr;
        const QThread *btThread = nullptr;
        connect(&bridge, &NetworkBridge::wifiStateReady, this,
                [&](const QVariantMap &) { wsThread = QThread::currentThread(); });
        connect(&bridge, &NetworkBridge::wifiAdvancedReady, this,
                [&](const QVariantMap &) { advThread = QThread::currentThread(); });
        connect(&bridge, &NetworkBridge::wifiDetailsReady, this,
                [&](const QString &, const QVariantMap &) { wdThread = QThread::currentThread(); });
        connect(&bridge, &NetworkBridge::servicesReady, this,
                [&](const QVariantList &) { svcThread = QThread::currentThread(); });
        connect(&bridge, &NetworkBridge::vpnListReady, this,
                [&](const QVariantList &) { vpnThread = QThread::currentThread(); });
        connect(&bridge, &NetworkBridge::vpnDetailsReady, this,
                [&](const QString &, const QVariantMap &) { vdThread = QThread::currentThread(); });
        connect(&bridge, &NetworkBridge::wifiAccessPointsReady, this,
                [&](const QVariantList &) { apThread = QThread::currentThread(); });
        connect(&bridge, &NetworkBridge::btInfoReady, this,
                [&](const QString &, const QVariantMap &) { btThread = QThread::currentThread(); });

        QSignalSpy wsSpy(&bridge, &NetworkBridge::wifiStateReady);
        QSignalSpy advSpy(&bridge, &NetworkBridge::wifiAdvancedReady);
        QSignalSpy wdSpy(&bridge, &NetworkBridge::wifiDetailsReady);
        QSignalSpy svcSpy(&bridge, &NetworkBridge::servicesReady);
        QSignalSpy vpnSpy(&bridge, &NetworkBridge::vpnListReady);
        QSignalSpy vdSpy(&bridge, &NetworkBridge::vpnDetailsReady);
        QSignalSpy apSpy(&bridge, &NetworkBridge::wifiAccessPointsReady);
        QSignalSpy btSpy(&bridge, &NetworkBridge::btInfoReady);

        bridge.refreshWifiState();
        bridge.refreshWifiAdvanced();
        bridge.refreshWifiDetails(QStringLiteral("ActiveNet"));
        bridge.refreshServices();
        bridge.refreshVpnList();
        bridge.refreshVpnDetails(QStringLiteral("CorpVPN"));
        bridge.refreshWifiAccessPoints();
        bridge.refreshBtInfo(QStringLiteral("AA:BB:CC:DD:EE:FF"));

        QTRY_COMPARE_WITH_TIMEOUT(wsSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(advSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(wdSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(svcSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(vpnSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(vdSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(apSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(btSpy.count(), 1, 5000);

        QCOMPARE(wsThread, guiThread);
        QCOMPARE(advThread, guiThread);
        QCOMPARE(wdThread, guiThread);
        QCOMPARE(svcThread, guiThread);
        QCOMPARE(vpnThread, guiThread);
        QCOMPARE(vdThread, guiThread);
        QCOMPARE(apThread, guiThread);
        QCOMPARE(btThread, guiThread);

        QCOMPARE(wdSpy.at(0).at(0).toString(), QStringLiteral("ActiveNet"));
        QCOMPARE(vdSpy.at(0).at(0).toString(), QStringLiteral("CorpVPN"));
        QCOMPARE(btSpy.at(0).at(0).toString(), QStringLiteral("AA:BB:CC:DD:EE:FF"));
        QVERIFY(advSpy.at(0).at(0).toMap().contains(QStringLiteral("available")));
        QCOMPARE(wifiModel->rowCount(), apSpy.at(0).at(0).toList().size());
        QCOMPARE(servicesModel->rowCount(), svcSpy.at(0).at(0).toList().size());
        QCOMPARE(vpnModel->rowCount(), vpnSpy.at(0).at(0).toList().size());

        bridge.cancelPending();

        NetworkBridge cancelBridge;
        QSignalSpy cancelAdvSpy(&cancelBridge, &NetworkBridge::wifiAdvancedReady);
        QSignalSpy cancelWdSpy(&cancelBridge, &NetworkBridge::wifiDetailsReady);
        QSignalSpy cancelVdSpy(&cancelBridge, &NetworkBridge::vpnDetailsReady);
        QSignalSpy cancelBtSpy(&cancelBridge, &NetworkBridge::btInfoReady);
        cancelBridge.refreshWifiAdvanced();
        cancelBridge.refreshWifiDetails(QStringLiteral("ActiveNet"));
        cancelBridge.refreshVpnDetails(QStringLiteral("CorpVPN"));
        cancelBridge.refreshBtInfo(QStringLiteral("AA:BB:CC:DD:EE:FF"));
        cancelBridge.cancelPending();
        QThreadPool::globalInstance()->waitForDone(3000);
        QCoreApplication::processEvents();
        QCOMPARE(cancelAdvSpy.count(), 0);
        QCOMPARE(cancelWdSpy.count(), 0);
        QCOMPARE(cancelVdSpy.count(), 0);
        QCOMPARE(cancelBtSpy.count(), 0);
    }

    // 8. ClipboardBridge::entriesModel stays surgically in sync on load, remove, prune, and wipe
    {
        QTemporaryDir clipDir;
        QVERIFY(clipDir.isValid());

        const QJsonObject histRoot{
            {QStringLiteral("version"), 1},
            {QStringLiteral("nextId"), 3},
            {QStringLiteral("entries"),
             QJsonArray{
                 QJsonObject{
                     {QStringLiteral("id"), 3},
                     {QStringLiteral("ts"), 1700000003},
                     {QStringLiteral("kind"), QStringLiteral("text")},
                     {QStringLiteral("text"), QStringLiteral("Third entry")},
                 },
                 QJsonObject{
                     {QStringLiteral("id"), 2},
                     {QStringLiteral("ts"), 1700000002},
                     {QStringLiteral("kind"), QStringLiteral("text")},
                     {QStringLiteral("text"), QStringLiteral("Second entry")},
                 },
                 QJsonObject{
                     {QStringLiteral("id"), 1},
                     {QStringLiteral("ts"), 1700000001},
                     {QStringLiteral("kind"), QStringLiteral("text")},
                     {QStringLiteral("text"), QStringLiteral("First entry")},
                 },
             }},
        };
        writeFile(clipDir.filePath(QStringLiteral("clip-history.json")),
                  QJsonDocument(histRoot).toJson(QJsonDocument::Compact));

        ClipboardBridge clip;
        auto stopClip = qScopeGuard([&]() { clip.stop(); });
        auto *model = qobject_cast<KeyedListModel *>(clip.entriesModel());
        QVERIFY(model != nullptr);
        QCOMPARE(model->rowCount(), 0);

        QSignalSpy insertedSpy(model, &QAbstractItemModel::rowsInserted);
        QSignalSpy removedSpy(model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy resetSpy(model, &QAbstractItemModel::modelReset);

        auto verifyInSync = [&]() {
            const QVariantList list = clip.entries();
            QCOMPARE(model->rowCount(), list.size());
            QCOMPARE(model->toVariantList(), list);
            for (int i = 0; i < list.size(); ++i) {
                const QVariantMap item = list.at(i).toMap();
                QCOMPARE(model->get(i), item);
                QCOMPARE(model->data(model->index(i), KeyedListModel::KeyRole).toString(),
                         item.value(QStringLiteral("id")).toString());
            }
        };

        clip.start(clipDir.path());
        verifyInSync();
        QCOMPARE(model->rowCount(), 3);
        QCOMPARE(insertedSpy.count(), 3);
        QCOMPARE(resetSpy.count(), 0);

        // Remove middle item (id 2) -> surgical single-row removal
        insertedSpy.clear();
        removedSpy.clear();
        QVERIFY(clip.removeEntry(2));
        verifyInSync();
        QCOMPARE(model->rowCount(), 2);
        QCOMPARE(removedSpy.count(), 1);
        QCOMPARE(removedSpy.at(0).at(1).toInt(), 1);
        QCOMPARE(removedSpy.at(0).at(2).toInt(), 1);
        QCOMPARE(insertedSpy.count(), 0);
        QCOMPARE(resetSpy.count(), 0);

        // Prune via setMaxEntries(1) -> surgical single-row removal of oldest entry
        removedSpy.clear();
        clip.setMaxEntries(1);
        verifyInSync();
        QCOMPARE(model->rowCount(), 1);
        QCOMPARE(removedSpy.count(), 1);
        QCOMPARE(resetSpy.count(), 0);

        // Wipe -> surgical removal to empty
        removedSpy.clear();
        clip.wipe();
        verifyInSync();
        QCOMPARE(model->rowCount(), 0);
        QCOMPARE(removedSpy.count(), 1);
        QCOMPARE(resetSpy.count(), 0);
    }

    // 9. Mock D-Bus services: reactive usersModel / servicesModel / vpnModel + detail/unit/timezone async queries
    if (QDBusConnection::sessionBus().isConnected()) {
        qDBusRegisterMetaType<TestUDisksInterfaceMap>();
        qDBusRegisterMetaType<TestUDisksManagedObjectsMap>();

        const QString pidStr = QString::number(QCoreApplication::applicationPid());
        const QString mockNmSvc = QStringLiteral("org.lerp.test.RichNm.p%1").arg(pidStr);
        const QString mockBluezSvc = QStringLiteral("org.lerp.test.RichBluez.p%1").arg(pidStr);
        const QString mockAccountsSvc = QStringLiteral("org.lerp.test.RichAccounts.p%1").arg(pidStr);
        const QString mockSystemdSvc = QStringLiteral("org.lerp.test.RichSystemd.p%1").arg(pidStr);
        const QString mockTimedateSvc = QStringLiteral("org.lerp.test.RichTimedate.p%1").arg(pidStr);

        struct RichMockServerThread : QThread
        {
            QString connName;
            QString nmSvc;
            QString bluezSvc;
            QString accountsSvc;
            QString systemdSvc;
            QString timedateSvc;

            QMutex readyMutex;
            QWaitCondition readyCond;
            bool initialized = false;
            bool ready = false;

            MockRichAccounts *accounts = nullptr;
            MockNmSettings *nmSettings = nullptr;
            MockTimedate1 *timedate = nullptr;

            void run() override
            {
                QDBusConnection bus =
                    QDBusConnection::connectToBus(QDBusConnection::SessionBus, connName);

                const QDBusObjectPath user1Path(QStringLiteral("/org/freedesktop/Accounts/User1001"));
                const QDBusObjectPath user2Path(QStringLiteral("/org/freedesktop/Accounts/User1002"));
                MockRichAccounts mockAccounts;
                mockAccounts.cachedUsers = {user1Path, user2Path};

                MockRichAccountsUser user1;
                user1.propUserName = QStringLiteral("alice");
                user1.propUid = 1001u;
                user1.propAccountType = 1;
                user1.propRealName = QStringLiteral("Alice Mock");
                user1.propHomeDirectory = QStringLiteral("/home/user");

                MockRichAccountsUser user2;
                user2.propUserName = QStringLiteral("bob");
                user2.propUid = 1002u;
                user2.propAccountType = 0;
                user2.propRealName = QStringLiteral("Bob Mock");
                user2.propHomeDirectory = QStringLiteral("/home/you");

                const QDBusObjectPath ethPath(QStringLiteral("/org/freedesktop/NetworkManager/Settings/1"));
                const QDBusObjectPath wifiPath(QStringLiteral("/org/freedesktop/NetworkManager/Settings/2"));
                const QDBusObjectPath vpnPath(QStringLiteral("/org/freedesktop/NetworkManager/Settings/3"));
                const QDBusObjectPath wgPath(QStringLiteral("/org/freedesktop/NetworkManager/Settings/4"));

                MockRichNmManager mockNmMgr;
                MockNmSettings mockNmSettings;
                mockNmSettings.connections = {ethPath, wifiPath, vpnPath, wgPath};

                MockNmConnection conEth;
                conEth.initialSettings = {
                    {QStringLiteral("connection"),
                     QVariantMap{
                         {QStringLiteral("id"), QStringLiteral("Wired")},
                         {QStringLiteral("uuid"), QStringLiteral("11111111-1111-1111-1111-111111111111")},
                         {QStringLiteral("type"), QStringLiteral("802-3-ethernet")},
                         {QStringLiteral("interface-name"), QStringLiteral("eth0")},
                     }},
                };

                MockNmConnection conWifi;
                conWifi.initialSettings = {
                    {QStringLiteral("connection"),
                     QVariantMap{
                         {QStringLiteral("id"), QStringLiteral("ActiveNet")},
                         {QStringLiteral("uuid"), QStringLiteral("22222222-2222-2222-2222-222222222222")},
                         {QStringLiteral("type"), QStringLiteral("802-11-wireless")},
                     }},
                    {QStringLiteral("802-11-wireless"),
                     QVariantMap{
                         {QStringLiteral("ssid"), QByteArrayLiteral("ActiveNet")},
                     }},
                    {QStringLiteral("802-11-wireless-security"),
                     QVariantMap{
                         {QStringLiteral("key-mgmt"), QStringLiteral("wpa-psk")},
                     }},
                };

                MockNmConnection conVpn;
                conVpn.initialSettings = {
                    {QStringLiteral("connection"),
                     QVariantMap{
                         {QStringLiteral("id"), QStringLiteral("CorpVPN")},
                         {QStringLiteral("uuid"), QStringLiteral("33333333-3333-3333-3333-333333333333")},
                         {QStringLiteral("type"), QStringLiteral("vpn")},
                     }},
                    {QStringLiteral("vpn"),
                     QVariantMap{
                         {QStringLiteral("service-type"),
                          QStringLiteral("org.freedesktop.NetworkManager.openvpn")},
                     }},
                };

                MockNmConnection conWg;
                conWg.initialSettings = {
                    {QStringLiteral("connection"),
                     QVariantMap{
                         {QStringLiteral("id"), QStringLiteral("HomeWG")},
                         {QStringLiteral("uuid"), QStringLiteral("44444444-4444-4444-4444-444444444444")},
                         {QStringLiteral("type"), QStringLiteral("wireguard")},
                         {QStringLiteral("interface-name"), QStringLiteral("wg0")},
                     }},
                };

                MockUDisksObjectManager mockBluez;
                mockBluez.objects.insert(
                    QDBusObjectPath(QStringLiteral("/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF")),
                    TestUDisksInterfaceMap{
                        {QStringLiteral("org.bluez.Device1"),
                         QVariantMap{
                             {QStringLiteral("Address"), QStringLiteral("AA:BB:CC:DD:EE:FF")},
                             {QStringLiteral("Name"), QStringLiteral("MockHeadphones")},
                             {QStringLiteral("Alias"), QStringLiteral("MockHeadphones")},
                             {QStringLiteral("Paired"), true},
                             {QStringLiteral("Trusted"), true},
                             {QStringLiteral("Connected"), false},
                             {QStringLiteral("Blocked"), false},
                             {QStringLiteral("Adapter"),
                              QVariant::fromValue(QDBusObjectPath(QStringLiteral("/org/bluez/hci0")))},
                         }},
                        {QStringLiteral("org.bluez.Battery1"),
                         QVariantMap{
                             {QStringLiteral("Percentage"), static_cast<uchar>(85)},
                         }},
                    });

                MockRichSystemd mockSystemd;
                MockRichSystemdUnit mockSshdUnit;
                MockTimedate1 mockTimedate;

                accounts = &mockAccounts;
                nmSettings = &mockNmSettings;
                timedate = &mockTimedate;

                QStringList regObjects;
                QStringList regServices;
                auto cleanup = qScopeGuard([&]() {
                    if (bus.isConnected()) {
                        for (const QString &svc : regServices)
                            bus.unregisterService(svc);
                        for (const QString &path : regObjects)
                            bus.unregisterObject(path);
                    }
                    accounts = nullptr;
                    nmSettings = nullptr;
                    timedate = nullptr;
                    bus = QDBusConnection(QString());
                    QDBusConnection::disconnectFromBus(connName);
                });

                auto regObj = [&](const QString &path, QObject *obj,
                                  QDBusConnection::RegisterOptions opts) -> bool {
                    if (!bus.registerObject(path, obj, opts))
                        return false;
                    regObjects.append(path);
                    return true;
                };
                auto regSvc = [&](const QString &svc) -> bool {
                    if (!bus.registerService(svc))
                        return false;
                    regServices.append(svc);
                    return true;
                };

                const bool ok = bus.isConnected()
                    && regObj(QStringLiteral("/org/freedesktop/Accounts"), &mockAccounts,
                              QDBusConnection::ExportAllSlots)
                    && regObj(user1Path.path(), &user1, QDBusConnection::ExportAllProperties)
                    && regObj(user2Path.path(), &user2, QDBusConnection::ExportAllProperties)
                    && regObj(QStringLiteral("/org/freedesktop/NetworkManager"), &mockNmMgr,
                              QDBusConnection::ExportAllSlots | QDBusConnection::ExportAllProperties)
                    && regObj(QStringLiteral("/org/freedesktop/NetworkManager/Settings"), &mockNmSettings,
                              QDBusConnection::ExportAllSlots)
                    && regObj(ethPath.path(), &conEth, QDBusConnection::ExportAllSlots)
                    && regObj(wifiPath.path(), &conWifi, QDBusConnection::ExportAllSlots)
                    && regObj(vpnPath.path(), &conVpn, QDBusConnection::ExportAllSlots)
                    && regObj(wgPath.path(), &conWg, QDBusConnection::ExportAllSlots)
                    && regObj(QStringLiteral("/"), &mockBluez, QDBusConnection::ExportAllSlots)
                    && regObj(QStringLiteral("/org/freedesktop/systemd1"), &mockSystemd,
                              QDBusConnection::ExportAllSlots)
                    && regObj(mockSystemd.unitPath.path(), &mockSshdUnit,
                              QDBusConnection::ExportAllProperties)
                    && regObj(QStringLiteral("/org/freedesktop/timedate1"), &mockTimedate,
                              QDBusConnection::ExportAllSlots)
                    && regSvc(accountsSvc)
                    && regSvc(nmSvc)
                    && regSvc(bluezSvc)
                    && regSvc(systemdSvc)
                    && regSvc(timedateSvc);

                {
                    QMutexLocker lock(&readyMutex);
                    ready = ok;
                    initialized = true;
                    readyCond.wakeAll();
                }

                if (ok)
                    exec();
            }
        };

        RichMockServerThread server;
        server.connName =
            QStringLiteral("lerp-rich-async-p%1").arg(pidStr);
        server.nmSvc = mockNmSvc;
        server.bluezSvc = mockBluezSvc;
        server.accountsSvc = mockAccountsSvc;
        server.systemdSvc = mockSystemdSvc;
        server.timedateSvc = mockTimedateSvc;
        server.start();
        auto stopServer = qScopeGuard([&]() {
            server.quit();
            server.wait(3000);
        });

        {
            QMutexLocker lock(&server.readyMutex);
            while (!server.initialized)
                server.readyCond.wait(&server.readyMutex, 3000);
        }
        QVERIFY(server.ready);

        ScopedEnvVar envMockAccounts("LERP_ACCOUNTS_SERVICE", mockAccountsSvc.toUtf8());
        ScopedEnvVar envMockNm("LERP_NM_SERVICE", mockNmSvc.toUtf8());
        ScopedEnvVar envMockBluez("LERP_BLUEZ_SERVICE", mockBluezSvc.toUtf8());
        ScopedEnvVar envMockSystemd("LERP_SYSTEMD_SERVICE", mockSystemdSvc.toUtf8());
        ScopedEnvVar envMockTimedate("LERP_TIMEDATE_SERVICE", mockTimedateSvc.toUtf8());
        ScopedEnvVar envEmptyZone("LERP_ZONEINFO_DIR", QByteArray());

        auto mutateServer = [&](auto fn) {
            QMetaObject::invokeMethod(server.accounts, std::move(fn), Qt::BlockingQueuedConnection);
        };

        // AccountsBridge::usersModel() stays in sync with usersInfo()["users"] and refreshUsers()
        {
            AccountsBridge accountsBridge;
            auto *usersModel = qobject_cast<KeyedListModel *>(accountsBridge.usersModel());
            QVERIFY(usersModel != nullptr);

            const QVariantMap syncInfo = accountsBridge.usersInfo();
            QCOMPARE(syncInfo.value(QStringLiteral("accountsServiceAvailable")).toBool(), true);
            const QVariantList syncUsers = syncInfo.value(QStringLiteral("users")).toList();
            QCOMPARE(syncUsers.size(), 2);
            QCOMPARE(usersModel->rowCount(), 2);
            QCOMPARE(usersModel->toVariantList(), syncUsers);
            QCOMPARE(usersModel->data(usersModel->index(0), KeyedListModel::KeyRole).toString(),
                     syncUsers.at(0).toMap().value(QStringLiteral("uid")).toString());

            mutateServer([&]() {
                server.accounts->cachedUsers = {
                    QDBusObjectPath(QStringLiteral("/org/freedesktop/Accounts/User1001")),
                };
            });

            QSignalSpy usersReadySpy(&accountsBridge, &AccountsBridge::usersReady);
            accountsBridge.refreshUsers();
            QTRY_COMPARE_WITH_TIMEOUT(usersReadySpy.count(), 1, 5000);
            const QVariantList updatedUsers =
                usersReadySpy.at(0).at(0).toMap().value(QStringLiteral("users")).toList();
            QCOMPARE(updatedUsers.size(), 1);
            QCOMPARE(usersModel->rowCount(), 1);
            QCOMPARE(usersModel->toVariantList(), updatedUsers);
            QCOMPARE(usersModel->get(0).value(QStringLiteral("user")).toString(),
                     QStringLiteral("alice"));
        }

        // NetworkBridge::servicesModel() & vpnModel() + wifiAdvanced / wifiDetails / vpnDetails / btInfo
        {
            NetworkBridge netBridge;
            auto *servicesModel = qobject_cast<KeyedListModel *>(netBridge.servicesModel());
            auto *vpnModel = qobject_cast<KeyedListModel *>(netBridge.vpnModel());
            QVERIFY(servicesModel != nullptr);
            QVERIFY(vpnModel != nullptr);

            const QVariantList syncServices = netBridge.services();
            QCOMPARE(syncServices.size(), 2);
            QCOMPARE(servicesModel->rowCount(), 2);
            QCOMPARE(servicesModel->toVariantList(), syncServices);
            QCOMPARE(servicesModel->data(servicesModel->index(0), KeyedListModel::KeyRole).toString(),
                     syncServices.at(0).toMap().value(QStringLiteral("uuid")).toString());

            const QVariantList syncVpns = netBridge.vpnList();
            QCOMPARE(syncVpns.size(), 2);
            QCOMPARE(vpnModel->rowCount(), 2);
            QCOMPARE(vpnModel->toVariantList(), syncVpns);
            QCOMPARE(vpnModel->data(vpnModel->index(0), KeyedListModel::KeyRole).toString(),
                     syncVpns.at(0).toMap().value(QStringLiteral("uuid")).toString());

            mutateServer([&]() {
                server.nmSettings->connections = {
                    QDBusObjectPath(QStringLiteral("/org/freedesktop/NetworkManager/Settings/1")),
                    QDBusObjectPath(QStringLiteral("/org/freedesktop/NetworkManager/Settings/3")),
                };
            });

            QSignalSpy svcReadySpy(&netBridge, &NetworkBridge::servicesReady);
            QSignalSpy vpnReadySpy(&netBridge, &NetworkBridge::vpnListReady);
            QSignalSpy advReadySpy(&netBridge, &NetworkBridge::wifiAdvancedReady);
            QSignalSpy wdReadySpy(&netBridge, &NetworkBridge::wifiDetailsReady);
            QSignalSpy vdReadySpy(&netBridge, &NetworkBridge::vpnDetailsReady);
            QSignalSpy btReadySpy(&netBridge, &NetworkBridge::btInfoReady);

            netBridge.refreshServices();
            netBridge.refreshVpnList();
            netBridge.refreshWifiAdvanced();
            netBridge.refreshWifiDetails(QStringLiteral("Wired"));
            netBridge.refreshVpnDetails(QStringLiteral("CorpVPN"));
            netBridge.refreshBtInfo(QStringLiteral("AA:BB:CC:DD:EE:FF"));

            QTRY_COMPARE_WITH_TIMEOUT(svcReadySpy.count(), 1, 5000);
            QTRY_COMPARE_WITH_TIMEOUT(vpnReadySpy.count(), 1, 5000);
            QTRY_COMPARE_WITH_TIMEOUT(advReadySpy.count(), 1, 5000);
            QTRY_COMPARE_WITH_TIMEOUT(wdReadySpy.count(), 1, 5000);
            QTRY_COMPARE_WITH_TIMEOUT(vdReadySpy.count(), 1, 5000);
            QTRY_COMPARE_WITH_TIMEOUT(btReadySpy.count(), 1, 5000);

            QCOMPARE(servicesModel->rowCount(), 1);
            QCOMPARE(servicesModel->toVariantList(), svcReadySpy.at(0).at(0).toList());
            QCOMPARE(servicesModel->get(0).value(QStringLiteral("name")).toString(),
                     QStringLiteral("Wired"));

            QCOMPARE(vpnModel->rowCount(), 1);
            QCOMPARE(vpnModel->toVariantList(), vpnReadySpy.at(0).at(0).toList());
            QCOMPARE(vpnModel->get(0).value(QStringLiteral("name")).toString(),
                     QStringLiteral("CorpVPN"));

            QCOMPARE(advReadySpy.at(0).at(0).toMap().value(QStringLiteral("available")).toBool(), true);
            QCOMPARE(wdReadySpy.at(0).at(1).toMap().value(QStringLiteral("available")).toBool(), true);
            const QVariantMap vpnDet = vdReadySpy.at(0).at(1).toMap();
            QCOMPARE(vpnDet.value(QStringLiteral("available")).toBool(), true);
            QCOMPARE(vpnDet.value(QStringLiteral("found")).toBool(), true);
            QCOMPARE(vpnDet.value(QStringLiteral("name")).toString(), QStringLiteral("CorpVPN"));
            const QVariantMap btDet = btReadySpy.at(0).at(1).toMap();
            QCOMPARE(btDet.value(QStringLiteral("available")).toBool(), true);
            QCOMPARE(btDet.value(QStringLiteral("found")).toBool(), true);
            QCOMPARE(btDet.value(QStringLiteral("name")).toString(), QStringLiteral("MockHeadphones"));
            QCOMPARE(btDet.value(QStringLiteral("battery")).toInt(), 85);
        }

        // SystemdBridge::refreshUnitStatus() & refreshTimezones() against mock systemd1 / timedate1
        {
            SystemdBridge sysBridge;
            QSignalSpy unitSpy(&sysBridge, &SystemdBridge::unitStatusReady);
            QSignalSpy tzSpy(&sysBridge, &SystemdBridge::timezonesReady);

            sysBridge.refreshUnitStatus(QStringLiteral("sshd.service"));
            sysBridge.refreshTimezones();

            QTRY_COMPARE_WITH_TIMEOUT(unitSpy.count(), 1, 5000);
            QTRY_COMPARE_WITH_TIMEOUT(tzSpy.count(), 1, 5000);

            QCOMPARE(unitSpy.at(0).at(0).toString(), QStringLiteral("sshd.service"));
            const QVariantMap unitMap = unitSpy.at(0).at(1).toMap();
            QCOMPARE(unitMap.value(QStringLiteral("exists")).toBool(), true);
            QCOMPARE(unitMap.value(QStringLiteral("installed")).toBool(), true);
            QCOMPARE(unitMap.value(QStringLiteral("enabled")).toBool(), true);
            QCOMPARE(unitMap.value(QStringLiteral("active")).toBool(), true);
            QCOMPARE(unitMap.value(QStringLiteral("activeState")).toString(),
                     QStringLiteral("active"));

            QStringList expectedZones;
            mutateServer([&]() { expectedZones = server.timedate->timezones; });
            QCOMPARE(tzSpy.at(0).at(0).toStringList(), expectedZones);
        }
    }

    // 10. SystemInfo async refreshes + cancelPending()
    {
        SystemInfo info;
        const QThread *aboutThread = nullptr;
        const QThread *soundThread = nullptr;
        const QThread *a11yThread = nullptr;
        const QThread *xkbThread = nullptr;
        connect(&info, &SystemInfo::aboutInfoReady, this,
                [&](const QVariantMap &) { aboutThread = QThread::currentThread(); });
        connect(&info, &SystemInfo::soundInfoReady, this,
                [&](const QVariantMap &) { soundThread = QThread::currentThread(); });
        connect(&info, &SystemInfo::audioA11yStatusReady, this,
                [&](const QVariantMap &) { a11yThread = QThread::currentThread(); });
        connect(&info, &SystemInfo::xkbLayoutsReady, this,
                [&](const QVariantList &) { xkbThread = QThread::currentThread(); });

        QSignalSpy aboutSpy(&info, &SystemInfo::aboutInfoReady);
        QSignalSpy soundSpy(&info, &SystemInfo::soundInfoReady);
        QSignalSpy a11ySpy(&info, &SystemInfo::audioA11yStatusReady);
        QSignalSpy xkbSpy(&info, &SystemInfo::xkbLayoutsReady);

        info.refreshAboutInfo();
        info.refreshSoundInfo();
        info.refreshAudioA11yStatus();
        info.refreshXkbLayouts();

        QTRY_COMPARE_WITH_TIMEOUT(aboutSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(soundSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(a11ySpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(xkbSpy.count(), 1, 5000);

        QCOMPARE(aboutThread, guiThread);
        QCOMPARE(soundThread, guiThread);
        QCOMPARE(a11yThread, guiThread);
        QCOMPARE(xkbThread, guiThread);
        QVERIFY(aboutSpy.at(0).at(0).toMap().contains(QStringLiteral("osname")));
        QVERIFY(soundSpy.at(0).at(0).toMap().contains(QStringLiteral("pulseAvailable")));
        QVERIFY(a11ySpy.at(0).at(0).toMap().contains(QStringLiteral("audioAvailable")));
        QVERIFY(!xkbSpy.at(0).at(0).toList().isEmpty());

        info.cancelPending();

        SystemInfo cancelInfo;
        QSignalSpy cancelAbout(&cancelInfo, &SystemInfo::aboutInfoReady);
        QSignalSpy cancelSound(&cancelInfo, &SystemInfo::soundInfoReady);
        QSignalSpy cancelA11y(&cancelInfo, &SystemInfo::audioA11yStatusReady);
        QSignalSpy cancelXkb(&cancelInfo, &SystemInfo::xkbLayoutsReady);
        cancelInfo.refreshAboutInfo();
        cancelInfo.refreshSoundInfo();
        cancelInfo.refreshAudioA11yStatus();
        cancelInfo.refreshXkbLayouts();
        cancelInfo.cancelPending();
        QThreadPool::globalInstance()->waitForDone(3000);
        QCoreApplication::processEvents();
        QCOMPARE(cancelAbout.count(), 0);
        QCOMPARE(cancelSound.count(), 0);
        QCOMPARE(cancelA11y.count(), 0);
        QCOMPARE(cancelXkb.count(), 0);
    }

    // 11. A11yBridge async refreshes + cancelPending()
    {
        A11yBridge bridge;
        const QThread *hyprThread = nullptr;
        const QThread *speechThread = nullptr;
        const QThread *shortcutThread = nullptr;
        connect(&bridge, &A11yBridge::hyprStatusReady, this,
                [&](const QVariantMap &) { hyprThread = QThread::currentThread(); });
        connect(&bridge, &A11yBridge::speechStatusReady, this,
                [&](const QVariantMap &) { speechThread = QThread::currentThread(); });
        connect(&bridge, &A11yBridge::shortcutStatusReady, this,
                [&](const QVariantMap &) { shortcutThread = QThread::currentThread(); });

        QSignalSpy hyprSpy(&bridge, &A11yBridge::hyprStatusReady);
        QSignalSpy speechSpy(&bridge, &A11yBridge::speechStatusReady);
        QSignalSpy shortcutSpy(&bridge, &A11yBridge::shortcutStatusReady);

        bridge.refreshHyprStatus();
        bridge.refreshSpeechStatus();
        bridge.refreshShortcutStatus();

        QTRY_COMPARE_WITH_TIMEOUT(hyprSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(speechSpy.count(), 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(shortcutSpy.count(), 1, 5000);

        QCOMPARE(hyprThread, guiThread);
        QCOMPARE(speechThread, guiThread);
        QCOMPARE(shortcutThread, guiThread);
        QVERIFY(hyprSpy.at(0).at(0).toMap().contains(QStringLiteral("zoom")));
        QVERIFY(speechSpy.at(0).at(0).toMap().contains(QStringLiteral("voices")));
        QVERIFY(shortcutSpy.at(0).at(0).toMap().contains(QStringLiteral("items")));

        bridge.cancelPending();

        A11yBridge cancelBridge;
        QSignalSpy cancelHypr(&cancelBridge, &A11yBridge::hyprStatusReady);
        QSignalSpy cancelSpeech(&cancelBridge, &A11yBridge::speechStatusReady);
        QSignalSpy cancelShortcut(&cancelBridge, &A11yBridge::shortcutStatusReady);
        cancelBridge.refreshHyprStatus();
        cancelBridge.refreshSpeechStatus();
        cancelBridge.refreshShortcutStatus();
        cancelBridge.cancelPending();
        QThreadPool::globalInstance()->waitForDone(3000);
        QCoreApplication::processEvents();
        QCOMPARE(cancelHypr.count(), 0);
        QCOMPARE(cancelSpeech.count(), 0);
        QCOMPARE(cancelShortcut.count(), 0);
    }

    // 12. ShortcutsBridge async refreshList + cancelPending()
    {
        ShortcutsBridge bridge;
        const QThread *listThread = nullptr;
        connect(&bridge, &ShortcutsBridge::listReady, this,
                [&](const QVariantList &) { listThread = QThread::currentThread(); });
        QSignalSpy listSpy(&bridge, &ShortcutsBridge::listReady);

        bridge.refreshList();
        QTRY_COMPARE_WITH_TIMEOUT(listSpy.count(), 1, 5000);
        QCOMPARE(listThread, guiThread);
        const QVariantList shortcuts = listSpy.at(0).at(0).toList();
        QVERIFY(!shortcuts.isEmpty());
        QCOMPARE(shortcuts, bridge.list());

        bridge.cancelPending();

        ShortcutsBridge cancelBridge;
        QSignalSpy cancelList(&cancelBridge, &ShortcutsBridge::listReady);
        cancelBridge.refreshList();
        cancelBridge.cancelPending();
        QThreadPool::globalInstance()->waitForDone(3000);
        QCoreApplication::processEvents();
        QCOMPARE(cancelList.count(), 0);
    }
}

void TestSystem::nativeOpenPathAndA11yLuaBinds()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString termDesktop = temp.filePath(QStringLiteral("term.desktop"));
    writeFile(termDesktop,
              "[Desktop Entry]\n"
              "Type=Application\n"
              "Terminal=true\n"
              "Categories=System;FileManager;\n"
              "Exec=yazi\n");
    QCOMPARE(PortalDialogs::isNonTerminalDesktopEntry(termDesktop, false), false);

    const QString catTermDesktop = temp.filePath(QStringLiteral("catterm.desktop"));
    writeFile(catTermDesktop,
              "[Desktop Entry]\n"
              "Type=Application\n"
              "Categories=System;TerminalEmulator;FileManager;\n"
              "Exec=footclient\n");
    QCOMPARE(PortalDialogs::isNonTerminalDesktopEntry(catTermDesktop, false), false);

    const QString blacklistedExecDesktop = temp.filePath(QStringLiteral("kittyfm.desktop"));
    writeFile(blacklistedExecDesktop,
              "[Desktop Entry]\n"
              "Type=Application\n"
              "Terminal=false\n"
              "Categories=System;FileManager;\n"
              "Exec=env LANG=C /usr/bin/kitty --single-instance\n");
    QCOMPARE(PortalDialogs::isNonTerminalDesktopEntry(blacklistedExecDesktop, false), false);

    const QString viewerDesktop = temp.filePath(QStringLiteral("viewer.desktop"));
    writeFile(viewerDesktop,
              "[Desktop Entry]\n"
              "Type=Application\n"
              "Categories=System;Utility;\n"
              "Exec=nautilus --new-window %U\n");
    QCOMPARE(PortalDialogs::isNonTerminalDesktopEntry(viewerDesktop, false), true);
    QCOMPARE(PortalDialogs::isNonTerminalDesktopEntry(viewerDesktop, true), false);

    const QString fmDesktop = temp.filePath(QStringLiteral("fm.desktop"));
    writeFile(fmDesktop,
              "[Desktop Entry]\n"
              "Type=Application\n"
              "Terminal=false\n"
              "Categories=Qt;KDE;System;FileManager;\n"
              "Exec=dolphin %u\n");
    QCOMPARE(PortalDialogs::isNonTerminalDesktopEntry(fmDesktop, true), true);

    const QString fmLinkDesktop = temp.filePath(QStringLiteral("fm-link.desktop"));
    QVERIFY(QFile::link(fmDesktop, fmLinkDesktop));
    QCOMPARE(PortalDialogs::isNonTerminalDesktopEntry(fmLinkDesktop, true), true);

    QVERIFY(!PortalDialogs::isTrustedDesktopFile(QString()));
    QVERIFY(!PortalDialogs::isTrustedDesktopFile(temp.filePath(QStringLiteral("missing.desktop"))));
    QVERIFY(!PortalDialogs::isTrustedDesktopFile(fmDesktop));
    QFile fmFile(fmDesktop);
    QVERIFY(fmFile.setPermissions(fmFile.permissions() | QFileDevice::ExeOwner));
    QVERIFY(PortalDialogs::isTrustedDesktopFile(fmDesktop));

    PortalDialogs dialogs;
    QVERIFY(!dialogs.openFolder(QString()));
    QVERIFY(!dialogs.openFolder(fmDesktop));
    QVERIFY(!dialogs.openPath(QString()));
    QVERIFY(!dialogs.openPath(temp.filePath(QStringLiteral("does-not-exist"))));

    // Verify A11yBridge::setZoomBinds and ShortcutsBridge emit native Lua callbacks.
    const QString cfgHome = temp.filePath(QStringLiteral("cfg"));
    const QString stateHome = temp.filePath(QStringLiteral("state"));
    const QString sockPath = temp.filePath(QStringLiteral("hypr.sock"));
    QVERIFY(QDir().mkpath(cfgHome + QStringLiteral("/lerp")));
    QVERIFY(QDir().mkpath(stateHome + QStringLiteral("/lerp")));

    MockA11yHyprServer server;
    server.path = sockPath;
    server.replies.insert(QStringLiteral("j/getoption cursor:zoom_factor"),
                          QByteArrayLiteral(R"({"float": 1.0})"));
    server.start();
    auto stopServer = qScopeGuard([&]() {
        server.quit();
        server.wait(3000);
    });
    {
        QMutexLocker lock(&server.readyMutex);
        while (!server.initialized)
            server.readyCond.wait(&server.readyMutex, 3000);
    }
    QVERIFY(server.ready);

    ScopedEnvVar envCfg("XDG_CONFIG_HOME", cfgHome.toUtf8());
    ScopedEnvVar envState("XDG_STATE_HOME", stateHome.toUtf8());
    ScopedEnvVar envSock("LERP_HYPR_SOCKET", sockPath.toUtf8());

    A11yBridge a11y;
    QVERIFY(a11y.setZoomBinds(true, true, QStringLiteral("CTRL")));

    QStringList a11yCmds;
    {
        QMutexLocker lock(&server.mutex);
        a11yCmds = server.receivedCommands;
    }
    QVERIFY(std::any_of(a11yCmds.cbegin(), a11yCmds.cend(), [](const QString &c) {
        return c.contains(QStringLiteral("hl.bind(\"ALT + SUPER + 8\""))
            && c.contains(QStringLiteral("hl.get_config(\"cursor.zoom_factor\")"))
            && !c.contains(QStringLiteral("a11y-hypr.sh"));
    }));
    QVERIFY(std::any_of(a11yCmds.cbegin(), a11yCmds.cend(), [](const QString &c) {
        return c.contains(QStringLiteral("hl.bind(\"CTRL + mouse_up\""))
            && c.contains(QStringLiteral("hl.get_config(\"cursor.zoom_factor\")"))
            && !c.contains(QStringLiteral("a11y-hypr.sh"));
    }));

    ShortcutsBridge shortcuts;
    const QVariantList updated =
        shortcuts.setShortcut(QStringLiteral("a11y.zoom_toggle"), QStringLiteral("ALT + SUPER + 8"), true);
    QVERIFY(!updated.isEmpty());

    QFile luaOut(cfgHome + QStringLiteral("/lerp/shortcuts.lua"));
    QVERIFY(luaOut.open(QIODevice::ReadOnly));
    const QString luaText = QString::fromUtf8(luaOut.readAll());
    QVERIFY(luaText.contains(QStringLiteral("hl.get_config(\"cursor.zoom_factor\")")));
    QVERIFY(!luaText.contains(QStringLiteral("a11y-hypr.sh")));
}

QTEST_MAIN(TestSystem)
#include "tst_system.moc"
