#include <QtTest>

#include <QDir>
#include <QFile>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QScopedPointer>
#include <QTemporaryDir>

#include "TestSupport.h"

class TestQmlModule : public QObject
{
    Q_OBJECT

private slots:
    void singletonIsImportable();
    void facadeIsImportable();
};

QString qmlImportPath()
{
    return qEnvironmentVariable("SETTINGSCORE_QML_IMPORT_PATH",
                                QStringLiteral(SETTINGSCORE_QML_DIR));
}

void TestQmlModule::singletonIsImportable()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    QQmlEngine engine;
    engine.addImportPath(qmlImportPath());

    QQmlComponent component(&engine);
    component.setData(QByteArrayLiteral(R"QML(
        import QtQml
        import SettingsCore

        QtObject {
            property int barHeight: SettingsStore.bar.barHeight
            property string appearanceVariant: SettingsStore.appearance.variant
            property int kbRepeatRate: SettingsStore.input.kbRepeatRate
            property int idleLockMinutes: SettingsStore.power.idleLockMinutes
            property bool notifDnd: SettingsStore.notifications.notifDnd
            property bool spotlightEnabled: SettingsStore.spotlight.spotlightEnabled
            property bool uiSounds: SettingsStore.system.uiSounds
            property int schemaVersion: SettingsStore.schemaVersion
            property string path: SettingsStore.path
            property string configHome: SettingsStore.configHome
            property bool ready: SettingsStore.ready
            property int defaultHeight: SettingsStore.defaults("bar").barHeight
            property bool stateReady: StateStore.ready

            function writeTray() {
                SettingsStore.set("bar", "showTray", false);
                SettingsStore.flush();
                return SettingsStore.get("bar", "showTray");
            }
            function patchDnd() {
                SettingsStore.patch("notifications", {"notifDnd": true});
                SettingsStore.flush();
                return SettingsStore.get("notifications", "notifDnd");
            }
            function writeAppUsage() {
                StateStore.set("appUsage", {"kitty": 4});
                StateStore.flush();
                return StateStore.appUsage.kitty;
            }
            function resetBar() {
                SettingsStore.reset("bar");
                SettingsStore.flush();
                return SettingsStore.bar.barHeight;
            }
        }
    )QML"),
                      QUrl(QStringLiteral("qrc:/tst_qmlmodule/main.qml")));

    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    QScopedPointer<QObject> object(component.create());
    QVERIFY(object);

    QCOMPARE(object->property("barHeight").toInt(), 28);
    QCOMPARE(object->property("appearanceVariant").toString(),
             QStringLiteral("mac"));
    QCOMPARE(object->property("kbRepeatRate").toInt(), 35);
    QCOMPARE(object->property("idleLockMinutes").toInt(), 10);
    QCOMPARE(object->property("notifDnd").toBool(), false);
    QCOMPARE(object->property("spotlightEnabled").toBool(), true);
    QCOMPARE(object->property("uiSounds").toBool(), true);
    QCOMPARE(object->property("schemaVersion").toInt(), 1);
    QCOMPARE(object->property("path").toString(), fixture.configPath());
    QCOMPARE(object->property("configHome").toString(), fixture.root());
    QCOMPARE(object->property("ready").toBool(), true);
    QCOMPARE(object->property("stateReady").toBool(), true);
    QCOMPARE(object->property("defaultHeight").toInt(), 28);

    QVariant result;
    QVERIFY(QMetaObject::invokeMethod(object.data(), "writeTray",
                                      Q_RETURN_ARG(QVariant, result)));
    QCOMPARE(result.toBool(), false);

    QVERIFY(QMetaObject::invokeMethod(object.data(), "patchDnd",
                                      Q_RETURN_ARG(QVariant, result)));
    QCOMPARE(result.toBool(), true);

    QVERIFY(QMetaObject::invokeMethod(object.data(), "writeAppUsage",
                                      Q_RETURN_ARG(QVariant, result)));
    QCOMPARE(result.toInt(), 4);

    QVERIFY(QMetaObject::invokeMethod(object.data(), "resetBar",
                                      Q_RETURN_ARG(QVariant, result)));
    QCOMPARE(result.toInt(), 28);
}

