#include "PluginScanner.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

// LerpPlugins.PluginScanner: the discovery contract the shell's plugin host was
// built on, checked against the Python helper it replaced.
class TestPluginScanner : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void scanFindsManifestsAndReportsBrokenOnes();
    void skipsHiddenNodeModulesAndFoldersWithoutManifest();
    void builtinRootComesAfterUserRoot();
    void symlinkedPluginFolderIsDiscovered();
    void missingRootsAreQuiet();
    void asyncScanEmitsEntriesThenFinished();
    void topLevelArrayAndScalarManifests();
    void symlinkedManifestAndRootAreFollowed();
    void emptyRootDoesNotScanWorkingDirectory();
    void duplicateRootsProduceSeparateRows();
    void newerScanSupersedesOlder();
    void destroyingScannerDuringScanIsSafe();
    void deletingScannerFromFirstEntryStopsDelivery();
    void watcherDetectsPluginsAndIgnoresConfigJson();

private:
    QString makePlugin(const QString &root, const QString &name, const QByteArray &manifest);
    QTemporaryDir m_home;
};

void TestPluginScanner::init()
{
    QVERIFY(m_home.isValid());
    QDir(m_home.path()).removeRecursively();
    QVERIFY(QDir().mkpath(m_home.path()));
}

QString TestPluginScanner::makePlugin(const QString &root, const QString &name,
                                      const QByteArray &manifest)
{
    const QString dir = root + QLatin1Char('/') + name;
    QDir().mkpath(dir);
    if (!manifest.isNull()) {
        QFile f(dir + QStringLiteral("/manifest.json"));
        if (!f.open(QIODevice::WriteOnly))
            return {};
        f.write(manifest);
    }
    return dir;
}

void TestPluginScanner::scanFindsManifestsAndReportsBrokenOnes()
{
    const QString user = m_home.filePath(QStringLiteral("user"));
    const QString builtin = m_home.filePath(QStringLiteral("builtin"));
    QVERIFY(QDir().mkpath(user));
    QVERIFY(QDir().mkpath(builtin));
    const QString good = makePlugin(user, QStringLiteral("org.example.good"),
                                    R"({"id":"org.example.good","kinds":["command"]})");
    const QString bad = makePlugin(user, QStringLiteral("org.example.bad"), "{ broken");
    const QString clock = makePlugin(builtin, QStringLiteral("lerp.clock"),
                                     R"({"id":"lerp.clock","kinds":["bar-widget"]})");
    QVERIFY(!good.isEmpty() && !bad.isEmpty() && !clock.isEmpty());

    const QVariantList rows = PluginScanner::scanRoots(user, builtin);
    QCOMPARE(rows.size(), 3);

    // Sorted per root, exactly like sorted(os.listdir()).
    QCOMPARE(rows.at(0).toMap().value(QStringLiteral("dir")).toString(), bad);
    QVERIFY(!rows.at(0).toMap().value(QStringLiteral("error")).toString().isEmpty());
    QVERIFY(!rows.at(0).toMap().contains(QStringLiteral("manifest")));

    QCOMPARE(rows.at(1).toMap().value(QStringLiteral("dir")).toString(), good);
    QCOMPARE(rows.at(1).toMap().value(QStringLiteral("builtin")).toBool(), false);
    const QVariantMap manifest = rows.at(1).toMap().value(QStringLiteral("manifest")).toMap();
    QCOMPARE(manifest.value(QStringLiteral("id")).toString(), QStringLiteral("org.example.good"));

    QCOMPARE(rows.at(2).toMap().value(QStringLiteral("dir")).toString(), clock);
    QCOMPARE(rows.at(2).toMap().value(QStringLiteral("builtin")).toBool(), true);
    QCOMPARE(rows.at(2).toMap().value(QStringLiteral("manifest")).toMap()
                 .value(QStringLiteral("id")).toString(),
             QStringLiteral("lerp.clock"));
}

void TestPluginScanner::skipsHiddenNodeModulesAndFoldersWithoutManifest()
{
    const QString user = m_home.filePath(QStringLiteral("user"));
    QVERIFY(QDir().mkpath(user));
    QVERIFY(QDir().mkpath(user + QStringLiteral("/.hidden")));
    QVERIFY(QDir().mkpath(user + QStringLiteral("/node_modules")));
    QVERIFY(QDir().mkpath(user + QStringLiteral("/builtin")));
    QVERIFY(QDir().mkpath(user + QStringLiteral("/not-a-plugin")));
    makePlugin(user, QStringLiteral(".hidden/child"), "{}");
    makePlugin(user, QStringLiteral("node_modules/x"), "{}");
    makePlugin(user, QStringLiteral("builtin/x"), "{}");
    makePlugin(user, QStringLiteral("real"), "{}");

    const QVariantList rows = PluginScanner::scanRoot(user, false);
    QCOMPARE(rows.size(), 1);
    QCOMPARE(QFileInfo(rows.first().toMap().value(QStringLiteral("dir")).toString()).fileName(),
             QStringLiteral("real"));
}

