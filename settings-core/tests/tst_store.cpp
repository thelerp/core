#include <QtTest>

#include "Defaults.h"
#include "SchemaKeys.h"
#include "SettingsStore.h"

#include "TestSupport.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>

using namespace SettingsCore;

namespace {

QVariantList diagnosticsWithCode(const SettingsStore &store, const QString &code)
{
    QVariantList matches;
    for (const QVariant &entry : store.diagnostics()) {
        if (entry.toMap().value(QStringLiteral("code")).toString() == code)
            matches.append(entry);
    }
    return matches;
}

} // namespace

class TestStore : public QObject
{
    Q_OBJECT

private slots:
    void missingFileUsesDefaultsAndDoesNotWrite();
    void appearanceDefaultsAndNotification();
    void unknownKeysAreQuarantinedAndSurviveSave();
    void unknownTopLevelKeysSurviveSave();
    void wrongTypeIsRejected();
    void outOfRangeIsClamped();
    void invalidEnumIsRejected();
    void boolStringsAreCoerced();
    void resetRestoresDefaults();
    void loadClampsAndValidates();
    void malformedConfigKeepsDefaultsAndRetries();
    void validConfigIsNotRewrittenOnLoad();
    void externalEditReloadsStore();
    void generationBumpsOnPatchAndReset();
    void valuesAreCurrentWhenGenerationChanges();
    void titlebarsResetIsSupported();
    void readOnlyProcessRejectsWrites();
    void externalEditMergesPendingChanges();
    void externalEditKeepsPendingReset();
    void malformedExternalEditPausesPendingSave();
    void watcherMergesPendingChanges();
    void reloadDuringChangeNotificationKeepsLocalEdit();
    void externalReloadOmittingBarUsesDefaults();
    void glassWriteUsesStrictBoolPolicy();
    void glassNumberWriteRejectsBool();
    void readOnlyLoadNormalizesWithoutWriting();
    void missingVersionIsStampedOnLoad();
    void perSectionAndKeySignalsAreSelective();
    void patchBatchAppliesMultipleSectionsAtomically();
    void dbusServiceAndReadOnlyClientSync();
    void destructorFlushesPendingWrites();
    void readOnlyDBusSuppressesStaleInotifyAndFallsBack();
    void dbusOwnerReclaimsAfterPreviousExits();
    void systemBaseLayerOverridesDefaultsAndSurvivesReset();
    void modifiedTrackingAndSystemBaseComparison();
    void systemBaseRejectsSymlinkAndOversizedFiles();
    void reloadPicksUpUpdatedSystemBaseWhenNoUserFileExists();
    void adminPolicyLocksEnforceImmutabilityAndSystemBase();
    void adminPolicyLocksIgnoreMissingInvalidSymlinkAndOversizedFiles();
    void generatedSchemaKeysMatchRuntimeSchema();
};

void TestStore::missingFileUsesDefaultsAndDoesNotWrite()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QCOMPARE(store.ready(), true);
    QVERIFY(store.generation() >= 1);
    QCOMPARE(store.bar().value(QStringLiteral("barHeight")).toInt(), 28);
    QCOMPARE(QFile::exists(fixture.configPath()), false);
    QCOMPARE(store.path(), fixture.configPath());
    QCOMPARE(store.configHome(), fixture.root());
}

void TestStore::appearanceDefaultsAndNotification()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QCOMPARE(store.appearance().value(QStringLiteral("variant")).toString(),
             QStringLiteral("mac"));
    QCOMPARE(store.appearance().value(QStringLiteral("trafficLights")).toString(),
             QStringLiteral("liquid"));

    QSignalSpy changed(&store, &SettingsStore::changed);
    QVERIFY(store.set(QStringLiteral("appearance"),
                      QStringLiteral("trafficLights"), QStringLiteral("flat")));
    QCOMPARE(changed.count(), 1);
    QCOMPARE(store.appearance().value(QStringLiteral("trafficLights")).toString(),
             QStringLiteral("flat"));
}

void TestStore::readOnlyProcessRejectsWrites()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    qputenv("LERP_SETTINGS_READ_ONLY", "1");
    SettingsStore store;
    qunsetenv("LERP_SETTINGS_READ_ONLY");

    QCOMPARE(store.ready(), true);
    QVERIFY(!store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 31));
    QVERIFY(!store.patch(QStringLiteral("dock"),
                         QVariantMap{{QStringLiteral("iconSize"), 64}}));
    QVERIFY(!store.reset(QStringLiteral("bar")));
    QVERIFY(!store.setForScreen(QStringLiteral("dock"), QStringLiteral("DP-1"),
                               QStringLiteral("iconSize"), 64));
    store.flush();
    QCOMPARE(QFile::exists(fixture.configPath()), false);
}

void TestStore::externalEditMergesPendingChanges()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    const QJsonObject initial = {{QStringLiteral("_version"), 1},
        {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 28},
                                            {QStringLiteral("showSeconds"), false}}}};
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), initial));
    SettingsStore store;
    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 32));
    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("futureKey"), QStringLiteral("local")));
    const QJsonObject external = {{QStringLiteral("_version"), 1},
        {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 30},
                                            {QStringLiteral("showSeconds"), true},
                                            {QStringLiteral("externalKey"), 7}}}};
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), external));
    QVERIFY(store.reload());
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 32);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("showSeconds")).toBool(), true);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("futureKey")).toString(), QStringLiteral("local"));
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("externalKey")).toInt(), 7);
    store.flush();
    const QJsonObject saved = StoreFixture::readJson(fixture.configPath()).value(QStringLiteral("bar")).toObject();
    QCOMPARE(saved.value(QStringLiteral("barHeight")).toInt(), 32);
    QCOMPARE(saved.value(QStringLiteral("showSeconds")).toBool(), true);
    QCOMPARE(saved.value(QStringLiteral("externalKey")).toInt(), 7);
    QCOMPARE(saved.value(QStringLiteral("futureKey")).toString(), QStringLiteral("local"));
}

void TestStore::externalEditKeepsPendingReset()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 1},
        {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 35}}}}));
    SettingsStore store;
    QVERIFY(store.reset(QStringLiteral("bar")));
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 1},
        {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 40}}},
        {QStringLiteral("dock"), QJsonObject{{QStringLiteral("iconSize"), 72}}}}));
    QVERIFY(store.reload());
    QCOMPARE(store.bar().value(QStringLiteral("barHeight")).toInt(), 28);
    QCOMPARE(store.dock().value(QStringLiteral("iconSize")).toInt(), 72);
    store.flush();
    const QJsonObject saved = StoreFixture::readJson(fixture.configPath());
    QCOMPARE(saved.value(QStringLiteral("bar")).toObject().value(QStringLiteral("barHeight")).toInt(), 28);
    QCOMPARE(saved.value(QStringLiteral("dock")).toObject().value(QStringLiteral("iconSize")).toInt(), 72);
}

void TestStore::malformedExternalEditPausesPendingSave()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 1}}));
    SettingsStore store;
    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 32));
    const QByteArray partial = "{\"bar\":";
    QVERIFY(StoreFixture::writeBytes(fixture.configPath(), partial));
    QVERIFY(store.reload());
    QVERIFY(store.set(QStringLiteral("dock"), QStringLiteral("iconSize"), 72));
    store.flush();
    QFile file(fixture.configPath());
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), partial);
    file.close();

    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 1},
        {QStringLiteral("bar"), QJsonObject{{QStringLiteral("showSeconds"), true}}}}));
    QVERIFY(store.reload());
    store.flush();
    const QJsonObject saved = StoreFixture::readJson(fixture.configPath());
    QCOMPARE(saved.value(QStringLiteral("bar")).toObject().value(QStringLiteral("barHeight")).toInt(), 32);
    QCOMPARE(saved.value(QStringLiteral("bar")).toObject().value(QStringLiteral("showSeconds")).toBool(), true);
    QCOMPARE(saved.value(QStringLiteral("dock")).toObject().value(QStringLiteral("iconSize")).toInt(), 72);
}

void TestStore::watcherMergesPendingChanges()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 1},
        {QStringLiteral("bar"), QJsonObject{{QStringLiteral("showSeconds"), false}}}}));
    SettingsStore store;
    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 32));
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 1},
        {QStringLiteral("bar"), QJsonObject{{QStringLiteral("showSeconds"), true}}}}));
    QTRY_VERIFY_WITH_TIMEOUT(store.bar().value(QStringLiteral("showSeconds")).toBool(), 3000);
    QCOMPARE(store.bar().value(QStringLiteral("barHeight")).toInt(), 32);
    store.flush();
    const QJsonObject bar = StoreFixture::readJson(fixture.configPath()).value(QStringLiteral("bar")).toObject();
    QCOMPARE(bar.value(QStringLiteral("barHeight")).toInt(), 32);
    QCOMPARE(bar.value(QStringLiteral("showSeconds")).toBool(), true);
}

