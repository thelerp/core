#include <QtTest>

#include "Defaults.h"
#include "Schema.h"
#include "SettingsStore.h"

#include "TestSupport.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>

using namespace SettingsCore;

namespace {

QJsonObject loadJsonFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QJsonParseError error;
    const QJsonDocument document =
        QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError)
        return {};
    return document.object();
}

void compareMaps(const QVariantMap &values,
                 const QJsonObject &json, const QString &prefix)
{
    QCOMPARE(values.keys().size(), json.keys().size());
    for (auto it = json.begin(); it != json.end(); ++it) {
        const QString path = prefix.isEmpty() ? it.key()
                                              : prefix + QLatin1Char('.') + it.key();
        QVERIFY2(values.contains(it.key()), qPrintable(QStringLiteral("missing ") + path));
        const QVariant value = values.value(it.key());
        QCOMPARE(variantTypeName(value), jsonTypeName(it.value()));
        if (it.value().isObject()) {
            compareMaps(value.toMap(), it.value().toObject(), path);
        } else if (it.value().isArray()) {
            QCOMPARE(value.toList().size(), it.value().toArray().size());
        } else {
            QCOMPARE(QJsonValue::fromVariant(value), it.value());
        }
    }
}

} // namespace

class TestDefaults : public QObject
{
    Q_OBJECT

private slots:
    void schemaVersionMatchesArtifact();
    void sectionsMatchArtifact();
    void everyKeyAndTypeMatchesArtifact();
    void canonicalValuesAreStable();
    void accessorMatchesArtifact();
    void schemaKnowsEveryDefaultKey();
};

void TestDefaults::schemaVersionMatchesArtifact()
{
    const QJsonObject root =
        loadJsonFile(QStringLiteral(SETTINGSCORE_SCHEMA_DIR "/defaults.json"));
    QVERIFY(!root.isEmpty());
    QCOMPARE(root.value(QStringLiteral("schemaVersion")).toInt(), 1);
    const QJsonObject schemaRoot =
        loadJsonFile(QStringLiteral(SETTINGSCORE_SCHEMA_DIR "/schema.json"));
    QCOMPARE(schemaRoot.value(QStringLiteral("schemaVersion")).toInt(), 1);
    QCOMPARE(Defaults::instance().schemaVersion(), 1);
    QCOMPARE(Defaults::instance().schemaVersion(),
             root.value(QStringLiteral("schemaVersion")).toInt());
}

void TestDefaults::sectionsMatchArtifact()
{
    const QJsonObject root =
        loadJsonFile(QStringLiteral(SETTINGSCORE_SCHEMA_DIR "/defaults.json"));
    const QJsonObject defaults =
        root.value(QStringLiteral("defaults")).toObject();
    QCOMPARE(Defaults::instance().sections(), defaults.keys());
    QCOMPARE(Defaults::instance().sections().size(), 13);
    QVERIFY(Defaults::instance().contains(QStringLiteral("glass")));
    QVERIFY(Defaults::instance().contains(QStringLiteral("titlebars")));
    QVERIFY(Defaults::instance().contains(QStringLiteral("input")));
    QVERIFY(Defaults::instance().contains(QStringLiteral("power")));
    QVERIFY(Defaults::instance().contains(QStringLiteral("notifications")));
    QVERIFY(Defaults::instance().contains(QStringLiteral("spotlight")));
    QVERIFY(Defaults::instance().contains(QStringLiteral("system")));
    QVERIFY(!Defaults::instance().contains(QStringLiteral("migrations")));
}

void TestDefaults::everyKeyAndTypeMatchesArtifact()
{
    const QJsonObject root =
        loadJsonFile(QStringLiteral(SETTINGSCORE_SCHEMA_DIR "/defaults.json"));
    const QJsonObject defaults =
        root.value(QStringLiteral("defaults")).toObject();

    for (auto sectionIt = defaults.begin(); sectionIt != defaults.end();
         ++sectionIt) {
        const QVariantMap values =
            Defaults::instance().section(sectionIt.key());
        QVERIFY2(!values.isEmpty(),
                 qPrintable(QStringLiteral("empty section ")
                            + sectionIt.key()));
        compareMaps(values, sectionIt.value().toObject(),
                    sectionIt.key());
    }
}