void TestPluginScanner::builtinRootComesAfterUserRoot()
{
    const QString user = m_home.filePath(QStringLiteral("user"));
    const QString builtin = m_home.filePath(QStringLiteral("builtin"));
    QVERIFY(QDir().mkpath(user));
    QVERIFY(QDir().mkpath(builtin));
    makePlugin(user, QStringLiteral("z.user"), "{}");
    makePlugin(user, QStringLiteral("a.user"), "{}");
    makePlugin(builtin, QStringLiteral("a.builtin"), "{}");

    const QVariantList rows = PluginScanner::scanRoots(user, builtin);
    QCOMPARE(rows.size(), 3);
    QCOMPARE(QFileInfo(rows.at(0).toMap().value(QStringLiteral("dir")).toString()).fileName(),
             QStringLiteral("a.user"));
    QCOMPARE(QFileInfo(rows.at(1).toMap().value(QStringLiteral("dir")).toString()).fileName(),
             QStringLiteral("z.user"));
    QCOMPARE(QFileInfo(rows.at(2).toMap().value(QStringLiteral("dir")).toString()).fileName(),
             QStringLiteral("a.builtin"));
}

void TestPluginScanner::symlinkedPluginFolderIsDiscovered()
{
    const QString user = m_home.filePath(QStringLiteral("user"));
    const QString checkout = m_home.filePath(QStringLiteral("checkout"));
    QVERIFY(QDir().mkpath(user));
    QVERIFY(QDir().mkpath(checkout));
    QFile manifest(checkout + QStringLiteral("/manifest.json"));
    QVERIFY(manifest.open(QIODevice::WriteOnly));
    manifest.write(R"({"id":"org.example.dev"})");
    manifest.close();
    QVERIFY(QFile::link(checkout, user + QStringLiteral("/org.example.dev")));

    const QVariantList rows = PluginScanner::scanRoot(user, false);
    QCOMPARE(rows.size(), 1);
    QCOMPARE(rows.first().toMap().value(QStringLiteral("manifest")).toMap()
                 .value(QStringLiteral("id")).toString(),
             QStringLiteral("org.example.dev"));
}

void TestPluginScanner::missingRootsAreQuiet()
{
    QVERIFY(PluginScanner::scanRoots(m_home.filePath(QStringLiteral("gone")),
                                     m_home.filePath(QStringLiteral("also-gone"))).isEmpty());
}

void TestPluginScanner::asyncScanEmitsEntriesThenFinished()
{
    const QString user = m_home.filePath(QStringLiteral("user"));
    const QString builtin = m_home.filePath(QStringLiteral("builtin"));
    QVERIFY(QDir().mkpath(user));
    QVERIFY(QDir().mkpath(builtin));
    makePlugin(user, QStringLiteral("one"), R"({"id":"one"})");
    makePlugin(user, QStringLiteral("two"), R"({"id":"two"})");
    makePlugin(builtin, QStringLiteral("three"), R"({"id":"three","kinds":["bar-widget"]})");

    PluginScanner scanner;
    QSignalSpy entry(&scanner, &PluginScanner::entry);
    QSignalSpy finished(&scanner, &PluginScanner::finished);
    scanner.scan(user, builtin);
    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 10000);
    QCOMPARE(entry.count(), 3);
    const QJsonObject first =
        QJsonDocument::fromJson(entry.at(0).at(0).toString().toUtf8()).object();
    const QJsonObject last =
        QJsonDocument::fromJson(entry.at(2).at(0).toString().toUtf8()).object();
    QCOMPARE(first.value(QStringLiteral("builtin")).toBool(), false);
    QCOMPARE(last.value(QStringLiteral("builtin")).toBool(), true);
    // The manifest's nested arrays must survive as JSON arrays for the validator.
    QVERIFY(last.value(QStringLiteral("manifest")).toObject()
                .value(QStringLiteral("kinds")).isArray());
}