void TestStore::reloadDuringChangeNotificationKeepsLocalEdit()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 1},
        {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 28}}}}));
    SettingsStore store;
    bool reloaded = false;
    connect(&store, &SettingsStore::changed, &store, [&] {
        if (!reloaded) {
            reloaded = true;
            store.reload();
        }
    });
    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 32));
    QVERIFY(reloaded);
    QCOMPARE(store.bar().value(QStringLiteral("barHeight")).toInt(), 32);
    store.flush();
    QCOMPARE(StoreFixture::readJson(fixture.configPath()).value(QStringLiteral("bar"))
                 .toObject().value(QStringLiteral("barHeight")).toInt(), 32);
}

void TestStore::unknownKeysAreQuarantinedAndSurviveSave()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    const QJsonObject raw = {
        {QStringLiteral("_version"), 1},
        {QStringLiteral("bar"),
         QJsonObject{{QStringLiteral("barHeight"), 30},
                     {QStringLiteral("futureKey"), QJsonObject{{QStringLiteral("a"), 1}}}}},
    };
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), raw));

    SettingsStore store;
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(),
             30);
    QVERIFY(store.get(QStringLiteral("bar"), QStringLiteral("futureKey"))
                .toMap()
                .contains(QStringLiteral("a")));
    QVERIFY(!store.bar().contains(QStringLiteral("futureKey")));

    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 31));
    store.flush();

    const QJsonObject saved = StoreFixture::readJson(fixture.configPath());
    const QJsonObject bar = saved.value(QStringLiteral("bar")).toObject();
    QCOMPARE(bar.value(QStringLiteral("barHeight")).toInt(), 31);
    QVERIFY(bar.contains(QStringLiteral("futureKey")));
    QCOMPARE(bar.value(QStringLiteral("futureKey"))
                 .toObject()
                 .value(QStringLiteral("a"))
                 .toInt(),
             1);
}

void TestStore::unknownTopLevelKeysSurviveSave()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    const QJsonObject raw = {
        {QStringLiteral("_version"), 1},
        {QStringLiteral("userNote"), QStringLiteral("keep me")},
        {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 28}}},
    };
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), raw));

    SettingsStore store;
    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 29));
    store.flush();

    const QJsonObject saved = StoreFixture::readJson(fixture.configPath());
    QCOMPARE(saved.value(QStringLiteral("userNote")).toString(),
             QStringLiteral("keep me"));
}

void TestStore::wrongTypeIsRejected()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QSignalSpy diagnostics(&store, &SettingsStore::diagnosticsChanged);
    QCOMPARE(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"),
                       QStringLiteral("tall")),
             false);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(),
             28);
    QVERIFY(diagnostics.count() >= 1);
    QCOMPARE(diagnosticsWithCode(store, QStringLiteral("config.type")).size(), 1);
}

void TestStore::outOfRangeIsClamped()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QCOMPARE(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 999),
             true);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(),
             48);
    QCOMPARE(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 1),
             true);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(),
             18);
    QCOMPARE(diagnosticsWithCode(store, QStringLiteral("config.range")).size(), 2);
}

void TestStore::invalidEnumIsRejected()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QCOMPARE(store.set(QStringLiteral("glass"), QStringLiteral("style"),
                       QStringLiteral("nope")),
             false);
    QCOMPARE(store.get(QStringLiteral("glass"), QStringLiteral("style")).toString(),
             QStringLiteral("liquid"));
    QCOMPARE(diagnosticsWithCode(store, QStringLiteral("config.enum")).size(), 1);

    QCOMPARE(store.set(QStringLiteral("dock"), QStringLiteral("hideMode"),
                       QStringLiteral("sometimes")),
             false);
    QCOMPARE(store.get(QStringLiteral("dock"), QStringLiteral("hideMode")).toString(),
             QStringLiteral("smart"));
}

void TestStore::boolStringsAreCoerced()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QCOMPARE(store.set(QStringLiteral("bar"), QStringLiteral("showTray"),
                       QStringLiteral("false")),
             true);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("showTray")).toBool(),
             false);

    QCOMPARE(store.set(QStringLiteral("bar"), QStringLiteral("showTray"),
                       QStringLiteral("true")),
             true);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("showTray")).toBool(),
             true);
}

void TestStore::resetRestoresDefaults()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 40));
    const int before = store.generation();
    QVERIFY(store.reset(QStringLiteral("bar")));
    QVERIFY(store.generation() > before);
    QCOMPARE(store.bar(), Defaults::instance().section(QStringLiteral("bar")));

    store.flush();
    const QJsonObject saved = StoreFixture::readJson(fixture.configPath());
    QCOMPARE(saved.value(QStringLiteral("_version")).toInt(), 1);
    QCOMPARE(saved.value(QStringLiteral("bar"))
                 .toObject()
                 .value(QStringLiteral("barHeight"))
                 .toInt(),
             28);
}

void TestStore::loadClampsAndValidates()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    const QJsonObject raw = {
        {QStringLiteral("_version"), 1},
        {QStringLiteral("bar"),
         QJsonObject{
             {QStringLiteral("barHeight"), QStringLiteral("35")},
             {QStringLiteral("profile"), 3},
             {QStringLiteral("future"), 1},
         }},
        {QStringLiteral("dock"),
         QJsonObject{{QStringLiteral("hideMode"), QStringLiteral("bogus")},
                     {QStringLiteral("iconSize"), 999}}},
        {QStringLiteral("glass"),
         QJsonObject{{QStringLiteral("opacity"), 9.0}}},
    };
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), raw));

    SettingsStore store;
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(),
             35);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("profile")).toString(),
             QStringLiteral("full"));
    QCOMPARE(store.get(QStringLiteral("dock"), QStringLiteral("hideMode")).toString(),
             QStringLiteral("smart"));
    QCOMPARE(store.get(QStringLiteral("dock"), QStringLiteral("iconSize")).toInt(),
             128);
    QCOMPARE(store.get(QStringLiteral("glass"), QStringLiteral("opacity")).toDouble(),
             1.0);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("future")).toInt(), 1);

    // Load normalization is persisted once.
    store.flush();
    const QJsonObject saved = StoreFixture::readJson(fixture.configPath());
    QCOMPARE(saved.value(QStringLiteral("bar"))
                 .toObject()
                 .value(QStringLiteral("barHeight"))
                 .toInt(),
             35);
    QCOMPARE(saved.value(QStringLiteral("dock"))
                 .toObject()
                 .value(QStringLiteral("iconSize"))
                 .toInt(),
             128);
}

void TestStore::malformedConfigKeepsDefaultsAndRetries()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    QVERIFY(StoreFixture::writeBytes(fixture.configPath(), QByteArrayLiteral("{")));

    SettingsStore store;
    QCOMPARE(store.ready(), true);
    QCOMPARE(store.bar().value(QStringLiteral("barHeight")).toInt(), 28);
    QCOMPARE(diagnosticsWithCode(store, QStringLiteral("config.parse")).size(), 1);

    QVERIFY(StoreFixture::writeJson(
        fixture.configPath(),
        QJsonObject{{QStringLiteral("_version"), 1},
                    {QStringLiteral("bar"),
                     QJsonObject{{QStringLiteral("barHeight"), 42}}}}));
    QVERIFY(store.reload());
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(),
             42);
    QVERIFY(diagnosticsWithCode(store, QStringLiteral("config.parse")).isEmpty());
}

void TestStore::validConfigIsNotRewrittenOnLoad()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    const QJsonObject raw = {
        {QStringLiteral("_version"), 1},
        {QStringLiteral("bar"),
         QJsonObject{{QStringLiteral("barHeight"), 30},
                     {QStringLiteral("showTray"), false}}},
        {QStringLiteral("glass"), QJsonObject{{QStringLiteral("opacity"), 0.5}}},
    };
    const QByteArray bytes =
        QJsonDocument(raw).toJson(QJsonDocument::Compact);
    QVERIFY(StoreFixture::writeBytes(fixture.configPath(), bytes));

    SettingsStore store;
    store.flush();

    QFile file(fixture.configPath());
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), bytes);
}

void TestStore::externalEditReloadsStore()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(),
             28);

    QVERIFY(StoreFixture::writeJson(
        fixture.configPath(),
        QJsonObject{{QStringLiteral("_version"), 1},
                    {QStringLiteral("bar"),
                     QJsonObject{{QStringLiteral("barHeight"), 33}}}}));

    QTRY_COMPARE_WITH_TIMEOUT(
        store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(),
        33, 5000);
}

