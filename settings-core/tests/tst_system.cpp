#include "BackdropShape.h"
#include "Brightness.h"
#include "CapsLock.h"
#include "HyprlandRequest.h"
#include "NetworkHelpers.h"
#include "PortalDialogs.h"
#include "PortalSettings.h"
#include "ProcessInfo.h"
#include "SystemInhibitor.h"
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
#include <QtTest>

#include <cstring>
#include <fcntl.h>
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

QTEST_MAIN(TestSystem)
#include "tst_system.moc"