void TestPluginScanner::topLevelArrayAndScalarManifests()
{
    const QString user = m_home.filePath(QStringLiteral("user"));
    QVERIFY(QDir().mkpath(user));
    makePlugin(user, QStringLiteral("array"),
               R"([{"id":"array.plugin"},["nested",2,true]])");
    makePlugin(user, QStringLiteral("boolean"), "true");
    makePlugin(user, QStringLiteral("number"), "42");
    makePlugin(user, QStringLiteral("string"), R"("just-a-string")");

    const QVariantList rows = PluginScanner::scanRoot(user, false);
    QCOMPARE(rows.size(), 4);

    // A top-level array is a successful manifest and keeps its shape.
    const QVariantMap arrayRow = rows.at(0).toMap();
    QCOMPARE(arrayRow.value(QStringLiteral("dir")).toString(),
             user + QStringLiteral("/array"));
    QVERIFY(!arrayRow.contains(QStringLiteral("error")));
    const QVariant manifest = arrayRow.value(QStringLiteral("manifest"));
    QVERIFY(manifest.metaType().id() == QMetaType::QVariantList);
    const QVariantList items = manifest.toList();
    QCOMPARE(items.size(), 2);
    QCOMPARE(items.at(0).toMap().value(QStringLiteral("id")).toString(),
             QStringLiteral("array.plugin"));
    QCOMPARE(items.at(1).toList().size(), 3);

    // Qt's JSON parser has no top-level scalar document: those are errors.
    for (int i = 1; i < rows.size(); ++i) {
        const QVariantMap row = rows.at(i).toMap();
        QVERIFY(!row.value(QStringLiteral("error")).toString().isEmpty());
        QVERIFY(!row.contains(QStringLiteral("manifest")));
    }

    // The signal payload must keep the top-level array a JSON array.
    PluginScanner scanner;
    QSignalSpy entry(&scanner, &PluginScanner::entry);
    QSignalSpy finished(&scanner, &PluginScanner::finished);
    scanner.scan(user, QString());
    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 10000);
    QCOMPARE(entry.count(), 4);
    const QJsonObject arrayPayload =
        QJsonDocument::fromJson(entry.at(0).at(0).toString().toUtf8()).object();
    QCOMPARE(arrayPayload.value(QStringLiteral("dir")).toString(),
             user + QStringLiteral("/array"));
    QVERIFY(arrayPayload.value(QStringLiteral("manifest")).isArray());
    QVERIFY(!arrayPayload.contains(QStringLiteral("error")));
    const QJsonObject scalarPayload =
        QJsonDocument::fromJson(entry.at(3).at(0).toString().toUtf8()).object();
    QVERIFY(!scalarPayload.value(QStringLiteral("error")).toString().isEmpty());
    QVERIFY(!scalarPayload.contains(QStringLiteral("manifest")));
}

void TestPluginScanner::symlinkedManifestAndRootAreFollowed()
{
    const QString realRoot = m_home.filePath(QStringLiteral("real-root"));
    const QString manifests = m_home.filePath(QStringLiteral("manifests"));
    QVERIFY(QDir().mkpath(realRoot + QStringLiteral("/followed-manifest")));
    QVERIFY(QDir().mkpath(manifests));

    QFile source(manifests + QStringLiteral("/plugin.json"));
    QVERIFY(source.open(QIODevice::WriteOnly));
    source.write(R"({"id":"org.example.linked","kinds":["panel"]})");
    source.close();
    QVERIFY(QFile::link(source.fileName(),
                        realRoot + QStringLiteral("/followed-manifest/manifest.json")));

    // A broken manifest symlink is a silent skip, not an error row.
    QVERIFY(QDir().mkpath(realRoot + QStringLiteral("/broken-manifest")));
    QVERIFY(QFile::link(m_home.filePath(QStringLiteral("absent.json")),
                        realRoot + QStringLiteral("/broken-manifest/manifest.json")));

    const QString linkedRoot = m_home.filePath(QStringLiteral("linked-root"));
    QVERIFY(QFile::link(realRoot, linkedRoot));

    const QVariantList rows = PluginScanner::scanRoot(linkedRoot, true);
    QCOMPARE(rows.size(), 1);
    QCOMPARE(rows.first().toMap().value(QStringLiteral("dir")).toString(),
             linkedRoot + QStringLiteral("/followed-manifest"));
    QCOMPARE(rows.first().toMap().value(QStringLiteral("builtin")).toBool(), true);
    QCOMPARE(rows.first().toMap().value(QStringLiteral("manifest")).toMap()
                 .value(QStringLiteral("id")).toString(),
             QStringLiteral("org.example.linked"));
}