void TestStore::generationBumpsOnPatchAndReset()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    const int loaded = store.generation();
    QSignalSpy spy(&store, &SettingsStore::generationChanged);
    QVERIFY(store.patch(QStringLiteral("bar"),
                        QVariantMap{{QStringLiteral("barHeight"), 29},
                                    {QStringLiteral("showTray"), false}}));
    QCOMPARE(store.generation(), loaded + 1);
    QCOMPARE(spy.count(), 1);

    QVERIFY(store.reset(QStringLiteral("dock")));
    QCOMPARE(store.generation(), loaded + 2);
}

// QML binds sections (Settings.dock) to NOTIFY changed and reloads on
// generationChanged; `changed` must come first or the reload reads the
// previous generation (the Dock saved its old pin list back over a new pin).
void TestStore::valuesAreCurrentWhenGenerationChanges()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QStringList order;
    connect(&store, &SettingsStore::changed, &store, [&order]() { order << QStringLiteral("changed"); });
    connect(&store, &SettingsStore::generationChanged, &store, [&order]() { order << QStringLiteral("generation"); });
    QVERIFY(store.patch(QStringLiteral("bar"), QVariantMap{{QStringLiteral("barHeight"), 31}}));
    QCOMPARE(order, (QStringList{QStringLiteral("changed"), QStringLiteral("generation")}));
}

void TestStore::titlebarsResetIsSupported()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QVERIFY(store.patch(QStringLiteral("titlebars"),
                        QVariantMap{{QStringLiteral("hidden"),
                                     QVariantList{QStringLiteral("org.example")}}}));
    QCOMPARE(store.titlebars().value(QStringLiteral("hidden")).toList().size(), 1);
    QVERIFY(store.reset(QStringLiteral("titlebars")));
    QVERIFY(store.titlebars().value(QStringLiteral("hidden")).toList().isEmpty());
}

void TestStore::externalReloadOmittingBarUsesDefaults()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    QVERIFY(StoreFixture::writeJson(
        fixture.configPath(),
        QJsonObject{
            {QStringLiteral("_version"), 1},
            {QStringLiteral("glass"),
             QJsonObject{{QStringLiteral("opacity"), 0.5}}},
            {QStringLiteral("bar"),
             QJsonObject{{QStringLiteral("barHeight"), 35}}},
        }));

    SettingsStore store;
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(),
             35);

    // applyObject fills omitted sections from defaults instead of keeping stale values.
    QVERIFY(StoreFixture::writeJson(
        fixture.configPath(),
        QJsonObject{
            {QStringLiteral("_version"), 1},
            {QStringLiteral("glass"),
             QJsonObject{{QStringLiteral("opacity"), 0.5}}},
        }));
    QVERIFY(store.reload());
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(),
             28);
}

void TestStore::glassWriteUsesStrictBoolPolicy()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QVERIFY(store.set(QStringLiteral("glass"), QStringLiteral("enabled"),
                      QStringLiteral("yes")));
    QCOMPARE(variantTypeName(store.get(QStringLiteral("glass"),
                                       QStringLiteral("enabled"))),
             QStringLiteral("bool"));
    QCOMPARE(store.get(QStringLiteral("glass"), QStringLiteral("enabled")).toBool(),
             true);

    QVERIFY(store.set(QStringLiteral("glass"), QStringLiteral("enabled"), 1));
    QCOMPARE(variantTypeName(store.get(QStringLiteral("glass"),
                                       QStringLiteral("enabled"))),
             QStringLiteral("bool"));
    QCOMPARE(store.get(QStringLiteral("glass"), QStringLiteral("enabled")).toBool(),
             true);

    QVERIFY(store.set(QStringLiteral("glass"), QStringLiteral("liveWindows"),
                      QStringLiteral("false")));
    QCOMPARE(store.get(QStringLiteral("glass"), QStringLiteral("liveWindows"))
                 .toBool(),
             true);

    QVERIFY(store.set(QStringLiteral("glass"),
                      QStringLiteral("reduceTransparency"),
                      QStringLiteral("true")));
    QCOMPARE(store.get(QStringLiteral("glass"),
                       QStringLiteral("reduceTransparency"))
                 .toBool(),
             false);

    QVERIFY(store.set(QStringLiteral("glass"),
                      QStringLiteral("reduceTransparency"), true));
    QCOMPARE(store.get(QStringLiteral("glass"),
                       QStringLiteral("reduceTransparency"))
                 .toBool(),
             true);

    QVERIFY(store.set(QStringLiteral("glass"), QStringLiteral("enabled"), false));
    QCOMPARE(store.get(QStringLiteral("glass"), QStringLiteral("enabled")).toBool(),
             false);

    QVERIFY(diagnosticsWithCode(store, QStringLiteral("config.type")).isEmpty());
}

void TestStore::glassNumberWriteRejectsBool()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QCOMPARE(store.set(QStringLiteral("glass"), QStringLiteral("opacity"), true),
             false);
    QCOMPARE(store.get(QStringLiteral("glass"), QStringLiteral("opacity")).toDouble(),
             0.42);
    QCOMPARE(diagnosticsWithCode(store, QStringLiteral("config.type")).size(), 1);
    QCOMPARE(store.diagnostics()
                 .first()
                 .toMap()
                 .value(QStringLiteral("path"))
                 .toString(),
             QStringLiteral("glass.opacity"));
}

void TestStore::readOnlyLoadNormalizesWithoutWriting()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    const QJsonObject raw = {
        {QStringLiteral("_version"), 1},
        {QStringLiteral("bar"),
         QJsonObject{{QStringLiteral("barHeight"), 999}}},
    };
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), raw));

    QFile file(fixture.configPath());
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QByteArray before = file.readAll();
    file.close();

    qputenv("LERP_SETTINGS_READ_ONLY", "1");
    SettingsStore store;
    qunsetenv("LERP_SETTINGS_READ_ONLY");

    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(),
             48);
    store.flush();

    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), before);
}

void TestStore::missingVersionIsStampedOnLoad()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    const QJsonObject raw = {
        {QStringLiteral("bar"),
         QJsonObject{{QStringLiteral("barHeight"), 30}}},
    };
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), raw));

    SettingsStore store;
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 30);
    store.flush();

    const QJsonObject saved = StoreFixture::readJson(fixture.configPath());
    QCOMPARE(saved.value(QStringLiteral("_version")).toInt(), 1);
    QCOMPARE(saved.value(QStringLiteral("bar")).toObject().value(QStringLiteral("barHeight")).toInt(), 30);
}