void TestQmlModule::facadeIsImportable()
{
    if (!QFile::exists(QStringLiteral(SETTINGSCORE_FACADE_FILE)))
        QSKIP("services/Settings.qml is not present in this source tree");

    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    QTemporaryDir moduleRoot;
    QVERIFY(moduleRoot.isValid());
    QVERIFY(QDir().mkpath(moduleRoot.path() + QStringLiteral("/Probe")));
    QVERIFY(QFile::copy(
        QStringLiteral(SETTINGSCORE_FACADE_FILE),
        moduleRoot.path() + QStringLiteral("/Probe/Settings.qml")));
    QVERIFY(StoreFixture::writeBytes(
        moduleRoot.path() + QStringLiteral("/Probe/qmldir"),
        QByteArrayLiteral("module Probe\nsingleton Settings Settings.qml\n")));

    QQmlEngine engine;
    engine.addImportPath(moduleRoot.path());
    engine.addImportPath(qmlImportPath());

    QQmlComponent component(&engine);
    component.setData(QByteArrayLiteral(R"QML(
        import QtQml
        import Probe

        QtObject {
            property int barHeight: Settings.bar.barHeight
            property bool ready: Settings.ready
            property string glassMode: Settings.glassMode()
            property bool blurOn: Settings.glassBlurOn()
            property int defaultHeight: Settings.defaultsBar().barHeight
            property int defaultRepeatRate: Settings.defaultsInput().kbRepeatRate
            property int defaultIdleLock: Settings.defaultsPower().idleLockMinutes
            property bool defaultNotifDnd: Settings.defaultsNotifications().notifDnd
            property bool defaultSpotlight: Settings.defaultsSpotlight().spotlightEnabled
            property int defaultNightTemp: Settings.defaultsSystem().nightTemp
            property int dockIconSize: Settings.defaultsDock().iconSize
            property int screenHeight: Settings.forScreen("bar", "DP-1").barHeight
            property bool trayEnabled: Settings.bar.showTray
            property bool widgetsIsArray: Array.isArray(Settings.bar.barWidgets)
            property bool globalOnlyIsArray: Array.isArray(Settings.forScreen("bar", "DP-1")._globalOnly)
            property int dockEvalCount: 0
            property Connections dockTracker: Connections {
                target: Settings
                function onDockChanged() { dockEvalCount += 1; }
            }

            function setHeight(v) {
                Settings.set("bar", "barHeight", v);
                Settings.flush();
                return Settings.bar.barHeight;
            }
            function patchBatchSample() {
                var ok = Settings.patchBatch({
                    "bar": {"barHeight": 33},
                    "dock": {"iconSize": 66}
                });
                Settings.flush();
                return ok && Settings.bar.barHeight === 33 && Settings.dock.iconSize === 66;
            }
            function patchTray(v) {
                Settings.patch("bar", {"showTray": v});
                Settings.flush();
                return Settings.get("bar", "showTray");
            }
            function patchSpotlightEmoji() {
                Settings.patch("spotlight", {"emojiRecent": ["🔥"]});
                Settings.flush();
                return Settings.get("spotlight", "emojiRecent")[0];
            }
            function patchWidgets() {
                Settings.patch("widgets", {"widgets": [{"id": "clock", "w": 2}]});
                Settings.flush();
                return Settings.get("widgets", "widgets").length;
            }
            function patchPlacements() {
                Settings.patch("plugins", {"placements": [{"id": "lerp.clock", "section": "right", "index": 0}]});
                Settings.flush();
                return Settings.get("plugins", "placements")[0].id;
            }
            function resetBar() {
                Settings.reset("bar");
                Settings.flush();
                return Settings.bar.barHeight;
            }
            function setScreen(v) {
                Settings.setForScreen("bar", "DP-1", "barHeight", v);
            }
            function screenHeightNow() {
                return Settings.forScreen("bar", "DP-1").barHeight;
            }
        }
    )QML"),
                      QUrl(QStringLiteral("qrc:/tst_facade/main.qml")));

    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    QScopedPointer<QObject> object(component.create());
    QVERIFY(object);

    QCOMPARE(object->property("barHeight").toInt(), 28);
    QCOMPARE(object->property("ready").toBool(), true);
    QCOMPARE(object->property("glassMode").toString(), QStringLiteral("liquid"));
    QCOMPARE(object->property("blurOn").toBool(), true);
    QCOMPARE(object->property("defaultHeight").toInt(), 28);
    QCOMPARE(object->property("defaultRepeatRate").toInt(), 35);
    QCOMPARE(object->property("defaultIdleLock").toInt(), 10);
    QCOMPARE(object->property("defaultNotifDnd").toBool(), false);
    QCOMPARE(object->property("defaultSpotlight").toBool(), true);
    QCOMPARE(object->property("defaultNightTemp").toInt(), 4000);
    QCOMPARE(object->property("dockIconSize").toInt(), 52);
    QCOMPARE(object->property("screenHeight").toInt(), 28);
    QCOMPARE(object->property("widgetsIsArray").toBool(), true);
    QCOMPARE(object->property("globalOnlyIsArray").toBool(), true);
    const int initialDockEvals = object->property("dockEvalCount").toInt();

    QVariant result;
    QVERIFY(QMetaObject::invokeMethod(object.data(), "setHeight",
                                      Q_ARG(QVariant, QVariant(35))));
    QCOMPARE(object->property("barHeight").toInt(), 35);
    // Changing bar must not re-evaluate Settings.dock.
    QCOMPARE(object->property("dockEvalCount").toInt(), initialDockEvals);

    QVERIFY(QMetaObject::invokeMethod(object.data(), "patchBatchSample",
                                      Q_RETURN_ARG(QVariant, result)));
    QCOMPARE(result.toBool(), true);
    QCOMPARE(object->property("dockEvalCount").toInt(), initialDockEvals + 1);

    QVERIFY(QMetaObject::invokeMethod(object.data(), "patchTray",
                                      Q_ARG(QVariant, QVariant(false))));
    QCOMPARE(object->property("trayEnabled").toBool(), false);

    QVERIFY(QMetaObject::invokeMethod(object.data(), "patchSpotlightEmoji",
                                      Q_RETURN_ARG(QVariant, result)));
    QCOMPARE(result.toString(), QStringLiteral("🔥"));

    QVERIFY(QMetaObject::invokeMethod(object.data(), "patchWidgets",
                                      Q_RETURN_ARG(QVariant, result)));
    QCOMPARE(result.toInt(), 1);

    QVERIFY(QMetaObject::invokeMethod(object.data(), "patchPlacements",
                                      Q_RETURN_ARG(QVariant, result)));
    QCOMPARE(result.toString(), QStringLiteral("lerp.clock"));

    QVERIFY(QMetaObject::invokeMethod(object.data(), "resetBar",
                                      Q_RETURN_ARG(QVariant, result)));
    QCOMPARE(result.toInt(), 28);

    QVERIFY(QMetaObject::invokeMethod(object.data(), "setScreen",
                                      Q_ARG(QVariant, QVariant(36))));
    QVERIFY(QMetaObject::invokeMethod(object.data(), "screenHeightNow",
                                      Q_RETURN_ARG(QVariant, result)));
    QCOMPARE(result.toInt(), 36);
}

QTEST_GUILESS_MAIN(TestQmlModule)

#include "tst_qmlmodule.moc"
