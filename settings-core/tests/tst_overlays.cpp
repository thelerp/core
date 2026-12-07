#include <QtTest>

#include "Defaults.h"
#include "Schema.h"
#include "SettingsStore.h"

#include "TestSupport.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSignalSpy>

using namespace SettingsCore;

class TestOverlays : public QObject
{
    Q_OBJECT

private slots:
    void globalFallbackAndMetadata();
    void overlayOverridesOnlyThatScreen();
    void overlayPersists();
    void globalOnlyKeyForwardsToGlobal();
    void globalOnlyListsMatchPolicy();
    void invalidScreenIsRejected();
    void brokenOverlayFallsBackWithDiagnostic();
    void overlayKeepsOtherSections();
    void resetRemovesOverlay();
    void malformedSectionIsNotOverwritten();
    void resetReportsUnreadableOverlay();
    void externalOverlayChangesNotifyReaders();
    void resetDoesNotDoubleBumpGeneration();
    void forScreenCacheStaysFresh();
};

void TestOverlays::resetRemovesOverlay()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QVERIFY(store.setForScreen(QStringLiteral("bar"), QStringLiteral("DP-1"),
                               QStringLiteral("barHeight"), 36));
    QCOMPARE(store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("barHeight"))
                 .toInt(),
             36);
    QVERIFY(store.reset(QStringLiteral("bar")));
    QCOMPARE(store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("barHeight"))
                 .toInt(),
             28);
}

void TestOverlays::malformedSectionIsNotOverwritten()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    const QJsonObject original = {{QStringLiteral("_version"), 1},
                                  {QStringLiteral("dock"), QStringLiteral("user data")}};
    QVERIFY(StoreFixture::writeJson(fixture.monitorPath(QStringLiteral("DP-1")), original));
    SettingsStore store;
    QVERIFY(!store.setForScreen(QStringLiteral("dock"), QStringLiteral("DP-1"),
                                QStringLiteral("iconSize"), 64));
    QCOMPARE(StoreFixture::readJson(fixture.monitorPath(QStringLiteral("DP-1"))), original);
    bool found = false;
    for (const QVariant &entry : store.diagnostics())
        found |= entry.toMap().value(QStringLiteral("code")).toString() == QLatin1String("monitor.type");
    QVERIFY(found);
}

void TestOverlays::resetReportsUnreadableOverlay()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    const QByteArray invalid = "{bad json";
    QVERIFY(StoreFixture::writeBytes(fixture.monitorPath(QStringLiteral("DP-1")), invalid));
    SettingsStore store;
    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 36));
    QVERIFY(!store.reset(QStringLiteral("bar")));
    QCOMPARE(store.bar().value(QStringLiteral("barHeight")).toInt(), 28);
    QFile overlay(fixture.monitorPath(QStringLiteral("DP-1")));
    QVERIFY(overlay.open(QIODevice::ReadOnly));
    QCOMPARE(overlay.readAll(), invalid);
    bool found = false;
    for (const QVariant &entry : store.diagnostics())
        found |= entry.toMap().value(QStringLiteral("code")).toString() == QLatin1String("monitor.parse");
    QVERIFY(found);
}

void TestOverlays::externalOverlayChangesNotifyReaders()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    SettingsStore store;
    store.forScreen(QStringLiteral("dock"), QStringLiteral("DP-1"));
    QSignalSpy changed(&store, &SettingsStore::generationChanged);
    const QString path = fixture.monitorPath(QStringLiteral("DP-1"));
    QVERIFY(StoreFixture::writeJson(path, {{QStringLiteral("dock"),
        QJsonObject{{QStringLiteral("iconSize"), 64}}}}));
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 1, 3000);
    QCOMPARE(store.forScreen(QStringLiteral("dock"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("iconSize")).toInt(), 64);
    changed.clear();
    QVERIFY(StoreFixture::writeJson(path, {{QStringLiteral("dock"),
        QJsonObject{{QStringLiteral("iconSize"), 72}}}}));
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 1, 3000);
    QCOMPARE(store.forScreen(QStringLiteral("dock"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("iconSize")).toInt(), 72);
    changed.clear();
    QSaveFile atomic(path);
    QVERIFY(atomic.open(QIODevice::WriteOnly));
    const QByteArray replacement = QJsonDocument(QJsonObject{{QStringLiteral("dock"),
        QJsonObject{{QStringLiteral("iconSize"), 68}}}}).toJson();
    QCOMPARE(atomic.write(replacement), replacement.size());
    QVERIFY(atomic.commit());
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 1, 3000);
    QCOMPARE(store.forScreen(QStringLiteral("dock"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("iconSize")).toInt(), 68);
    changed.clear();
    QVERIFY(QFile::remove(path));
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 1, 3000);
    QCOMPARE(store.forScreen(QStringLiteral("dock"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("iconSize")).toInt(),
             store.dock().value(QStringLiteral("iconSize")).toInt());
    QTest::qWait(100);
    changed.clear();
    QVERIFY(StoreFixture::writeBytes(QFileInfo(path).absolutePath() + QStringLiteral("/unrelated"), "x"));
    QTest::qWait(100);
    QCOMPARE(changed.count(), 0);
}