void TestStore::perSectionAndKeySignalsAreSelective()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QSignalSpy appearanceSpy(&store, &SettingsStore::appearanceChanged);
    QSignalSpy glassSpy(&store, &SettingsStore::glassChanged);
    QSignalSpy barSpy(&store, &SettingsStore::barChanged);
    QSignalSpy dockSpy(&store, &SettingsStore::dockChanged);
    QSignalSpy widgetsSpy(&store, &SettingsStore::widgetsChanged);
    QSignalSpy tokensSpy(&store, &SettingsStore::tokensChanged);
    QSignalSpy pluginsSpy(&store, &SettingsStore::pluginsChanged);
    QSignalSpy titlebarsSpy(&store, &SettingsStore::titlebarsChanged);
    QSignalSpy inputSpy(&store, &SettingsStore::inputChanged);
    QSignalSpy powerSpy(&store, &SettingsStore::powerChanged);
    QSignalSpy notificationsSpy(&store, &SettingsStore::notificationsChanged);
    QSignalSpy spotlightSpy(&store, &SettingsStore::spotlightChanged);
    QSignalSpy systemSpy(&store, &SettingsStore::systemChanged);
    QSignalSpy keySpy(&store, &SettingsStore::keyChanged);
    QSignalSpy changedSpy(&store, &SettingsStore::changed);
    QSignalSpy genSpy(&store, &SettingsStore::generationChanged);

    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 34));
    QCOMPARE(barSpy.count(), 1);
    QCOMPARE(appearanceSpy.count(), 0);
    QCOMPARE(glassSpy.count(), 0);
    QCOMPARE(dockSpy.count(), 0);
    QCOMPARE(widgetsSpy.count(), 0);
    QCOMPARE(tokensSpy.count(), 0);
    QCOMPARE(pluginsSpy.count(), 0);
    QCOMPARE(titlebarsSpy.count(), 0);
    QCOMPARE(inputSpy.count(), 0);
    QCOMPARE(powerSpy.count(), 0);
    QCOMPARE(notificationsSpy.count(), 0);
    QCOMPARE(spotlightSpy.count(), 0);
    QCOMPARE(systemSpy.count(), 0);
    QCOMPARE(changedSpy.count(), 1);
    QCOMPARE(genSpy.count(), 1);
    QCOMPARE(keySpy.count(), 1);
    QCOMPARE(keySpy.at(0).at(0).toString(), QStringLiteral("bar"));
    QCOMPARE(keySpy.at(0).at(1).toString(), QStringLiteral("barHeight"));

    // Each of the 5 new sections fires only its own signal.
    QVERIFY(store.set(QStringLiteral("input"), QStringLiteral("kbRepeatRate"), 45));
    QCOMPARE(inputSpy.count(), 1);
    QCOMPARE(powerSpy.count(), 0);
    QCOMPARE(barSpy.count(), 1);

    QVERIFY(store.set(QStringLiteral("power"), QStringLiteral("idleLockMinutes"), 15));
    QCOMPARE(powerSpy.count(), 1);
    QCOMPARE(notificationsSpy.count(), 0);

    QVERIFY(store.set(QStringLiteral("notifications"), QStringLiteral("notifDnd"), true));
    QCOMPARE(notificationsSpy.count(), 1);
    QCOMPARE(spotlightSpy.count(), 0);

    QVERIFY(store.set(QStringLiteral("spotlight"), QStringLiteral("spotlightCalc"), false));
    QCOMPARE(spotlightSpy.count(), 1);
    QCOMPARE(systemSpy.count(), 0);

    QVERIFY(store.set(QStringLiteral("system"), QStringLiteral("gamingMode"), true));
    QCOMPARE(systemSpy.count(), 1);
    QCOMPARE(barSpy.count(), 1);

    // External reload touching only dock fires dockChanged() and not barChanged().
    barSpy.clear();
    dockSpy.clear();
    inputSpy.clear();
    powerSpy.clear();
    notificationsSpy.clear();
    spotlightSpy.clear();
    systemSpy.clear();
    keySpy.clear();
    QVERIFY(StoreFixture::writeJson(
        fixture.configPath(),
        QJsonObject{{QStringLiteral("_version"), 1},
                    {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 34}}},
                    {QStringLiteral("input"), QJsonObject{{QStringLiteral("kbRepeatRate"), 45}}},
                    {QStringLiteral("power"), QJsonObject{{QStringLiteral("idleLockMinutes"), 15}}},
                    {QStringLiteral("notifications"), QJsonObject{{QStringLiteral("notifDnd"), true}}},
                    {QStringLiteral("spotlight"), QJsonObject{{QStringLiteral("spotlightCalc"), false}}},
                    {QStringLiteral("system"), QJsonObject{{QStringLiteral("gamingMode"), true}}},
                    {QStringLiteral("dock"), QJsonObject{{QStringLiteral("iconSize"), 68}}}}));
    QVERIFY(store.reload());
    QCOMPARE(dockSpy.count(), 1);
    QCOMPARE(barSpy.count(), 0);
    QCOMPARE(inputSpy.count(), 0);
    QCOMPARE(powerSpy.count(), 0);
    QCOMPARE(notificationsSpy.count(), 0);
    QCOMPARE(spotlightSpy.count(), 0);
    QCOMPARE(systemSpy.count(), 0);
    QCOMPARE(keySpy.count(), 1);
    QCOMPARE(keySpy.at(0).at(0).toString(), QStringLiteral("dock"));
    QCOMPARE(keySpy.at(0).at(1).toString(), QStringLiteral("iconSize"));
}

void TestStore::patchBatchAppliesMultipleSectionsAtomically()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    QVERIFY(!store.patchBatch(QVariantMap{}));
    QVERIFY(!store.patchBatch(QVariantMap{{QStringLiteral("nope"), QVariantMap{{QStringLiteral("a"), 1}}}}));

    QSignalSpy barSpy(&store, &SettingsStore::barChanged);
    QSignalSpy dockSpy(&store, &SettingsStore::dockChanged);
    QSignalSpy glassSpy(&store, &SettingsStore::glassChanged);
    QSignalSpy keySpy(&store, &SettingsStore::keyChanged);
    QSignalSpy changedSpy(&store, &SettingsStore::changed);
    QSignalSpy genSpy(&store, &SettingsStore::generationChanged);

    const QVariantMap batch = {
        {QStringLiteral("bar"), QVariantMap{{QStringLiteral("barHeight"), 36},
                                            {QStringLiteral("showTray"), false}}},
        {QStringLiteral("dock"), QVariantMap{{QStringLiteral("iconSize"), 72}}},
    };
    QVERIFY(store.patchBatch(batch));
    QCOMPARE(barSpy.count(), 1);
    QCOMPARE(dockSpy.count(), 1);
    QCOMPARE(glassSpy.count(), 0);
    QCOMPARE(changedSpy.count(), 1);
    QCOMPARE(genSpy.count(), 1);
    QCOMPARE(keySpy.count(), 3);

    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 36);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("showTray")).toBool(), false);
    QCOMPARE(store.get(QStringLiteral("dock"), QStringLiteral("iconSize")).toInt(), 72);

    store.flush();
    const QJsonObject saved = StoreFixture::readJson(fixture.configPath());
    QCOMPARE(saved.value(QStringLiteral("bar")).toObject().value(QStringLiteral("barHeight")).toInt(), 36);
    QCOMPARE(saved.value(QStringLiteral("dock")).toObject().value(QStringLiteral("iconSize")).toInt(), 72);
}

void TestStore::dbusServiceAndReadOnlyClientSync()
{
    if (!QDBusConnection::sessionBus().isConnected())
        QSKIP("session D-Bus is unavailable");

    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    const QString serviceName = QStringLiteral("org.lerp.Settings.Test.p%1")
        .arg(QCoreApplication::applicationPid());
    qputenv("LERP_SETTINGS_DBUS_SERVICE", serviceName.toLocal8Bit());

    SettingsStore server;

    qputenv("LERP_SETTINGS_READ_ONLY", "1");
    SettingsStore client;
    qunsetenv("LERP_SETTINGS_READ_ONLY");

    // Verify direct D-Bus Get / GetSection / Set with nested arrays/objects.
    QDBusMessage getMsg = QDBusMessage::createMethodCall(
        serviceName, QStringLiteral("/org/lerp/Settings"),
        QStringLiteral("org.lerp.Settings"), QStringLiteral("Get"));
    getMsg << QStringLiteral("bar") << QStringLiteral("barHeight");
    const QDBusMessage getReply = QDBusConnection::sessionBus().call(getMsg, QDBus::Block, 2000);
    QCOMPARE(getReply.type(), QDBusMessage::ReplyMessage);
    QCOMPARE(getReply.arguments().value(0).toString(), QStringLiteral("28"));

    QSignalSpy clientBarSpy(&client, &SettingsStore::barChanged);
    QSignalSpy clientDockSpy(&client, &SettingsStore::dockChanged);
    QSignalSpy clientPowerSpy(&client, &SettingsStore::powerChanged);
    QSignalSpy clientGlassSpy(&client, &SettingsStore::glassChanged);

    // Client forwards patchBatch over D-Bus and receives SectionChanged immediately (no disk flush).
    const QVariantMap batch = {
        {QStringLiteral("bar"), QVariantMap{{QStringLiteral("barHeight"), 38}}},
        {QStringLiteral("power"), QVariantMap{{QStringLiteral("idleLockMinutes"), 15}}},
        {QStringLiteral("spotlight"), QVariantMap{{QStringLiteral("emojiRecent"), QVariantList{QStringLiteral("🔥")}}}},
        {QStringLiteral("dock"), QVariantMap{{QStringLiteral("iconSize"), 64}}},
    };
    QVERIFY(client.patchBatch(batch));

    QTRY_COMPARE_WITH_TIMEOUT(server.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 38, 2000);
    QTRY_COMPARE_WITH_TIMEOUT(client.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 38, 2000);
    QTRY_COMPARE_WITH_TIMEOUT(client.get(QStringLiteral("power"), QStringLiteral("idleLockMinutes")).toInt(), 15, 2000);
    QTRY_COMPARE_WITH_TIMEOUT(client.get(QStringLiteral("dock"), QStringLiteral("iconSize")).toInt(), 64, 2000);
    QCOMPARE(client.get(QStringLiteral("spotlight"), QStringLiteral("emojiRecent")).toList().first().toString(), QStringLiteral("🔥"));
    QVERIFY(clientBarSpy.count() >= 1);
    QVERIFY(clientDockSpy.count() >= 1);
    QVERIFY(clientPowerSpy.count() >= 1);
    QCOMPARE(clientGlassSpy.count(), 0);
    QCOMPARE(QFile::exists(fixture.configPath()), false);

    // Client flush triggers server atomic write.
    client.flush();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(fixture.configPath()), 2000);
    const QJsonObject saved = StoreFixture::readJson(fixture.configPath());
    QCOMPARE(saved.value(QStringLiteral("bar")).toObject().value(QStringLiteral("barHeight")).toInt(), 38);
    QCOMPARE(saved.value(QStringLiteral("dock")).toObject().value(QStringLiteral("iconSize")).toInt(), 64);

    // Client reset forwards over D-Bus and syncs back.
    QVERIFY(client.reset(QStringLiteral("dock")));
    QTRY_COMPARE_WITH_TIMEOUT(client.get(QStringLiteral("dock"), QStringLiteral("iconSize")).toInt(), 52, 2000);
}

