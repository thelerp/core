#include <QtTest>

#include "Defaults.h"
#include "SettingsStore.h"

#include "TestSupport.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>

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
    void readOnlyLoadMigratesWithoutWriting();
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
    const QJsonObject initial = {{QStringLiteral("_version"), 4},
        {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 28},
                                            {QStringLiteral("showSeconds"), false}}}};
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), initial));
    SettingsStore store;
    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 32));
    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("futureKey"), QStringLiteral("local")));
    const QJsonObject external = {{QStringLiteral("_version"), 4},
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
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 4},
        {QStringLiteral("bar"), QJsonObject{{QStringLiteral("barHeight"), 35}}}}));
    SettingsStore store;
    QVERIFY(store.reset(QStringLiteral("bar")));
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 4},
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
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 4}}));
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

    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 4},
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
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 4},
        {QStringLiteral("bar"), QJsonObject{{QStringLiteral("showSeconds"), false}}}}));
    SettingsStore store;
    QVERIFY(store.set(QStringLiteral("bar"), QStringLiteral("barHeight"), 32));
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 4},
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
    QVERIFY(StoreFixture::writeJson(fixture.configPath(), {{QStringLiteral("_version"), 4},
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
        {QStringLiteral("_version"), 4},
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
        {QStringLiteral("_version"), 4},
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
    QCOMPARE(saved.value(QStringLiteral("_version")).toInt(), 4);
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
        {QStringLiteral("_version"), 4},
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
        QJsonObject{{QStringLiteral("_version"), 4},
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
        {QStringLiteral("_version"), 4},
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
        QJsonObject{{QStringLiteral("_version"), 4},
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
            {QStringLiteral("_version"), 4},
            {QStringLiteral("glass"),
             QJsonObject{{QStringLiteral("opacity"), 0.5}}},
            {QStringLiteral("bar"),
             QJsonObject{{QStringLiteral("barHeight"), 35}}},
        }));

    SettingsStore store;
    QCOMPARE(store.get(QStringLiteral("bar"), QStringLiteral("barHeight")).toInt(),
             35);

    // migrateDocument materialises an omitted bar as {}, so applyObject parses
    // the defaults instead of keeping the live section.
    QVERIFY(StoreFixture::writeJson(
        fixture.configPath(),
        QJsonObject{
            {QStringLiteral("_version"), 4},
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

void TestStore::readOnlyLoadMigratesWithoutWriting()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    const QJsonObject raw = {
        {QStringLiteral("_version"), 3},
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

QTEST_GUILESS_MAIN(TestStore)

#include "tst_store.moc"