void TestOverlays::globalFallbackAndMetadata()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    const QVariantMap values =
        store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"));
    QCOMPARE(values.value(QStringLiteral("barHeight")).toInt(), 28);
    QCOMPARE(values.value(QStringLiteral("_screen")).toString(),
             QStringLiteral("DP-1"));
    QCOMPARE(values.value(QStringLiteral("_overlay")).toBool(), false);
    const QVariantList globalOnly =
        values.value(QStringLiteral("_globalOnly")).toList();
    QVERIFY(globalOnly.contains(QStringLiteral("accent")));
    QVERIFY(!globalOnly.contains(QStringLiteral("barHeight")));
    QCOMPARE(values.value(QStringLiteral("accent")).toString(),
             QStringLiteral("#0A84FF"));
}

void TestOverlays::overlayOverridesOnlyThatScreen()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QSignalSpy genSpy(&store, &SettingsStore::generationChanged);
    QVERIFY(store.setForScreen(QStringLiteral("bar"), QStringLiteral("DP-1"),
                               QStringLiteral("barHeight"), 36));
    QCOMPARE(genSpy.count(), 1);

    QCOMPARE(store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("barHeight"))
                 .toInt(),
             36);
    QCOMPARE(store.forScreen(QStringLiteral("bar"), QStringLiteral("HDMI-A-1"))
                 .value(QStringLiteral("barHeight"))
                 .toInt(),
             28);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(),
             28);
}

void TestOverlays::overlayPersists()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QVERIFY(store.setForScreen(QStringLiteral("dock"),
                               QStringLiteral("DP-1"),
                               QStringLiteral("iconSize"), 64));
    QVERIFY(QFile::exists(fixture.monitorPath(QStringLiteral("DP-1"))));

    const QJsonObject saved =
        StoreFixture::readJson(fixture.monitorPath(QStringLiteral("DP-1")));
    QCOMPARE(saved.value(QStringLiteral("_version")).toInt(), 1);
    QCOMPARE(saved.value(QStringLiteral("dock"))
                 .toObject()
                 .value(QStringLiteral("iconSize"))
                 .toInt(),
             64);

    // A second store reads the overlay from disk.
    SettingsStore second;
    QCOMPARE(second.forScreen(QStringLiteral("dock"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("iconSize"))
                 .toInt(),
             64);
}

void TestOverlays::globalOnlyKeyForwardsToGlobal()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QVERIFY(store.setForScreen(QStringLiteral("bar"), QStringLiteral("DP-1"),
                               QStringLiteral("accent"),
                               QStringLiteral("#FF0000")));
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("accent")).toString(),
             QStringLiteral("#FF0000"));

    const QString path = fixture.monitorPath(QStringLiteral("DP-1"));
    QCOMPARE(QFile::exists(path), false);
}

void TestOverlays::globalOnlyListsMatchPolicy()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    const QStringList glassKeys = store.globalOnly(QStringLiteral("glass"));
    QCOMPARE(glassKeys, Defaults::instance().section(QStringLiteral("glass")).keys());

    const QStringList barKeys = store.globalOnly(QStringLiteral("bar"));
    QVERIFY(barKeys.contains(QStringLiteral("accent")));
    QVERIFY(!barKeys.contains(QStringLiteral("barHeight")));
    QVERIFY(!barKeys.contains(QStringLiteral("barEnabled")));

    QVERIFY(store.globalOnly(QStringLiteral("input")).contains(QStringLiteral("kbRepeatRate")));
    QVERIFY(store.globalOnly(QStringLiteral("power")).contains(QStringLiteral("idleLockMinutes")));
    QVERIFY(store.globalOnly(QStringLiteral("notifications")).contains(QStringLiteral("notifDnd")));
    QVERIFY(store.globalOnly(QStringLiteral("spotlight")).contains(QStringLiteral("spotlightApps")));
    QVERIFY(store.globalOnly(QStringLiteral("system")).contains(QStringLiteral("gamingMode")));

    QVERIFY(store.globalOnly(QStringLiteral("nope")).isEmpty());
}

void TestOverlays::invalidScreenIsRejected()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QCOMPARE(store.setForScreen(QStringLiteral("bar"), QStringLiteral("../evil"),
                                QStringLiteral("barHeight"), 40),
             false);
    QCOMPARE(store.monitorPath(QStringLiteral("../evil")), QString());
    QCOMPARE(store.monitorPath(QStringLiteral("..")), QString());
    QCOMPARE(store.monitorPath(QStringLiteral("")), QString());

    bool found = false;
    for (const QVariant &entry : store.diagnostics()) {
        if (entry.toMap().value(QStringLiteral("code")).toString()
            == QLatin1String("monitor.name"))
            found = true;
    }
    QVERIFY(found);
}