void TestStore::destructorFlushesPendingWrites()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    {
        SettingsStore store;
        QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 41));
        QCOMPARE(QFile::exists(fixture.configPath()), false);
    }

    QVERIFY(QFile::exists(fixture.configPath()));
    const QJsonObject saved = StoreFixture::readJson(fixture.configPath());
    QCOMPARE(saved.value(QStringLiteral("bar")).toObject().value(QStringLiteral("barHeight")).toInt(), 41);
}

void TestStore::readOnlyDBusSuppressesStaleInotifyAndFallsBack()
{
    if (!QDBusConnection::sessionBus().isConnected())
        QSKIP("session D-Bus is unavailable");

    StoreFixture clientFixture;
    QVERIFY(clientFixture.isValid());

    QTemporaryDir serverDir;
    QVERIFY(serverDir.isValid());

    const QString serviceName = QStringLiteral("org.lerp.Settings.TestRace.p%1")
        .arg(QCoreApplication::applicationPid());
    qputenv("LERP_SETTINGS_DBUS_SERVICE", serviceName.toLocal8Bit());
    auto envCleanup = qScopeGuard([&]() {
        qunsetenv("LERP_SETTINGS_DBUS_SERVICE");
        qunsetenv("LERP_SETTINGS_READ_ONLY");
        qputenv("XDG_CONFIG_HOME", clientFixture.root().toLocal8Bit());
    });

    // Server uses an isolated config root so writing to clientFixture.configPath() simulates
    // a delayed disk flush reaching client inotify without re-broadcasting from the server.
    qputenv("XDG_CONFIG_HOME", serverDir.path().toLocal8Bit());
    auto server = std::make_unique<SettingsStore>();

    qputenv("XDG_CONFIG_HOME", clientFixture.root().toLocal8Bit());
    qputenv("LERP_SETTINGS_READ_ONLY", "1");
    SettingsStore client;
    qunsetenv("LERP_SETTINGS_READ_ONLY");

    QVERIFY(server->set(QStringLiteral("bar"), QStringLiteral("barHeight"), 44));
    QTRY_COMPARE_WITH_TIMEOUT(client.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 44, 2000);

    // Delayed stale disk write of V1 (30) must NOT revert newer D-Bus V2 (44).
    QSignalSpy barSpy(&client, &SettingsStore::barChanged);
    QVERIFY(StoreFixture::writeJson(
        clientFixture.configPath(),
        QJsonObject{{QStringLiteral("_version"), 1},
                    {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 30}}}}));
    QTest::qWait(250);
    QCOMPARE(client.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 44);
    QCOMPARE(barSpy.count(), 0);

    // Once the D-Bus owner exits, inotify fallback reloads external disk edits again.
    server.reset();
    QTest::qWait(100);
    QVERIFY(StoreFixture::writeJson(
        clientFixture.configPath(),
        QJsonObject{{QStringLiteral("_version"), 1},
                    {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 36}}}}));
    QTRY_COMPARE_WITH_TIMEOUT(client.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 36, 3000);
}

void TestStore::dbusOwnerReclaimsAfterPreviousExits()
{
    if (!QDBusConnection::sessionBus().isConnected())
        QSKIP("session D-Bus is unavailable");

    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    const QString serviceName = QStringLiteral("org.lerp.Settings.TestReclaim.p%1")
        .arg(QCoreApplication::applicationPid());
    const QString connName = QStringLiteral("lerp-test-prev-owner");
    QDBusConnection prevBus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, connName);
    if (!prevBus.isConnected() || !prevBus.registerService(serviceName)) {
        QDBusConnection::disconnectFromBus(connName);
        QSKIP("could not claim temporary D-Bus name on second connection");
    }

    auto cleanup = qScopeGuard([&]() {
        qunsetenv("LERP_SETTINGS_DBUS_SERVICE");
        if (prevBus.isConnected())
            prevBus.unregisterService(serviceName);
        QDBusConnection::disconnectFromBus(connName);
    });

    qputenv("LERP_SETTINGS_DBUS_SERVICE", serviceName.toLocal8Bit());
    SettingsStore server;
    QVERIFY(server.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 39));

    // Previous owner still holds the name; releasing it must let server reclaim automatically.
    prevBus.unregisterService(serviceName);
    QDBusConnection::disconnectFromBus(connName);

    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QDBusMessage msg = QDBusMessage::createMethodCall(
            serviceName, QStringLiteral("/org/lerp/Settings"),
            QStringLiteral("org.lerp.Settings"), QStringLiteral("Get"));
        msg << QStringLiteral("bar") << QStringLiteral("barHeight");
        const QDBusMessage reply = QDBusConnection::sessionBus().call(msg, QDBus::Block, 500);
        return reply.type() == QDBusMessage::ReplyMessage
            && reply.arguments().value(0).toString() == QStringLiteral("39");
    }(), 2000);
}