void TestPluginScanner::emptyRootDoesNotScanWorkingDirectory()
{
    QTemporaryDir workingDirectory;
    QVERIFY(workingDirectory.isValid());
    QVERIFY(QDir().mkpath(workingDirectory.path() + QStringLiteral("/leak")));
    QFile leak(workingDirectory.path() + QStringLiteral("/leak/manifest.json"));
    QVERIFY(leak.open(QIODevice::WriteOnly));
    leak.write("{}");
    leak.close();

    const QString previous = QDir::currentPath();
    QVERIFY(QDir::setCurrent(workingDirectory.path()));

    const QVariantList single = PluginScanner::scanRoot(QString(), false);
    const QVariantList both = PluginScanner::scanRoots(QString(), QString());

    PluginScanner scanner;
    QSignalSpy entry(&scanner, &PluginScanner::entry);
    QSignalSpy finished(&scanner, &PluginScanner::finished);
    scanner.scan(QString(), QString());
    const bool gotFinished =
        QTest::qWaitFor([&finished] { return finished.count() == 1; }, 10000);
    const int entryCount = entry.count();

    QVERIFY(QDir::setCurrent(previous));

    QVERIFY(single.isEmpty());
    QVERIFY(both.isEmpty());
    QVERIFY(gotFinished);
    QCOMPARE(entryCount, 0);
}

void TestPluginScanner::duplicateRootsProduceSeparateRows()
{
    const QString root = m_home.filePath(QStringLiteral("root"));
    QVERIFY(QDir().mkpath(root));
    makePlugin(root, QStringLiteral("same"), R"({"id":"same.id"})");

    const QVariantList rows = PluginScanner::scanRoots(root, root);
    QCOMPARE(rows.size(), 2);
    QCOMPARE(rows.at(0).toMap().value(QStringLiteral("dir")).toString(),
             root + QStringLiteral("/same"));
    QCOMPARE(rows.at(1).toMap().value(QStringLiteral("dir")).toString(),
             root + QStringLiteral("/same"));
    QCOMPARE(rows.at(0).toMap().value(QStringLiteral("builtin")).toBool(), false);
    QCOMPARE(rows.at(1).toMap().value(QStringLiteral("builtin")).toBool(), true);
}

void TestPluginScanner::newerScanSupersedesOlder()
{
    const QString oldRoot = m_home.filePath(QStringLiteral("old"));
    const QString newRoot = m_home.filePath(QStringLiteral("new"));
    QVERIFY(QDir().mkpath(oldRoot));
    QVERIFY(QDir().mkpath(newRoot));
    makePlugin(oldRoot, QStringLiteral("old-plugin"), R"({"id":"old.plugin"})");
    makePlugin(newRoot, QStringLiteral("new-a"), R"({"id":"new.a"})");
    makePlugin(newRoot, QStringLiteral("new-b"), R"({"id":"new.b"})");

    PluginScanner scanner;
    QSignalSpy entry(&scanner, &PluginScanner::entry);
    QSignalSpy finished(&scanner, &PluginScanner::finished);
    scanner.scan(oldRoot, QString());
    scanner.scan(newRoot, QString());

    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 10000);
    // A late result from the superseded scan must not arrive after this.
    QTest::qWait(200);
    QCOMPARE(finished.count(), 1);
    QCOMPARE(entry.count(), 2);
    for (int i = 0; i < entry.count(); ++i) {
        const QJsonObject row =
            QJsonDocument::fromJson(entry.at(i).at(0).toString().toUtf8()).object();
        QVERIFY(row.value(QStringLiteral("dir")).toString()
                    .startsWith(newRoot + QLatin1Char('/')));
        QVERIFY(!row.value(QStringLiteral("dir")).toString()
                     .startsWith(oldRoot + QLatin1Char('/')));
    }
    const QJsonObject first =
        QJsonDocument::fromJson(entry.at(0).at(0).toString().toUtf8()).object();
    QCOMPARE(first.value(QStringLiteral("manifest")).toObject()
                 .value(QStringLiteral("id")).toString(),
             QStringLiteral("new.a"));
}

