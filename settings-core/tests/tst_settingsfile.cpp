#include <QtTest>

#include "SettingsFile.h"

#include "TestSupport.h"

#include <QDir>
#include <QFile>
#include <QJsonObject>
#include <QSignalSpy>

using namespace SettingsCore;

class TestSettingsFile : public QObject
{
    Q_OBJECT

private slots:
    void missingFileIsNotAnError();
    void malformedFileReportsParseError();
    void saveNowIsAtomicAndReadable();
    void debounceWritesOnce();
    void flushWritesImmediately();
    void externalChangeIsObserved();
    void ownAtomicWriteIsIgnored();
    void externalEditCanRestoreLastWrittenBytes();
};

void TestSettingsFile::missingFileIsNotAnError()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsFile file(fixture.configPath());
    QJsonObject object;
    QString error;
    QCOMPARE(file.load(&object, &error), false);
    QVERIFY(error.isEmpty());
    QCOMPARE(file.exists(), false);
}

void TestSettingsFile::malformedFileReportsParseError()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    QVERIFY(StoreFixture::writeBytes(fixture.configPath(), QByteArrayLiteral("{")));

    SettingsFile file(fixture.configPath());
    QJsonObject object;
    QString error;
    QCOMPARE(file.load(&object, &error), false);
    QVERIFY(!error.isEmpty());
}

void TestSettingsFile::saveNowIsAtomicAndReadable()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsFile file(fixture.configPath());
    const QJsonObject object = {
        {QStringLiteral("_version"), 1},
        {QStringLiteral("bar"),
         QJsonObject{{QStringLiteral("barHeight"), 30}}},
    };
    QString error;
    QVERIFY2(file.saveNow(object, &error), qPrintable(error));

    const QJsonObject saved = StoreFixture::readJson(fixture.configPath());
    QCOMPARE(saved, object);

    const QStringList entries = QDir(fixture.shellDir())
                                    .entryList(QDir::Files | QDir::Hidden
                                                   | QDir::NoDotAndDotDot);
    QCOMPARE(entries, QStringList{QStringLiteral("config.json")});
    QVERIFY(!file.lastWritten().isEmpty());
}

void TestSettingsFile::debounceWritesOnce()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsFile file(fixture.configPath());
    file.setDebounceInterval(40);
    QSignalSpy saved(&file, &SettingsFile::saveFinished);

    const QJsonObject first = {{QStringLiteral("_version"), 1},
                               {QStringLiteral("bar"),
                                QJsonObject{{QStringLiteral("barHeight"), 30}}}};
    const QJsonObject second = {{QStringLiteral("_version"), 1},
                                {QStringLiteral("bar"),
                                 QJsonObject{{QStringLiteral("barHeight"), 31}}}};
    file.scheduleSave(first);
    file.scheduleSave(second);
    QCOMPARE(file.hasPendingSave(), true);
    QTRY_VERIFY_WITH_TIMEOUT(!file.hasPendingSave(), 2000);
    QCOMPARE(saved.count(), 1);

    const QJsonObject written = StoreFixture::readJson(fixture.configPath());
    QCOMPARE(written, second);
}

void TestSettingsFile::flushWritesImmediately()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsFile file(fixture.configPath());
    file.setDebounceInterval(60000);
    const QJsonObject object = {
        {QStringLiteral("_version"), 1},
        {QStringLiteral("widgets"),
         QJsonObject{{QStringLiteral("widgetScale"), 1.2}}},
    };
    file.scheduleSave(object);
    QCOMPARE(file.hasPendingSave(), true);
    file.flush();
    QCOMPARE(file.hasPendingSave(), false);
    QCOMPARE(StoreFixture::readJson(fixture.configPath()), object);
}

void TestSettingsFile::externalChangeIsObserved()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    QVERIFY(StoreFixture::writeJson(fixture.configPath(),
                                    QJsonObject{{QStringLiteral("_version"), 1}}));

    SettingsFile file(fixture.configPath());
    QSignalSpy changed(&file, &SettingsFile::externalChange);
    QVERIFY(StoreFixture::writeJson(
        fixture.configPath(),
        QJsonObject{{QStringLiteral("_version"), 1},
                    {QStringLiteral("bar"),
                     QJsonObject{{QStringLiteral("barHeight"), 33}}}}));

    QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 1, 3000);
}

void TestSettingsFile::ownAtomicWriteIsIgnored()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());

    SettingsFile file(fixture.configPath());
    QVERIFY(StoreFixture::writeJson(fixture.configPath(),
                                    QJsonObject{{QStringLiteral("_version"), 1}}));
    QSignalSpy changed(&file, &SettingsFile::externalChange);

    const QJsonObject object = {{QStringLiteral("_version"), 1},
                                {QStringLiteral("bar"),
                                 QJsonObject{{QStringLiteral("barHeight"), 34}}}};
    QString error;
    QVERIFY2(file.saveNow(object, &error), qPrintable(error));

    QTest::qWait(250);
    QCOMPARE(changed.count(), 0);
}

void TestSettingsFile::externalEditCanRestoreLastWrittenBytes()
{
    StoreFixture fixture;
    QVERIFY(fixture.isValid());
    SettingsFile file(fixture.configPath());
    const QJsonObject initial = {{QStringLiteral("value"), 1}};
    QString error;
    QVERIFY2(file.saveNow(initial, &error), qPrintable(error));
    const QByteArray original = file.lastWritten();
    QSignalSpy changed(&file, &SettingsFile::externalChange);
    QVERIFY(StoreFixture::writeBytes(fixture.configPath(), "{\"value\":2}"));
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 1, 3000);
    changed.clear();
    QVERIFY(StoreFixture::writeBytes(fixture.configPath(), original));
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 1, 3000);
    changed.clear();
    QVERIFY(QFile::remove(fixture.configPath()));
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 1, 3000);
    changed.clear();
    QVERIFY(StoreFixture::writeBytes(fixture.configPath(), original));
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 1, 3000);
}

QTEST_GUILESS_MAIN(TestSettingsFile)

#include "tst_settingsfile.moc"