void TestDefaults::canonicalValuesAreStable()
{
    const QVariantMap glass = Defaults::instance().section(QStringLiteral("glass"));
    QCOMPARE(glass.value(QStringLiteral("enabled")).toBool(), true);
    QCOMPARE(glass.value(QStringLiteral("style")).toString(),
             QStringLiteral("liquid"));
    QCOMPARE(glass.value(QStringLiteral("blurEnabled")).toBool(), true);
    QCOMPARE(glass.value(QStringLiteral("opacity")).toDouble(), 0.42);

    const QVariantMap bar = Defaults::instance().section(QStringLiteral("bar"));
    QCOMPARE(bar.value(QStringLiteral("barHeight")).toInt(), 28);
    QCOMPARE(bar.value(QStringLiteral("profile")).toString(),
             QStringLiteral("full"));
    QVERIFY(!bar.contains(QStringLiteral("appUsage")));
    QVERIFY(!bar.contains(QStringLiteral("notifDnd")));
    QVERIFY(!bar.contains(QStringLiteral("idleLockMinutes")));
    QVERIFY(!bar.contains(QStringLiteral("kbRepeatRate")));
    QVERIFY(!bar.contains(QStringLiteral("spotlightApps")));
    QVERIFY(!bar.contains(QStringLiteral("gamingMode")));

    const QVariantMap input = Defaults::instance().section(QStringLiteral("input"));
    QCOMPARE(input.value(QStringLiteral("kbRepeatRate")).toInt(), 35);
    QCOMPARE(input.value(QStringLiteral("tpNatural")).toBool(), true);

    const QVariantMap power = Defaults::instance().section(QStringLiteral("power"));
    QCOMPARE(power.value(QStringLiteral("idleLockMinutes")).toInt(), 10);
    QCOMPARE(power.value(QStringLiteral("idleBlankMinutes")).toInt(), 20);
    QCOMPARE(power.value(QStringLiteral("idleSuspendMinutes")).toInt(), 0);
    QCOMPARE(power.value(QStringLiteral("keepAwake")).toBool(), false);

    const QVariantMap notifications =
        Defaults::instance().section(QStringLiteral("notifications"));
    QCOMPARE(notifications.value(QStringLiteral("notificationsEnabled")).toBool(), true);
    QCOMPARE(notifications.value(QStringLiteral("notifDnd")).toBool(), false);

    const QVariantMap spotlight =
        Defaults::instance().section(QStringLiteral("spotlight"));
    QCOMPARE(spotlight.value(QStringLiteral("spotlightEnabled")).toBool(), true);
    QCOMPARE(spotlight.value(QStringLiteral("clipHistory")).toBool(), true);

    const QVariantMap system = Defaults::instance().section(QStringLiteral("system"));
    QCOMPARE(system.value(QStringLiteral("centerNewWindows")).toBool(), true);
    QCOMPARE(system.value(QStringLiteral("nightTemp")).toInt(), 4000);
    QCOMPARE(system.value(QStringLiteral("uiSounds")).toBool(), true);

    const QVariantMap dock = Defaults::instance().section(QStringLiteral("dock"));
    QCOMPARE(dock.value(QStringLiteral("iconSize")).toInt(), 52);
    QCOMPARE(dock.value(QStringLiteral("hideMode")).toString(),
             QStringLiteral("smart"));

    const QVariantMap widgets =
        Defaults::instance().section(QStringLiteral("widgets"));
    QCOMPARE(widgets.value(QStringLiteral("tempUnit")).toString(),
             QStringLiteral("C"));
    QCOMPARE(widgets.value(QStringLiteral("widgetScale")).toDouble(), 1.0);

    const QVariantMap plugins =
        Defaults::instance().section(QStringLiteral("plugins"));
    QCOMPARE(plugins.value(QStringLiteral("theme")).toString(), QString());

    const QVariantMap titlebars =
        Defaults::instance().section(QStringLiteral("titlebars"));
    QVERIFY(titlebars.value(QStringLiteral("hidden")).toList().isEmpty());
    QVERIFY(titlebars.value(QStringLiteral("forced")).toList().isEmpty());

    const QVariantMap tokens = Defaults::instance().section(QStringLiteral("tokens"));
    QCOMPARE(tokens.value(QStringLiteral("space")).toMap()
                 .value(QStringLiteral("xs"))
                 .toInt(),
             4);
}

void TestDefaults::accessorMatchesArtifact()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsStore store;
    for (const QString &section : Defaults::instance().sections()) {
        const QVariantMap expected = Defaults::instance().section(section);
        QCOMPARE(store.defaults(section), expected);
    }
    QVERIFY(store.defaults(QStringLiteral("nope")).isEmpty());
    QCOMPARE(store.schemaVersion(), 1);
}

void TestDefaults::schemaKnowsEveryDefaultKey()
{
    for (const QString &section : Defaults::instance().sections()) {
        const QVariantMap defaults = Defaults::instance().section(section);
        for (auto it = defaults.begin(); it != defaults.end(); ++it) {
            QVERIFY2(Schema::instance().knows(section, it.key()),
                     qPrintable(QStringLiteral("schema.json misses ")
                                + section + QLatin1Char('.') + it.key()));
        }
    }
}

QTEST_GUILESS_MAIN(TestDefaults)

#include "tst_defaults.moc"