void TestPluginScanner::destroyingScannerDuringScanIsSafe()
{
    const QString user = m_home.filePath(QStringLiteral("user"));
    QVERIFY(QDir().mkpath(user));
    for (int i = 0; i < 32; ++i) {
        makePlugin(user, QStringLiteral("plugin-%1").arg(i, 2, 10, QLatin1Char('0')),
                   R"({"id":"plugin","kinds":["bar-widget"]})");
    }
    makePlugin(user, QStringLiteral("with-error"), "{ broken");

    auto *scanner = new PluginScanner;
    int deliveries = 0;
    QObject::connect(scanner, &PluginScanner::entry, scanner,
                     [&deliveries](const QString &) { ++deliveries; });
    QObject::connect(scanner, &PluginScanner::finished, scanner,
                     [&deliveries]() { ++deliveries; });

    scanner->scan(user, QString());
    delete scanner;
    // Let any queued delivery for the destroyed scanner be processed.
    QTest::qWait(300);

    QCOMPARE(deliveries, 0);
}

void TestPluginScanner::deletingScannerFromFirstEntryStopsDelivery()
{
    const QString user = m_home.filePath(QStringLiteral("user"));
    QVERIFY(QDir().mkpath(user));
    // Exactly one entry: with the old cached-owner lambda, `finished` is the
    // next use of the dangling pointer after the entry handler deletes it.
    makePlugin(user, QStringLiteral("only"), R"({"id":"only"})");

    auto *scanner = new PluginScanner;
    QPointer<PluginScanner> guard(scanner);

    // The context outlives the scanner, so the connection would still be live
    // if delivery kept using a dangling sender.
    QObject collector;
    int entries = 0;
    int finished = 0;
    bool deleted = false;
    QObject::connect(scanner, &PluginScanner::entry, &collector,
                     [&](const QString &) {
                         ++entries;
                         if (!deleted) {
                             deleted = true;
                             delete scanner;
                         }
                     },
                     Qt::DirectConnection);
    QObject::connect(scanner, &PluginScanner::finished, &collector,
                     [&]() { ++finished; }, Qt::DirectConnection);

    scanner->scan(user, QString());
    QTRY_VERIFY_WITH_TIMEOUT(guard.isNull(), 10000);
    // Process anything the delivery may still have queued.
    QTest::qWait(200);

    QCOMPARE(entries, 1);
    QCOMPARE(finished, 0);
}

void TestPluginScanner::watcherDetectsPluginsAndIgnoresConfigJson()
{
    const QString user = m_home.filePath(QStringLiteral("share/lerp/plugins"));
    const QString builtin = m_home.filePath(QStringLiteral("builtin"));
    QVERIFY(QDir().mkpath(builtin));

    PluginScanner scanner;
    QSignalSpy changed(&scanner, &PluginScanner::changed);
    scanner.watch(user, builtin);

    {
        QFile unrelated(m_home.filePath(QStringLiteral("unrelated.txt")));
        QVERIFY(unrelated.open(QIODevice::WriteOnly));
        unrelated.write("x");
    }
    QTest::qWait(300);
    QCOMPARE(changed.count(), 0);

    const QString pluginDir = makePlugin(user, QStringLiteral("org.example.demo"),
                                         R"({"id":"org.example.demo","version":"1.0"})");
    QVERIFY(!pluginDir.isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 1, 3000);

    changed.clear();
    {
        QFile manifest(pluginDir + QStringLiteral("/manifest.json"));
        QVERIFY(manifest.open(QIODevice::WriteOnly | QIODevice::Truncate));
        manifest.write(R"({"id":"org.example.demo","version":"2.0"})");
    }
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 1, 3000);

    changed.clear();
    {
        QFile cfg(pluginDir + QStringLiteral("/config.json"));
        QVERIFY(cfg.open(QIODevice::WriteOnly));
        cfg.write(R"({"k":1})");
    }
    QVERIFY(QDir().mkpath(user + QStringLiteral("/lerp.clock")));
    {
        QFile builtinCfg(user + QStringLiteral("/lerp.clock/config.json"));
        QVERIFY(builtinCfg.open(QIODevice::WriteOnly));
        builtinCfg.write(R"({"format":"24h"})");
    }
    QVERIFY(QDir().mkpath(pluginDir + QStringLiteral("/.git")));
    {
        QFile head(pluginDir + QStringLiteral("/.git/HEAD"));
        QVERIFY(head.open(QIODevice::WriteOnly));
        head.write("ref: refs/heads/main\n");
    }
    QTest::qWait(350);
    QCOMPARE(changed.count(), 0);

    QVERIFY(QDir(pluginDir).removeRecursively());
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 1, 3000);

    scanner.unwatch();
    changed.clear();
    QVERIFY(!makePlugin(user, QStringLiteral("org.example.after"), R"({"id":"org.example.after"})").isEmpty());
    QTest::qWait(300);
    QCOMPARE(changed.count(), 0);
}

QTEST_GUILESS_MAIN(TestPluginScanner)
#include "tst_pluginscan.moc"
