#include <QtTest>

#include "StateStore.h"

#include "TestSupport.h"

#include <QFile>
#include <QJsonObject>
#include <QSignalSpy>

using namespace SettingsCore;

class TestStateStore : public QObject
{
    Q_OBJECT

private slots:
    void missingFileStartsEmptyAndDoesNotWrite();
    void setPatchRemovePersistAtomically();
    void readOnlyModeRejectsWrites();
    void externalEditReloadsAndMergesPending();
    void destructorFlushesPendingWrites();
};

void TestStateStore::missingFileStartsEmptyAndDoesNotWrite()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    StateStore state;
    QCOMPARE(state.ready(), true);
    QVERIFY(state.generation() >= 1);
    QVERIFY(state.appUsage().isEmpty());
    QCOMPARE(state.stateHome(), fixture.stateRoot());
    QCOMPARE(state.path(), fixture.statePath());
    QCOMPARE(QFile::exists(fixture.statePath()), false);
}

void TestStateStore::setPatchRemovePersistAtomically()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    StateStore state;
    QSignalSpy usageSpy(&state, &StateStore::appUsageChanged);
    QSignalSpy keySpy(&state, &StateStore::keyChanged);
    QSignalSpy changedSpy(&state, &StateStore::changed);
    QSignalSpy genSpy(&state, &StateStore::generationChanged);

    QVERIFY(state.set(QStringLiteral("appUsage"),
                      QVariantMap{{QStringLiteral("kitty"), 4},
                                  {QStringLiteral("firefox"), 2}}));
    QCOMPARE(usageSpy.count(), 1);
    QCOMPARE(keySpy.count(), 1);
    QCOMPARE(changedSpy.count(), 1);
    QCOMPARE(genSpy.count(), 1);
    QCOMPARE(state.appUsage().value(QStringLiteral("kitty")).toInt(), 4);

    // Unrelated key does not fire appUsageChanged.
    usageSpy.clear();
    QVERIFY(state.patch(QVariantMap{{QStringLiteral("lastTab"), QStringLiteral("apps")}}));
    QCOMPARE(usageSpy.count(), 0);
    QCOMPARE(state.get(QStringLiteral("lastTab")).toString(), QStringLiteral("apps"));

    state.flush();
    QVERIFY(QFile::exists(fixture.statePath()));
    const QJsonObject saved = StoreFixture::readJson(fixture.statePath());
    QCOMPARE(saved.value(QStringLiteral("appUsage")).toObject().value(QStringLiteral("kitty")).toInt(), 4);
    QCOMPARE(saved.value(QStringLiteral("lastTab")).toString(), QStringLiteral("apps"));

    // Fresh instance reloads persisted state.
    StateStore reloaded;
    QCOMPARE(reloaded.appUsage().value(QStringLiteral("kitty")).toInt(), 4);
    QCOMPARE(reloaded.get(QStringLiteral("lastTab")).toString(), QStringLiteral("apps"));

    QVERIFY(reloaded.remove(QStringLiteral("lastTab")));
    reloaded.flush();
    QVERIFY(!StoreFixture::readJson(fixture.statePath()).contains(QStringLiteral("lastTab")));
}

void TestStateStore::readOnlyModeRejectsWrites()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    QVERIFY(StoreFixture::writeJson(
        fixture.statePath(),
        QJsonObject{
            {QStringLiteral("appUsage"), QJsonObject{{QStringLiteral("kitty"), 6}}},
        }));

    qputenv("LERP_SETTINGS_READ_ONLY", "1");
    StateStore state;
    qunsetenv("LERP_SETTINGS_READ_ONLY");

    QCOMPARE(state.appUsage().value(QStringLiteral("kitty")).toInt(), 6);
    QVERIFY(!state.set(QStringLiteral("appUsage"), QVariantMap{{QStringLiteral("kitty"), 10}}));
    QVERIFY(!state.patch(QVariantMap{{QStringLiteral("foo"), 1}}));
    QVERIFY(!state.remove(QStringLiteral("appUsage")));
    state.flush();
    const QJsonObject saved = StoreFixture::readJson(fixture.statePath());
    QCOMPARE(saved.value(QStringLiteral("appUsage")).toObject().value(QStringLiteral("kitty")).toInt(), 6);
}

void TestStateStore::externalEditReloadsAndMergesPending()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    QVERIFY(StoreFixture::writeJson(
        fixture.statePath(),
        QJsonObject{{QStringLiteral("a"), 1}, {QStringLiteral("b"), 2}}));

    StateStore state;
    QVERIFY(state.set(QStringLiteral("a"), 10));

    QVERIFY(StoreFixture::writeJson(
        fixture.statePath(),
        QJsonObject{{QStringLiteral("a"), 1}, {QStringLiteral("b"), 20}}));

    QTRY_COMPARE_WITH_TIMEOUT(state.get(QStringLiteral("b")).toInt(), 20, 3000);
    QCOMPARE(state.get(QStringLiteral("a")).toInt(), 10);
    state.flush();
    const QJsonObject saved = StoreFixture::readJson(fixture.statePath());
    QCOMPARE(saved.value(QStringLiteral("a")).toInt(), 10);
    QCOMPARE(saved.value(QStringLiteral("b")).toInt(), 20);
}

void TestStateStore::destructorFlushesPendingWrites()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    {
        StateStore state;
        QVERIFY(state.set(QStringLiteral("appUsage"), QVariantMap{{QStringLiteral("kitty"), 9}}));
        QCOMPARE(QFile::exists(fixture.statePath()), false);
    }

    QVERIFY(QFile::exists(fixture.statePath()));
    const QJsonObject saved = StoreFixture::readJson(fixture.statePath());
    QCOMPARE(saved.value(QStringLiteral("appUsage")).toObject().value(QStringLiteral("kitty")).toInt(), 9);
}

QTEST_GUILESS_MAIN(TestStateStore)

#include "tst_state.moc"
