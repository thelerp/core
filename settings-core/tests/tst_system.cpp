#include "AccountsBridge.h"
#include "BackdropShape.h"
#include "Brightness.h"
#include "CapsLock.h"
#include "GSettingsBridge.h"
#include "HyprlandRequest.h"
#include "NetworkBridge.h"
#include "NetworkHelpers.h"
#include "PortalDialogs.h"
#include "PortalSettings.h"
#include "ProcessInfo.h"
#include "SystemInfo.h"
#include "SystemInhibitor.h"
#include "SystemdBridge.h"
#include "ThemeSync.h"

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
#include <QLocalServer>
#include <QLocalSocket>
#include <QMutex>
#include <QNetworkInterface>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThread>
#include <QWaitCondition>
#include <QtTest>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <linux/rfkill.h>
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
    const QByteArray matchPacket(
        "change@/devices/pci0000:00/backlight/intel_backlight\0ACTION=change\0SUBSYSTEM=backlight\0",
        91);
    const QByteArray otherSubsystem(
        "change@/devices/virtual/power_supply/BAT0\0ACTION=change\0SUBSYSTEM=power_supply\0", 80);
    const QByteArray partialMatch(
        "change@/devices/backlight\0SUBSYSTEM=backlight_extra\0", 52);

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
                         "nologinuser:x:1005:1005:No Login:/home/nl:/usr/bin/nologin\n"
                         "falseuser:x:1006:1006:False Shell:/home/fs:/bin/false\n"
                         "charlie:x:1002:1002:Charlie User,Room 1:/home/charlie:/bin/zsh\n"
                         "bob:x:1001:1001:Bob Admin:")
                  + bobHome.toUtf8()
                  + QByteArray(":/bin/bash\n"
                               "alice:x:1000:1000:Alice Dev:/home/alice:/bin/bash\n"));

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
    QCOMPARE(NetworkBridge::securityLabel(QStringLiteral("owe")), QStringLiteral("owe"));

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
                                                QStringLiteral("gtk-theme")));
    QVERIFY(!GSettingsBridge::isAllowedWriteKey(QString(), QStringLiteral("mode")));
    QVERIFY(!GSettingsBridge::isAllowedWriteKey(QStringLiteral("org.gnome.system.proxy"), QString()));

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

QTEST_MAIN(TestSystem)
#include "tst_system.moc"