void TestStore::systemBaseLayerOverridesDefaultsAndSurvivesReset()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    QTemporaryDir sysDir;
    QVERIFY(sysDir.isValid());
    const QString sysPath = sysDir.filePath(QStringLiteral("system-config.json"));

    const bool hadSysEnv = qEnvironmentVariableIsSet("LERP_SYSTEM_CONFIG");
    const QByteArray oldSysEnv = qgetenv("LERP_SYSTEM_CONFIG");
    auto restoreSysEnv = qScopeGuard([&]() {
        if (hadSysEnv)
            qputenv("LERP_SYSTEM_CONFIG", oldSysEnv);
        else
            qunsetenv("LERP_SYSTEM_CONFIG");
    });

    const QJsonObject sysConfig = {
        {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 36}}},
        {QStringLiteral("dock"), QJsonObject{{QStringLiteral("iconSize"), 64}}},
        {QStringLiteral("glass"), QJsonObject{{QStringLiteral("style"), QStringLiteral("frost")}}},
    };
    QVERIFY(StoreFixture::writeJson(sysPath, sysConfig));
    QFile sysFileBefore(sysPath);
    QVERIFY(sysFileBefore.open(QIODevice::ReadOnly));
    const QByteArray sysBytesBefore = sysFileBefore.readAll();
    sysFileBefore.close();

    qputenv("LERP_SYSTEM_CONFIG", sysPath.toLocal8Bit());

    {
        SettingsStore store;
        QCOMPARE(store.systemConfigPath(), sysPath);
        QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 36);
        QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("showSeconds")).toBool(), false);
        QCOMPARE(store.get(QStringLiteral("dock"), QStringLiteral("iconSize")).toInt(), 64);
        QCOMPARE(store.get(QStringLiteral("glass"), QStringLiteral("style")).toString(),
                 QStringLiteral("frost"));
        QCOMPARE(store.defaults(QStringLiteral("bar")).value(QStringLiteral("barHeight")).toInt(),
                 36);
        QCOMPARE(store.defaults(QStringLiteral("dock")).value(QStringLiteral("iconSize")).toInt(),
                 64);
        QCOMPARE(store.defaults(QStringLiteral("glass")).value(QStringLiteral("style")).toString(),
                 QStringLiteral("frost"));
    }

    // User config overrides system base; reset restores back to system base without mutating it.
    QVERIFY(StoreFixture::writeJson(
        fixture.configPath(),
        QJsonObject{{QStringLiteral("_version"), 1},
                    {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 42}}}}));

    {
        SettingsStore store;
        QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 42);
        QCOMPARE(store.get(QStringLiteral("dock"), QStringLiteral("iconSize")).toInt(), 64);
        QCOMPARE(store.get(QStringLiteral("glass"), QStringLiteral("style")).toString(),
                 QStringLiteral("frost"));

        QVERIFY(store.reset(QStringLiteral("bar")));
        QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 36);
        QCOMPARE(store.defaults(QStringLiteral("bar")).value(QStringLiteral("barHeight")).toInt(),
                 36);
        store.flush();

        const QJsonObject savedUser = StoreFixture::readJson(fixture.configPath());
        QCOMPARE(savedUser.value(QStringLiteral("bar"))
                     .toObject()
                     .value(QStringLiteral("barHeight"))
                     .toInt(),
                 36);
    }

    QFile sysFileAfter(sysPath);
    QVERIFY(sysFileAfter.open(QIODevice::ReadOnly));
    QCOMPARE(sysFileAfter.readAll(), sysBytesBefore);
    sysFileAfter.close();

    // Invalid values and unknown keys in system base are coerced or ignored safely.
    QVERIFY(QFile::remove(fixture.configPath()));
    const QJsonObject badSysConfig = {
        {QStringLiteral("bar"),
         QJsonObject{{QStringLiteral("barHeight"), 999},
                     {QStringLiteral("unknownSystemKey"), QStringLiteral("ignore-me")}}},
        {QStringLiteral("dock"), 123},
        {QStringLiteral("glass"),
         QJsonObject{{QStringLiteral("style"), QStringLiteral("bogus")},
                     {QStringLiteral("opacity"), true}}},
    };
    QVERIFY(StoreFixture::writeJson(sysPath, badSysConfig));

    {
        SettingsStore store;
        QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 48);
        QCOMPARE(store.defaults(QStringLiteral("bar")).value(QStringLiteral("barHeight")).toInt(),
                 48);
        QVERIFY(!store.defaults(QStringLiteral("bar")).contains(QStringLiteral("unknownSystemKey")));
        QVERIFY(!store.bar().contains(QStringLiteral("unknownSystemKey")));
        QCOMPARE(store.get(QStringLiteral("dock"), QStringLiteral("iconSize")).toInt(), 52);
        QCOMPARE(store.get(QStringLiteral("glass"), QStringLiteral("style")).toString(),
                 QStringLiteral("liquid"));
        QCOMPARE(store.get(QStringLiteral("glass"), QStringLiteral("opacity")).toDouble(), 0.42);
        QCOMPARE(diagnosticsWithCode(store, QStringLiteral("config.range")).size(), 1);
        QCOMPARE(diagnosticsWithCode(store, QStringLiteral("config.enum")).size(), 1);
        QCOMPARE(diagnosticsWithCode(store, QStringLiteral("config.type")).size(), 2);
    }

    // Malformed system base JSON falls back cleanly to embedded defaults.
    QVERIFY(StoreFixture::writeBytes(sysPath, QByteArrayLiteral("{broken")));
    {
        SettingsStore store;
        QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 28);
        QCOMPARE(diagnosticsWithCode(store, QStringLiteral("system.parse")).size(), 1);
    }
}

void TestStore::modifiedTrackingAndSystemBaseComparison()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    QTemporaryDir sysDir;
    QVERIFY(sysDir.isValid());
    const QString sysPath = sysDir.filePath(QStringLiteral("system-config.json"));

    const bool hadSysEnv = qEnvironmentVariableIsSet("LERP_SYSTEM_CONFIG");
    const QByteArray oldSysEnv = qgetenv("LERP_SYSTEM_CONFIG");
    auto restoreSysEnv = qScopeGuard([&]() {
        if (hadSysEnv)
            qputenv("LERP_SYSTEM_CONFIG", oldSysEnv);
        else
            qunsetenv("LERP_SYSTEM_CONFIG");
    });

    // Point to a non-existent system config so embedded defaults are tested hermetically.
    qputenv("LERP_SYSTEM_CONFIG", sysPath.toLocal8Bit());

    {
        SettingsStore store;
        QVERIFY(store.modifiedSummary().isEmpty());
        QVERIFY(store.modifiedKeys(QStringLiteral("bar")).isEmpty());
        QVERIFY(store.modifiedKeys(QStringLiteral("nonexistent")).isEmpty());
        QCOMPARE(store.isModified(QStringLiteral("bar"), QStringLiteral("barHeight")), false);
        QCOMPARE(store.isModified(QStringLiteral("bar"), QStringLiteral("unknownKey")), false);
        QCOMPARE(store.isModified(QStringLiteral("nonexistent"), QStringLiteral("barHeight")),
                 false);

        QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 34));
        QCOMPARE(store.isModified(QStringLiteral("bar"), QStringLiteral("barHeight")), true);
        QCOMPARE(store.modifiedKeys(QStringLiteral("bar")),
                 QStringList{QStringLiteral("barHeight")});
        QVariantMap summary = store.modifiedSummary();
        QCOMPARE(summary.size(), 1);
        QCOMPARE(summary.value(QStringLiteral("bar")).toStringList(),
                 QStringList{QStringLiteral("barHeight")});

        QVERIFY(store.set(QStringLiteral("dock"), QStringLiteral("iconSize"), 68));
        summary = store.modifiedSummary();
        QCOMPARE(summary.size(), 2);
        QCOMPARE(summary.value(QStringLiteral("dock")).toStringList(),
                 QStringList{QStringLiteral("iconSize")});

        // Setting a key back to its default clears its modified status.
        QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 28));
        QCOMPARE(store.isModified(QStringLiteral("bar"), QStringLiteral("barHeight")), false);
        QVERIFY(store.modifiedKeys(QStringLiteral("bar")).isEmpty());
        summary = store.modifiedSummary();
        QCOMPARE(summary.size(), 1);
        QVERIFY(!summary.contains(QStringLiteral("bar")));
        QVERIFY(summary.contains(QStringLiteral("dock")));

        // Resetting a section clears its modified status.
        QVERIFY(store.reset(QStringLiteral("dock")));
        QCOMPARE(store.isModified(QStringLiteral("dock"), QStringLiteral("iconSize")), false);
        QVERIFY(store.modifiedKeys(QStringLiteral("dock")).isEmpty());
        QVERIFY(store.modifiedSummary().isEmpty());
    }

    // Values matching the system base layer must NOT be reported as modified.
    QVERIFY(StoreFixture::writeJson(
        sysPath,
        QJsonObject{{QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 36}}},
                    {QStringLiteral("dock"), QJsonObject{{QStringLiteral("iconSize"), 64}}}}));
    QVERIFY(StoreFixture::writeJson(
        fixture.configPath(),
        QJsonObject{{QStringLiteral("_version"), 1},
                    {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 36}}},
                    {QStringLiteral("dock"), QJsonObject{{QStringLiteral("iconSize"), 72}}}}));

    {
        SettingsStore store;
        QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 36);
        QCOMPARE(store.isModified(QStringLiteral("bar"), QStringLiteral("barHeight")), false);
        QVERIFY(store.modifiedKeys(QStringLiteral("bar")).isEmpty());

        QCOMPARE(store.isModified(QStringLiteral("dock"), QStringLiteral("iconSize")), true);
        QCOMPARE(store.modifiedSummary().size(), 1);
        QCOMPARE(store.modifiedSummary().value(QStringLiteral("dock")).toStringList(),
                 QStringList{QStringLiteral("iconSize")});

        // Setting barHeight to the embedded default (28) differs from system base (36) -> modified.
        QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 28));
        QCOMPARE(store.isModified(QStringLiteral("bar"), QStringLiteral("barHeight")), true);
        QCOMPARE(store.modifiedKeys(QStringLiteral("bar")),
                 QStringList{QStringLiteral("barHeight")});

        // Resetting restores system base (36) and clears modified status.
        QVERIFY(store.reset(QStringLiteral("bar")));
        QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 36);
        QCOMPARE(store.isModified(QStringLiteral("bar"), QStringLiteral("barHeight")), false);
        QVERIFY(store.modifiedKeys(QStringLiteral("bar")).isEmpty());
    }
}