void TestOverlays::brokenOverlayFallsBackWithDiagnostic()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    QVERIFY(StoreFixture::writeBytes(
        fixture.monitorPath(QStringLiteral("DP-1")), QByteArrayLiteral("{")));

    SettingsStore store;
    const QVariantMap values =
        store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"));
    QCOMPARE(values.value(QStringLiteral("barHeight")).toInt(), 28);

    bool found = false;
    for (const QVariant &entry : store.diagnostics()) {
        if (entry.toMap().value(QStringLiteral("code")).toString()
            == QLatin1String("monitor.parse"))
            found = true;
    }
    QVERIFY(found);
}

void TestOverlays::overlayKeepsOtherSections()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    const QJsonObject raw = {
        {QStringLiteral("_version"), 1},
        {QStringLiteral("dock"),
         QJsonObject{{QStringLiteral("iconSize"), 44}}},
        {QStringLiteral("futureSection"),
         QJsonObject{{QStringLiteral("note"), QStringLiteral("keep")}}},
    };
    QVERIFY(StoreFixture::writeJson(fixture.monitorPath(QStringLiteral("DP-1")),
                                    raw));

    SettingsStore store;
    QVERIFY(store.setForScreen(QStringLiteral("bar"), QStringLiteral("DP-1"),
                               QStringLiteral("barHeight"), 38));
    const QJsonObject saved =
        StoreFixture::readJson(fixture.monitorPath(QStringLiteral("DP-1")));
    QCOMPARE(saved.value(QStringLiteral("dock"))
                 .toObject()
                 .value(QStringLiteral("iconSize"))
                 .toInt(),
             44);
    QCOMPARE(saved.value(QStringLiteral("futureSection"))
                 .toObject()
                 .value(QStringLiteral("note"))
                 .toString(),
             QStringLiteral("keep"));
    QCOMPARE(saved.value(QStringLiteral("bar"))
                 .toObject()
                 .value(QStringLiteral("barHeight"))
                 .toInt(),
             38);
}

void TestOverlays::resetDoesNotDoubleBumpGeneration()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QVERIFY(store.setForScreen(QStringLiteral("bar"), QStringLiteral("DP-1"),
                               QStringLiteral("barHeight"), 36));
    QCOMPARE(store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("barHeight")).toInt(),
             36);

    QSignalSpy genSpy(&store, &SettingsStore::generationChanged);
    QVERIFY(store.reset(QStringLiteral("bar")));
    QTest::qWait(250);
    QCOMPARE(genSpy.count(), 1);
    QCOMPARE(store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("barHeight")).toInt(),
             28);

    QVERIFY(store.setForScreen(QStringLiteral("bar"), QStringLiteral("DP-1"),
                               QStringLiteral("barHeight"), 40));
    QVERIFY(store.setForScreen(QStringLiteral("dock"), QStringLiteral("DP-1"),
                               QStringLiteral("iconSize"), 64));
    QTest::qWait(150);
    genSpy.clear();

    QVERIFY(store.reset(QStringLiteral("bar")));
    QTest::qWait(250);
    QCOMPARE(genSpy.count(), 1);
    QCOMPARE(store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("barHeight")).toInt(),
             28);
    QCOMPARE(store.forScreen(QStringLiteral("dock"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("iconSize")).toInt(),
             64);

    genSpy.clear();
    QVERIFY(StoreFixture::writeJson(fixture.monitorPath(QStringLiteral("DP-1")),
                                    {{QStringLiteral("dock"),
                                      QJsonObject{{QStringLiteral("iconSize"), 72}}}}));
    QTRY_VERIFY_WITH_TIMEOUT(genSpy.count() >= 1, 3000);
    QCOMPARE(store.forScreen(QStringLiteral("dock"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("iconSize")).toInt(),
             72);
}

void TestOverlays::forScreenCacheStaysFresh()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    const QVariantMap first = store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"));
    const QVariantMap cached = store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"));
    QCOMPARE(cached, first);
    QCOMPARE(cached.value(QStringLiteral("barHeight")).toInt(), 28);

    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 32));
    QCOMPARE(store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("barHeight")).toInt(),
             32);

    QVERIFY(store.setForScreen(QStringLiteral("bar"), QStringLiteral("DP-1"),
                               QStringLiteral("barHeight"), 42));
    QCOMPARE(store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("barHeight")).toInt(),
             42);
    QCOMPARE(store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("_overlay")).toBool(),
             true);

    QSignalSpy genSpy(&store, &SettingsStore::generationChanged);
    QVERIFY(StoreFixture::writeJson(fixture.monitorPath(QStringLiteral("DP-1")),
                                    {{QStringLiteral("bar"),
                                      QJsonObject{{QStringLiteral("barHeight"), 48}}}}));
    QTRY_VERIFY_WITH_TIMEOUT(genSpy.count() >= 1, 3000);
    QCOMPARE(store.forScreen(QStringLiteral("bar"), QStringLiteral("DP-1"))
                 .value(QStringLiteral("barHeight")).toInt(),
             48);
}

QTEST_GUILESS_MAIN(TestOverlays)

#include "tst_overlays.moc"