void TestStore::systemBaseRejectsSymlinkAndOversizedFiles()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    QTemporaryDir sysDir;
    QVERIFY(sysDir.isValid());

    const bool hadSysEnv = qEnvironmentVariableIsSet("LERP_SYSTEM_CONFIG");
    const QByteArray oldSysEnv = qgetenv("LERP_SYSTEM_CONFIG");
    auto restoreSysEnv = qScopeGuard([&]() {
        if (hadSysEnv)
            qputenv("LERP_SYSTEM_CONFIG", oldSysEnv);
        else
            qunsetenv("LERP_SYSTEM_CONFIG");
    });

    // Symlinked system base config must be rejected (O_NOFOLLOW) with a diagnostic.
    const QString realTarget = sysDir.filePath(QStringLiteral("real-system.json"));
    const QString symlinkPath = sysDir.filePath(QStringLiteral("symlink-system.json"));
    QVERIFY(StoreFixture::writeJson(
        realTarget,
        QJsonObject{{QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 40}}}}));
    QVERIFY(QFile::link(realTarget, symlinkPath));

    qputenv("LERP_SYSTEM_CONFIG", symlinkPath.toLocal8Bit());
    {
        SettingsStore store;
        QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 28);
        QCOMPARE(store.defaults(QStringLiteral("bar")).value(QStringLiteral("barHeight")).toInt(),
                 28);
        const QVariantList diags = diagnosticsWithCode(store, QStringLiteral("system.parse"));
        QCOMPARE(diags.size(), 1);
        QVERIFY(!diags.first().toMap().value(QStringLiteral("message")).toString().isEmpty());
    }

    // Oversized (>2 MiB) system base config must be rejected with a diagnostic and fall back.
    const QString hugePath = sysDir.filePath(QStringLiteral("huge-system.json"));
    QByteArray hugePayload = QByteArrayLiteral("{\"bar\":{\"barHeight\":40}}");
    hugePayload.append(QByteArray((2 * 1024 * 1024) + 64, ' '));
    QVERIFY(StoreFixture::writeBytes(hugePath, hugePayload));

    qputenv("LERP_SYSTEM_CONFIG", hugePath.toLocal8Bit());
    {
        SettingsStore store;
        QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 28);
        QCOMPARE(store.defaults(QStringLiteral("bar")).value(QStringLiteral("barHeight")).toInt(),
                 28);
        const QVariantList diags = diagnosticsWithCode(store, QStringLiteral("system.parse"));
        QCOMPARE(diags.size(), 1);
        QVERIFY(diags.first()
                    .toMap()
                    .value(QStringLiteral("message"))
                    .toString()
                    .contains(QStringLiteral("2 MiB")));
    }
}

void TestStore::reloadPicksUpUpdatedSystemBaseWhenNoUserFileExists()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    QTemporaryDir sysDir;
    QVERIFY(sysDir.isValid());
    const QString sysPath = sysDir.filePath(QStringLiteral("system-config.json"));

    const bool hadSysEnv = qEnvironmentVariableIsSet("LERP_SYSTEM_CONFIG");
    const QByteArray oldSysEnv = qgetenv("LERP_SYSTEM_CONFIG");
    auto restoreSysEnv = qScopeGuard([&]() {
        if (hadSysEnv)
            qputenv("LERP_SYSTEM_CONFIG", oldSysEnv);
        else
            qunsetenv("LERP_SYSTEM_CONFIG");
    });

    QVERIFY(StoreFixture::writeJson(
        sysPath,
        QJsonObject{{QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 36}}},
                    {QStringLiteral("dock"), QJsonObject{{QStringLiteral("iconSize"), 60}}}}));
    qputenv("LERP_SYSTEM_CONFIG", sysPath.toLocal8Bit());

    SettingsStore store;
    QCOMPARE(QFile::exists(fixture.configPath()), false);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 36);
    QCOMPARE(store.get(QStringLiteral("dock"), QStringLiteral("iconSize")).toInt(), 60);
    QCOMPARE(store.isModified(QStringLiteral("bar"), QStringLiteral("barHeight")), false);
    QCOMPARE(store.isModified(QStringLiteral("dock"), QStringLiteral("iconSize")), false);
    QVERIFY(store.modifiedSummary().isEmpty());

    // Update LERP_SYSTEM_CONFIG while no user config.json exists, then reload().
    QVERIFY(StoreFixture::writeJson(
        sysPath,
        QJsonObject{{QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 40}}},
                    {QStringLiteral("dock"), QJsonObject{{QStringLiteral("iconSize"), 68}}}}));

    QSignalSpy barSpy(&store, &SettingsStore::barChanged);
    QSignalSpy dockSpy(&store, &SettingsStore::dockChanged);
    QSignalSpy changedSpy(&store, &SettingsStore::changed);
    QVERIFY(store.reload());

    QCOMPARE(QFile::exists(fixture.configPath()), false);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 40);
    QCOMPARE(store.get(QStringLiteral("dock"), QStringLiteral("iconSize")).toInt(), 68);
    QCOMPARE(store.defaults(QStringLiteral("bar")).value(QStringLiteral("barHeight")).toInt(), 40);
    QCOMPARE(store.defaults(QStringLiteral("dock")).value(QStringLiteral("iconSize")).toInt(), 68);
    QCOMPARE(store.isModified(QStringLiteral("bar"), QStringLiteral("barHeight")), false);
    QCOMPARE(store.isModified(QStringLiteral("dock"), QStringLiteral("iconSize")), false);
    QVERIFY(store.modifiedSummary().isEmpty());
    QCOMPARE(barSpy.count(), 1);
    QCOMPARE(dockSpy.count(), 1);
    QCOMPARE(changedSpy.count(), 1);
}

void TestStore::adminPolicyLocksEnforceImmutabilityAndSystemBase()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    QTemporaryDir policyDir;
    QVERIFY(policyDir.isValid());
    const QString sysPath = policyDir.filePath(QStringLiteral("system-config.json"));
    const QString locksPath = policyDir.filePath(QStringLiteral("locks.json"));

    const bool hadSysEnv = qEnvironmentVariableIsSet("LERP_SYSTEM_CONFIG");
    const QByteArray oldSysEnv = qgetenv("LERP_SYSTEM_CONFIG");
    const bool hadLocksEnv = qEnvironmentVariableIsSet("LERP_LOCKS_FILE");
    const QByteArray oldLocksEnv = qgetenv("LERP_LOCKS_FILE");
    auto restoreEnv = qScopeGuard([&]() {
        if (hadSysEnv)
            qputenv("LERP_SYSTEM_CONFIG", oldSysEnv);
        else
            qunsetenv("LERP_SYSTEM_CONFIG");
        if (hadLocksEnv)
            qputenv("LERP_LOCKS_FILE", oldLocksEnv);
        else
            qunsetenv("LERP_LOCKS_FILE");
    });

    // System base sets bar.highContrast=true and power.idleLockMinutes=5.
    QVERIFY(StoreFixture::writeJson(
        sysPath,
        QJsonObject{{QStringLiteral("bar"), QJsonObject{{QStringLiteral("highContrast"), true}}},
                    {QStringLiteral("power"), QJsonObject{{QStringLiteral("idleLockMinutes"), 5}}}}));

    // Admin policy locks bar.highContrast and the entire power section.
    QVERIFY(StoreFixture::writeJson(
        locksPath,
        QJsonObject{{QStringLiteral("bar"),
                     QJsonArray{QStringLiteral("highContrast"), QStringLiteral("unknownKey")}},
                    {QStringLiteral("power"), QJsonArray{QStringLiteral("*")}},
                    {QStringLiteral("bogusSection"), QJsonArray{QStringLiteral("foo")}}}));

    // User config tries to override both locked keys and an unlocked key.
    QVERIFY(StoreFixture::writeJson(
        fixture.configPath(),
        QJsonObject{{QStringLiteral("_version"), 1},
                    {QStringLiteral("bar"),
                     QJsonObject{{QStringLiteral("highContrast"), false},
                                 {QStringLiteral("barHeight"), 38}}},
                    {QStringLiteral("power"),
                     QJsonObject{{QStringLiteral("idleLockMinutes"), 60},
                                 {QStringLiteral("keepAwake"), true}}}}));

    qputenv("LERP_SYSTEM_CONFIG", sysPath.toLocal8Bit());
    qputenv("LERP_LOCKS_FILE", locksPath.toLocal8Bit());

    SettingsStore store;
    QCOMPARE(store.ready(), true);

    // isLocked() reflects specific key and wildcard section locks.
    QCOMPARE(store.isLocked(QStringLiteral("bar"), QStringLiteral("highContrast")), true);
    QCOMPARE(store.isLocked(QStringLiteral("bar"), QStringLiteral("barHeight")), false);
    QCOMPARE(store.isLocked(QStringLiteral("bar"), QStringLiteral("unknownKey")), false);
    QCOMPARE(store.isLocked(QStringLiteral("power"), QStringLiteral("idleLockMinutes")), true);
    QCOMPARE(store.isLocked(QStringLiteral("power"), QStringLiteral("keepAwake")), true);
    QCOMPARE(store.isLocked(QStringLiteral("bogusSection"), QStringLiteral("foo")), false);

    // lockedKeys() lists only valid locked schema keys.
    const QVariantMap locked = store.lockedKeys();
    QVERIFY(!locked.contains(QStringLiteral("bogusSection")));
    QCOMPARE(locked.value(QStringLiteral("bar")).toStringList(),
             QStringList{QStringLiteral("highContrast")});
    const QStringList powerLocked = locked.value(QStringLiteral("power")).toStringList();
    QVERIFY(powerLocked.contains(QStringLiteral("idleLockMinutes")));
    QVERIFY(powerLocked.contains(QStringLiteral("keepAwake")));
    QCOMPARE(powerLocked.size(), Defaults::instance().section(QStringLiteral("power")).size());

    // User overrides for locked keys are ignored in favor of system base / defaults.
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("highContrast")).toBool(), true);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 38);
    QCOMPARE(store.get(QStringLiteral("power"), QStringLiteral("idleLockMinutes")).toInt(), 5);
    QCOMPARE(store.get(QStringLiteral("power"), QStringLiteral("keepAwake")).toBool(), false);

    // Locked keys are never reported as modified.
    QCOMPARE(store.isModified(QStringLiteral("bar"), QStringLiteral("highContrast")), false);
    QCOMPARE(store.isModified(QStringLiteral("power"), QStringLiteral("idleLockMinutes")), false);
    QCOMPARE(store.isModified(QStringLiteral("power"), QStringLiteral("keepAwake")), false);
    QCOMPARE(store.isModified(QStringLiteral("bar"), QStringLiteral("barHeight")), true);

    // set() rejects locked keys without mutating them.
    const int genBefore = store.generation();
    QCOMPARE(store.set(QStringLiteral("bar"), QStringLiteral("highContrast"), false), false);
    QCOMPARE(store.set(QStringLiteral("power"), QStringLiteral("idleLockMinutes"), 30), false);
    QCOMPARE(store.set(QStringLiteral("power"), QStringLiteral("keepAwake"), true), false);
    QCOMPARE(store.generation(), genBefore);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("highContrast")).toBool(), true);
    QCOMPARE(store.get(QStringLiteral("power"), QStringLiteral("idleLockMinutes")).toInt(), 5);
    QCOMPARE(store.get(QStringLiteral("power"), QStringLiteral("keepAwake")).toBool(), false);

    // patch() skips locked keys while applying unlocked ones, and rejects fully locked sections.
    QCOMPARE(store.patch(QStringLiteral("power"),
                         QVariantMap{{QStringLiteral("idleLockMinutes"), 45}}),
             false);
    QCOMPARE(store.patch(QStringLiteral("bar"),
                         QVariantMap{{QStringLiteral("highContrast"), false},
                                     {QStringLiteral("barHeight"), 34}}),
             true);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("highContrast")).toBool(), true);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 34);

    // Per-monitor overlay writes also reject locked keys.
    QCOMPARE(store.setForScreen(QStringLiteral("bar"), QStringLiteral("DP-1"),
                                QStringLiteral("highContrast"), false),
             false);

    // reset() on partially locked section resets unlocked keys while preserving locked state.
    QVERIFY(store.reset(QStringLiteral("bar")));
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(), 28);
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("highContrast")).toBool(), true);
    QCOMPARE(store.isLocked(QStringLiteral("bar"), QStringLiteral("highContrast")), true);

    // reset() on wildcard-locked section is rejected and preserves locked values & lock state.
    QCOMPARE(store.reset(QStringLiteral("power")), false);
    QCOMPARE(store.get(QStringLiteral("power"), QStringLiteral("idleLockMinutes")).toInt(), 5);
    QCOMPARE(store.isLocked(QStringLiteral("power"), QStringLiteral("idleLockMinutes")), true);

    // Updating locks.json and reloading emits lockedChanged() and updates enforcement.
    QSignalSpy lockedSpy(&store, &SettingsStore::lockedChanged);
    QVERIFY(StoreFixture::writeJson(locksPath, QJsonObject{}));
    QVERIFY(store.reload());
    QCOMPARE(lockedSpy.count(), 1);
    QVERIFY(store.lockedKeys().isEmpty());
    QCOMPARE(store.isLocked(QStringLiteral("bar"), QStringLiteral("highContrast")), false);
    QCOMPARE(store.isLocked(QStringLiteral("power"), QStringLiteral("idleLockMinutes")), false);
}

void TestStore::adminPolicyLocksIgnoreMissingInvalidSymlinkAndOversizedFiles()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    QTemporaryDir locksDir;
    QVERIFY(locksDir.isValid());

    const bool hadLocksEnv = qEnvironmentVariableIsSet("LERP_LOCKS_FILE");
    const QByteArray oldLocksEnv = qgetenv("LERP_LOCKS_FILE");
    auto restoreEnv = qScopeGuard([&]() {
        if (hadLocksEnv)
            qputenv("LERP_LOCKS_FILE", oldLocksEnv);
        else
            qunsetenv("LERP_LOCKS_FILE");
    });

    // Missing locks file is ignored silently.
    const QString missingPath = locksDir.filePath(QStringLiteral("missing-locks.json"));
    qputenv("LERP_LOCKS_FILE", missingPath.toLocal8Bit());
    {
        SettingsStore store;
        QCOMPARE(store.ready(), true);
        QVERIFY(store.lockedKeys().isEmpty());
        QVERIFY(diagnosticsWithCode(store, QStringLiteral("locks.parse")).isEmpty());
    }

    // Malformed locks JSON does not fail startup.
    const QString badPath = locksDir.filePath(QStringLiteral("bad-locks.json"));
    QVERIFY(StoreFixture::writeBytes(badPath, QByteArrayLiteral("{broken")));
    qputenv("LERP_LOCKS_FILE", badPath.toLocal8Bit());
    {
        SettingsStore store;
        QCOMPARE(store.ready(), true);
        QVERIFY(store.lockedKeys().isEmpty());
        QCOMPARE(diagnosticsWithCode(store, QStringLiteral("locks.parse")).size(), 1);
    }

    // Symlinked locks file is rejected safely (O_NOFOLLOW).
    const QString realTarget = locksDir.filePath(QStringLiteral("real-locks.json"));
    const QString symlinkPath = locksDir.filePath(QStringLiteral("symlink-locks.json"));
    QVERIFY(StoreFixture::writeJson(
        realTarget,
        QJsonObject{{QStringLiteral("bar"), QJsonArray{QStringLiteral("highContrast")}}}));
    QVERIFY(QFile::link(realTarget, symlinkPath));
    qputenv("LERP_LOCKS_FILE", symlinkPath.toLocal8Bit());
    {
        SettingsStore store;
        QCOMPARE(store.ready(), true);
        QVERIFY(store.lockedKeys().isEmpty());
        QCOMPARE(store.isLocked(QStringLiteral("bar"), QStringLiteral("highContrast")), false);
        QCOMPARE(diagnosticsWithCode(store, QStringLiteral("locks.parse")).size(), 1);
    }

    // Oversized (>2 MiB) locks file is rejected safely.
    const QString hugePath = locksDir.filePath(QStringLiteral("huge-locks.json"));
    QByteArray hugePayload = QByteArrayLiteral("{\"bar\":[\"highContrast\"]}");
    hugePayload.append(QByteArray((2 * 1024 * 1024) + 64, ' '));
    QVERIFY(StoreFixture::writeBytes(hugePath, hugePayload));
    qputenv("LERP_LOCKS_FILE", hugePath.toLocal8Bit());
    {
        SettingsStore store;
        QCOMPARE(store.ready(), true);
        QVERIFY(store.lockedKeys().isEmpty());
        QCOMPARE(diagnosticsWithCode(store, QStringLiteral("locks.parse")).size(), 1);
    }
}

void TestStore::generatedSchemaKeysMatchRuntimeSchema()
{
    QVERIFY(LerpSchema::kSectionCount > 0);
    QVERIFY(LerpSchema::kKeyCount > 0);
    QCOMPARE(LerpSchema::kSectionCount, Defaults::instance().sections().size());
    QCOMPARE(LerpSchema::Bar::Section, QLatin1StringView("bar"));
    QCOMPARE(LerpSchema::Bar::HighContrast, QLatin1StringView("highContrast"));
    QCOMPARE(LerpSchema::Power::Section, QLatin1StringView("power"));
    QCOMPARE(LerpSchema::Power::IdleLockMinutes, QLatin1StringView("idleLockMinutes"));
    QCOMPARE(LerpSchema::Tokens::SpaceXs, QLatin1StringView("space.xs"));
    QCOMPARE(LerpSchema::Notifications::NotifDnd, QLatin1StringView("notifDnd"));
}

QTEST_GUILESS_MAIN(TestStore)

#include "tst_store.moc"
