#include "Thumbnails.h"

#include "PathInfo.h"

#include <QColor>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QPair>
#include <QRegularExpression>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QScopedPointer>
#include <QSet>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>

// LerpFiles.Thumbnails: the photo grid's cache contract and ordering, checked
// against the golden output captured from the Python helper it replaced and
// against the Thumbnailer behaviour specification.
class TestThumbnails : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void cleanup();

    // Existing contract slots.
    void cacheKeyMatchesRealPathAndTag();
    void freshRequiresNonEmptyAndNotOlder();
    void supportedExtensionsAreCaseInsensitive();
    void goldenOrderAndSizes();
    void emitsInRequestOrderEvenWhenDecodesFinishOutOfOrder();
    void brokenPictureFallsBackToTheSource();
    void staleCacheIsRegenerated();
    void secondRequestHitsTheCache();
    void cancelStopsEmitting();

    // Added cases from section 13.2 of the specification.
    void idsArePositiveIncreasingAndNeverReused();
    void intakeFilterAndVerbatimSources();
    void leadingCacheHitsAreSynchronous();
    void cacheMissIsNeverSynchronous();
    void orderAcrossTwoRequests();
    void cancelIsolatesRequests();
    void duplicatePathInOneRequest();
    void duplicatePathAcrossTwoRequests();
    void freshnessBoundary();
    void cacheKeyKnownAnswerAndAliases();
    void downscaleGeometry();
    void exifOrientations();
    void nonPictureUsesSharedPreview();
    void nonPictureRouteTimeout();
    void nonPictureNoThumbnailerDoesNotStall();
    void suffixGate();
    void cacheDirFollowsEnvironment();
    void staleSharedPreviewIsNotUsed();
    void largeBatchKeepsOrder();
    void destructionWithWorkInFlight();
    void sourceFilesAreUntouched();
    void warmCacheAcrossInstances();
    void qmlSingletonLoads();

private:
    QString fixture(const QString &name) const;
    QString copyFixture(const QString &name, const QString &as = QString()) const;
    QJsonObject golden() const;

    QString imageFile(const QString &name, int width, int height,
                      const QColor &colour = QColor(180, 40, 40)) const;
    QString orientedJpeg(const QString &name, const QString &fixtureName,
                         int orientation) const;
    QString sharedPreview(const QString &src, int mtimeOffsetSeconds = 0) const;
    QStringList cacheEntries() const;

    QTemporaryDir m_home;
    QString m_work;
};

void TestThumbnails::init()
{
    QVERIFY(m_home.isValid());
    qputenv("XDG_CACHE_HOME", QFile::encodeName(m_home.filePath(QStringLiteral("cache"))));
    qputenv("XDG_DATA_HOME", QFile::encodeName(m_home.filePath(QStringLiteral("data"))));
    qputenv("XDG_DATA_DIRS", QFile::encodeName(m_home.filePath(QStringLiteral("share"))));
    qunsetenv("LERP_THUMB_ROUTE_TIMEOUT_MS");
    m_work = m_home.filePath(QStringLiteral("pictures"));
    QDir(m_work).removeRecursively();
    QVERIFY(QDir().mkpath(m_work));
}

void TestThumbnails::cleanup()
{
    QDir(m_home.filePath(QStringLiteral("cache"))).removeRecursively();
    QDir(m_work).removeRecursively();
}

QString TestThumbnails::fixture(const QString &name) const
{
    return QStringLiteral(SETTINGSCORE_SOURCE_DIR "/tests/fixtures/thumbnails/") + name;
}

QString TestThumbnails::copyFixture(const QString &name, const QString &as) const
{
    const QString dst = m_work + QLatin1Char('/') + (as.isEmpty() ? name : as);
    QFile::remove(dst);
    if (!QFile::copy(fixture(name), dst))
        return QString();
    return dst;
}

QJsonObject TestThumbnails::golden() const
{
    QFile f(fixture(QStringLiteral("golden.json")));
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}

QString TestThumbnails::imageFile(const QString &name, int width, int height,
                                  const QColor &colour) const
{
    const QString path = m_work + QLatin1Char('/') + name;
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(colour);
    if (!image.save(path, "PNG"))
        return QString();
    return path;
}

// Builds a JPEG from a fixture's pixel data with one APP1 EXIF block carrying
// the requested orientation. No external tool: the segment is written here and
// any existing APP1 is dropped so the reader sees exactly this orientation.
QString TestThumbnails::orientedJpeg(const QString &name, const QString &fixtureName,
                                     int orientation) const
{
    QFile input(fixture(fixtureName));
    if (!input.open(QIODevice::ReadOnly))
        return QString();
    const QByteArray bytes = input.readAll();
    if (bytes.size() < 4 || quint8(bytes.at(0)) != 0xFF || quint8(bytes.at(1)) != 0xD8)
        return QString();

    QByteArray app1;
    app1.append(char(0xFF));
    app1.append(char(0xE1));
    const int length = 2 + 6 + 8 + 2 + 12 + 4;   // length field + payload
    app1.append(char((length >> 8) & 0xFF));
    app1.append(char(length & 0xFF));
    app1.append(QByteArrayLiteral("Exif"));
    app1.append('\0');
    app1.append('\0');
    app1.append(QByteArrayLiteral("II"));
    app1.append(char(0x2A));
    app1.append(char(0x00));
    app1.append(char(0x08));
    app1.append(char(0x00));
    app1.append(char(0x00));
    app1.append(char(0x00));
    app1.append(char(0x01));                     // one IFD0 entry
    app1.append(char(0x00));
    app1.append(char(0x12));                     // tag 0x0112, orientation
    app1.append(char(0x01));
    app1.append(char(0x03));                     // SHORT
    app1.append(char(0x00));
    app1.append(char(0x01));                     // count 1
    app1.append(char(0x00));
    app1.append(char(0x00));
    app1.append(char(0x00));
    app1.append(char(orientation & 0xFF));
    app1.append(char((orientation >> 8) & 0xFF));
    app1.append(char(0x00));
    app1.append(char(0x00));
    app1.append(char(0x00));                     // next IFD: none
    app1.append(char(0x00));
    app1.append(char(0x00));
    app1.append(char(0x00));

    QByteArray out = bytes.left(2);
    out.append(app1);
    int i = 2;
    while (i + 1 < bytes.size()) {
        if (quint8(bytes.at(i)) != 0xFF) {
            out.append(bytes.mid(i));
            break;
        }
        const quint8 marker = quint8(bytes.at(i + 1));
        if (marker == 0xD9 || marker == 0xDA) {
            out.append(bytes.mid(i));
            break;
        }
        if (i + 3 >= bytes.size()) {
            out.append(bytes.mid(i));
            break;
        }
        const int len = (quint8(bytes.at(i + 2)) << 8) | quint8(bytes.at(i + 3));
        if (len < 2 || i + 2 + len > bytes.size()) {
            out.append(bytes.mid(i));
            break;
        }
        if (marker != 0xE1)
            out.append(bytes.mid(i, 2 + len));
        i += 2 + len;
    }

    const QString path = m_work + QLatin1Char('/') + name;
    QFile output(path);
    if (!output.open(QIODevice::WriteOnly) || output.write(out) != out.size())
        return QString();
    output.close();
    return path;
}

QString TestThumbnails::sharedPreview(const QString &src, int mtimeOffsetSeconds) const
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation)
                        + QStringLiteral("/thumbnails/large");
    if (!QDir().mkpath(dir))
        return QString();
    QImage image(48, 48, QImage::Format_RGB32);
    image.fill(QColor(40, 120, 180));
    image.setText(QStringLiteral("Thumb::URI"), PathInfo::fileUri(src));
    const qint64 mtime = QFileInfo(src).lastModified().toSecsSinceEpoch() + mtimeOffsetSeconds;
    image.setText(QStringLiteral("Thumb::MTime"), QString::number(mtime));
    const QString path = dir + QLatin1Char('/') + PathInfo::thumbnailKey(src)
                         + QStringLiteral(".png");
    return image.save(path, "PNG") ? path : QString();
}

QStringList TestThumbnails::cacheEntries() const
{
    const QDir dir(Thumbnails::cacheDir());
    if (!dir.exists())
        return {};
    return dir.entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDir::Name);
}

void TestThumbnails::cacheKeyMatchesRealPathAndTag()
{
    const QString picture = copyFixture(QStringLiteral("landscape.png"));
    QVERIFY(!picture.isEmpty());
    const QByteArray real = QFile::encodeName(QFileInfo(picture).canonicalFilePath());
    const QString expected = QString::fromLatin1(
        QCryptographicHash::hash(real, QCryptographicHash::Sha1).toHex().left(20));
    QCOMPARE(Thumbnails::cacheKey(picture), expected);
    QCOMPARE(expected.size(), 20);

    // A symlink shares the target's key and therefore its cache entry.
    const QString link = m_work + QStringLiteral("/link.png");
    QFile::remove(link);
    QVERIFY(QFile::link(picture, link));
    QCOMPARE(Thumbnails::cacheKey(link), Thumbnails::cacheKey(picture));
    QCOMPARE(Thumbnails::cacheFile(picture),
             Thumbnails::cacheDir() + QLatin1Char('/') + expected
                 + QStringLiteral("-768-q88.jpg"));
}

void TestThumbnails::freshRequiresNonEmptyAndNotOlder()
{
    const QString src = copyFixture(QStringLiteral("landscape.png"));
    const QString dst = m_home.filePath(QStringLiteral("cache/out.jpg"));
    QVERIFY(QDir().mkpath(QFileInfo(dst).absolutePath()));

    QVERIFY(!Thumbnails::fresh(src, dst));           // missing
    QFile f(dst);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.close();
    QVERIFY(!Thumbnails::fresh(src, dst));           // empty

    QImage image(8, 8, QImage::Format_RGB32);
    image.fill(Qt::red);
    QVERIFY(image.save(dst, "JPEG"));
    QVERIFY(Thumbnails::fresh(src, dst));

    QFile old(dst);
    QVERIFY(old.open(QIODevice::ReadWrite));
    QVERIFY(old.setFileTime(QFileInfo(src).lastModified().addSecs(-60),
                            QFileDevice::FileModificationTime));
    old.close();
    QVERIFY(!Thumbnails::fresh(src, dst));           // older than the picture

    const QString written = m_home.filePath(QStringLiteral("cache/written.jpg"));
    QVERIFY(Thumbnails::writeThumbnail(src, written));
    QCOMPARE(QImageReader(written).size(), QSize(400, 200));
    const QString failed = m_home.filePath(QStringLiteral("cache/failed.jpg"));
    QVERIFY(!Thumbnails::writeThumbnail(fixture(QStringLiteral("broken.jpg")), failed));
    QVERIFY(!QFileInfo::exists(failed));
}

void TestThumbnails::supportedExtensionsAreCaseInsensitive()
{
    QVERIFY(Thumbnails::supported(QStringLiteral("/tmp/a.JPG")));
    QVERIFY(Thumbnails::supported(QStringLiteral("/tmp/a.jpeg")));
    QVERIFY(Thumbnails::supported(QStringLiteral("/tmp/a.HEIC")));
    QVERIFY(!Thumbnails::supported(QStringLiteral("/tmp/a.txt")));
    QVERIFY(!Thumbnails::supported(QStringLiteral("/tmp/a")));
}

void TestThumbnails::goldenOrderAndSizes()
{
    const QJsonObject doc = golden();
    QVERIFY2(!doc.isEmpty(), "tests/fixtures/thumbnails/golden.json is missing");

    QStringList paths;
    const QJsonArray entries = doc.value(QStringLiteral("entries")).toArray();
    for (const QJsonValue &value : entries) {
        const QString name = value.toObject().value(QStringLiteral("name")).toString();
        const QString copied = copyFixture(name);
        QVERIFY2(!copied.isEmpty(), qPrintable(name));
        paths << copied;
    }
    // The helper silently dropped these; a missing path is dropped here too,
    // while notes.txt is routed and may resolve later.
    for (const QJsonValue &value : doc.value(QStringLiteral("ignored")).toArray())
        paths << fixture(value.toString());

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request(paths);
    QTRY_VERIFY_WITH_TIMEOUT(ready.count() >= entries.size(), 30000);

    for (int i = 0; i < entries.size(); ++i) {
        const QJsonObject want = entries.at(i).toObject();
        const QString src = m_work + QLatin1Char('/') + want.value(QStringLiteral("name")).toString();
        QCOMPARE(ready.at(i).at(0).toString(), src);   // strict request order

        const QString thumb = ready.at(i).at(1).toString();
        if (want.value(QStringLiteral("thumb")).toString() == QLatin1String("src")) {
            QCOMPARE(thumb, src);
            continue;
        }
        QCOMPARE(thumb, Thumbnails::cacheFile(src));
        QVERIFY(QFileInfo::exists(thumb));
        QCOMPARE(QFileInfo(thumb).suffix(), QStringLiteral("jpg"));
        const QJsonArray size = want.value(QStringLiteral("size")).toArray();
        QCOMPARE(QImageReader(thumb).size(), QSize(size.at(0).toInt(), size.at(1).toInt()));
    }
}

void TestThumbnails::emitsInRequestOrderEvenWhenDecodesFinishOutOfOrder()
{
    // Lowest row last: the big picture takes longest, the small ones finish first
    // in the pool, and the stream must still start with the big one.
    const QStringList order = {
        QStringLiteral("big.jpg"),
        QStringLiteral("landscape.png"),
        QStringLiteral("gray.png"),
        QStringLiteral("portrait.jpg"),
        QStringLiteral("rotated.jpg"),
    };
    QStringList paths;
    for (const QString &name : order)
        paths << copyFixture(name);

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request(paths);
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), paths.size(), 30000);

    QStringList got;
    for (const QList<QVariant> &call : ready)
        got << call.at(0).toString();
    QCOMPARE(got, paths);
}

void TestThumbnails::brokenPictureFallsBackToTheSource()
{
    const QString broken = copyFixture(QStringLiteral("broken.jpg"));
    QVERIFY(!broken.isEmpty());

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({broken});
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, 30000);
    QCOMPARE(ready.first().at(1).toString(), broken);
    QVERIFY(!QFileInfo::exists(Thumbnails::cacheFile(broken)));
}

void TestThumbnails::staleCacheIsRegenerated()
{
    const QString picture = copyFixture(QStringLiteral("landscape.png"));
    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({picture});
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, 30000);
    const QString thumb = ready.first().at(1).toString();
    QCOMPARE(thumb, Thumbnails::cacheFile(picture));

    const QDateTime stale = QFileInfo(picture).lastModified().addSecs(-3600);
    QFile cached(thumb);
    QVERIFY(cached.open(QIODevice::ReadWrite));
    QVERIFY(cached.setFileTime(stale, QFileDevice::FileModificationTime));
    cached.close();

    QSignalSpy again(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({picture});
    QTRY_COMPARE_WITH_TIMEOUT(again.count(), 1, 30000);
    QCOMPARE(again.first().at(1).toString(), thumb);
    QVERIFY(QFileInfo(thumb).lastModified() > stale);
}

void TestThumbnails::secondRequestHitsTheCache()
{
    const QString picture = copyFixture(QStringLiteral("portrait.jpg"));
    Thumbnails thumbs;
    QSignalSpy first(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({picture});
    QTRY_COMPARE_WITH_TIMEOUT(first.count(), 1, 30000);
    const QString thumb = first.first().at(1).toString();
    const QDateTime made = QFileInfo(thumb).lastModified();

    QElapsedTimer timer;
    timer.start();
    QSignalSpy second(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({picture});
    QCOMPARE(second.count(), 1);              // delivered synchronously
    QVERIFY(timer.elapsed() < 1000);
    QCOMPARE(second.first().at(1).toString(), thumb);
    QCOMPARE(QFileInfo(thumb).lastModified(), made);
}

void TestThumbnails::cancelStopsEmitting()
{
    QStringList paths;
    for (int i = 0; i < 6; ++i)
        paths << copyFixture(QStringLiteral("big.jpg"), QStringLiteral("big-%1.jpg").arg(i));

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    const int id = thumbs.request(paths);
    thumbs.cancel(id);
    QTest::qWait(500);                        // give any racing worker time to report
    QCOMPARE(ready.count(), 0);
    QVERIFY(m_home.isValid());
}

void TestThumbnails::idsArePositiveIncreasingAndNeverReused()
{
    const QString picture = copyFixture(QStringLiteral("gray.png"));
    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);

    const int empty = thumbs.request({});
    const int filtered = thumbs.request({QStringLiteral(""), m_work + QStringLiteral("/missing")});
    const int cancelled = thumbs.request({picture});
    thumbs.cancel(cancelled);
    const int afterCancel = thumbs.request({});
    const int unknown = afterCancel + 1;

    QVERIFY(empty > 0);
    QCOMPARE(filtered, empty + 1);
    QCOMPARE(cancelled, filtered + 1);
    QCOMPARE(afterCancel, cancelled + 1);
    QVERIFY(afterCancel > 0);

    thumbs.cancel(-1);
    thumbs.cancel(0);
    thumbs.cancel(9999);
    thumbs.cancel(unknown);

    QTest::qWait(100);
    QCOMPARE(ready.count(), 0);               // nothing accepted, nothing cancelled emitted
}

void TestThumbnails::intakeFilterAndVerbatimSources()
{
    const QString good = copyFixture(QStringLiteral("landscape.png"), QStringLiteral("good.png"));
    const QString broken = copyFixture(QStringLiteral("broken.jpg"));
    const QString missing = m_work + QStringLiteral("/missing.png");
    const QString link = m_work + QStringLiteral("/broken-link.png");
    QFile::remove(link);
    QVERIFY(QFile::link(missing, link));
    QVERIFY(QDir().mkpath(m_work + QStringLiteral("/folder")));

    {
        Thumbnails thumbs;
        QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
        thumbs.request({QString(), missing, m_work + QStringLiteral("/folder"), link});
        QTest::qWait(150);
        QCOMPARE(ready.count(), 0);
    }

    {
        Thumbnails thumbs;
        QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
        thumbs.request({QString(), missing, m_work + QStringLiteral("/folder"), link,
                        broken, good});
        QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 2, 30000);
        QCOMPARE(ready.at(0).at(0).toString(), broken);
        QCOMPARE(ready.at(0).at(1).toString(), broken);
        QCOMPARE(ready.at(1).at(0).toString(), good);
        QCOMPARE(ready.at(1).at(1).toString(), Thumbnails::cacheFile(good));
        QTest::qWait(100);
        QCOMPARE(ready.count(), 2);
    }

    // Relative spellings and a symlink are accepted and echoed exactly as given.
    QDir().mkpath(m_work + QStringLiteral("/sub"));
    const QString dot = m_work + QStringLiteral("/./good.png");
    const QString dotdot = m_work + QStringLiteral("/sub/../good.png");
    const QString symlink = m_work + QStringLiteral("/link.png");
    QFile::remove(symlink);
    QVERIFY(QFile::link(good, symlink));

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({dot, dotdot, symlink});
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 3, 30000);
    QStringList seen;
    for (const QList<QVariant> &call : ready)
        seen << call.at(0).toString();
    QCOMPARE(seen, (QStringList{dot, dotdot, symlink}));
    QCOMPARE(Thumbnails::cacheKey(dot), Thumbnails::cacheKey(dotdot));
    QCOMPARE(Thumbnails::cacheKey(dot), Thumbnails::cacheKey(symlink));
}

void TestThumbnails::leadingCacheHitsAreSynchronous()
{
    const QString first = copyFixture(QStringLiteral("landscape.png"), QStringLiteral("one.png"));
    const QString second = copyFixture(QStringLiteral("gray.png"), QStringLiteral("two.png"));
    const QString third = copyFixture(QStringLiteral("portrait.jpg"), QStringLiteral("three.jpg"));

    {
        Thumbnails warm;
        QSignalSpy warmed(&warm, &Thumbnails::thumbnailReady);
        warm.request({first});
        QTRY_COMPARE_WITH_TIMEOUT(warmed.count(), 1, 30000);
    }

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({first, second, third});
    QCOMPARE(ready.count(), 1);               // leading hit delivered inside request()
    QCOMPARE(ready.first().at(0).toString(), first);
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 3, 30000);
    QStringList seen;
    for (const QList<QVariant> &call : ready)
        seen << call.at(0).toString();
    QCOMPARE(seen, (QStringList{first, second, third}));
}

void TestThumbnails::cacheMissIsNeverSynchronous()
{
    const QString picture = copyFixture(QStringLiteral("big.jpg"), QStringLiteral("cold.jpg"));
    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({picture});
    QCOMPARE(ready.count(), 0);               // no event-loop spin happened
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, 30000);
    QCOMPARE(ready.first().at(1).toString(), Thumbnails::cacheFile(picture));
}

void TestThumbnails::orderAcrossTwoRequests()
{
    const QString big = copyFixture(QStringLiteral("big.jpg"), QStringLiteral("a-big.jpg"));
    const QString landscape =
        copyFixture(QStringLiteral("landscape.png"), QStringLiteral("a-landscape.png"));
    const QString gray = copyFixture(QStringLiteral("gray.png"), QStringLiteral("b-gray.png"));

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    const int a = thumbs.request({big, landscape});
    const int b = thumbs.request({gray});
    QVERIFY(a != b);
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 3, 30000);

    QStringList aSources;
    QStringList bSources;
    for (const QList<QVariant> &call : ready) {
        const QString src = call.at(0).toString();
        if (src == big || src == landscape)
            aSources << src;
        if (src == gray)
            bSources << src;
    }
    QCOMPARE(aSources, (QStringList{big, landscape}));
    QCOMPARE(bSources, (QStringList{gray}));
}

void TestThumbnails::cancelIsolatesRequests()
{
    const QString aPicture = copyFixture(QStringLiteral("big.jpg"), QStringLiteral("a.jpg"));
    const QString bOne = copyFixture(QStringLiteral("gray.png"), QStringLiteral("b1.png"));
    const QString bTwo = copyFixture(QStringLiteral("portrait.jpg"), QStringLiteral("b2.jpg"));

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    const int a = thumbs.request({aPicture});
    const int b = thumbs.request({bOne, bTwo});
    thumbs.cancel(a);
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 2, 30000);

    QStringList seen;
    for (const QList<QVariant> &call : ready)
        seen << call.at(0).toString();
    QCOMPARE(seen, (QStringList{bOne, bTwo}));
    QTest::qWait(200);
    QCOMPARE(ready.count(), 2);
    QVERIFY(b > 0);
}

void TestThumbnails::duplicatePathInOneRequest()
{
    const QString picture = copyFixture(QStringLiteral("big.jpg"), QStringLiteral("dup.jpg"));
    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({picture, picture});
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 2, 30000);
    QCOMPARE(ready.at(0).at(0).toString(), picture);
    QCOMPARE(ready.at(1).at(0).toString(), picture);
    QCOMPARE(ready.at(0).at(1).toString(), Thumbnails::cacheFile(picture));
    QCOMPARE(ready.at(1).at(1).toString(), Thumbnails::cacheFile(picture));
    QCOMPARE(QImageReader(ready.at(0).at(1).toString()).size(), QSize(768, 576));

    const QStringList entries = cacheEntries();
    QVERIFY(!entries.isEmpty());
    for (const QString &name : entries) {
        QVERIFY2(name.endsWith(QStringLiteral("-768-q88.jpg")), qPrintable(name));
        QVERIFY(QFileInfo(Thumbnails::cacheDir() + QLatin1Char('/') + name).size() > 0);
    }
}

void TestThumbnails::duplicatePathAcrossTwoRequests()
{
    const QString picture = copyFixture(QStringLiteral("big.jpg"), QStringLiteral("race.jpg"));
    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({picture});
    thumbs.request({picture});
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 2, 30000);

    const QString expected = Thumbnails::cacheFile(picture);
    for (const QList<QVariant> &call : ready) {
        QCOMPARE(call.at(0).toString(), picture);
        QCOMPARE(call.at(1).toString(), expected);
    }
    QVERIFY(expected != picture);
    QCOMPARE(QImageReader(expected).size(), QSize(768, 576));
}

void TestThumbnails::freshnessBoundary()
{
    const QString src = copyFixture(QStringLiteral("landscape.png"));
    const QString dst = m_home.filePath(QStringLiteral("cache/exact.jpg"));
    QVERIFY(QDir().mkpath(QFileInfo(dst).absolutePath()));

    QImage image(8, 8, QImage::Format_RGB32);
    image.fill(Qt::blue);
    QVERIFY(image.save(dst, "JPEG"));

    QFile target(dst);
    QVERIFY(target.open(QIODevice::ReadWrite));
    QVERIFY(target.setFileTime(QFileInfo(src).lastModified(),
                               QFileDevice::FileModificationTime));
    target.close();
    QVERIFY(Thumbnails::fresh(src, dst));      // equal mtime is fresh

    QVERIFY(target.open(QIODevice::ReadWrite));
    QVERIFY(target.setFileTime(QFileInfo(src).lastModified().addMSecs(-1),
                               QFileDevice::FileModificationTime));
    target.close();
    QVERIFY(!Thumbnails::fresh(src, dst));     // one millisecond older is stale

    QVERIFY(target.open(QIODevice::WriteOnly | QIODevice::Truncate));
    target.close();
    QVERIFY(target.open(QIODevice::ReadWrite));
    QVERIFY(target.setFileTime(QFileInfo(src).lastModified().addSecs(60),
                               QFileDevice::FileModificationTime));
    target.close();
    QCOMPARE(QFileInfo(dst).size(), qint64(0));
    QVERIFY(!Thumbnails::fresh(src, dst));     // empty is stale even with a newer mtime
}

void TestThumbnails::cacheKeyKnownAnswerAndAliases()
{
    QCOMPARE(Thumbnails::cacheKey(QStringLiteral("/definitely/not/here")),
             QStringLiteral("da39a3ee5e6b4b0d3255"));
    QCOMPARE(Thumbnails::cacheFile(QStringLiteral("/definitely/not/here")),
             Thumbnails::cacheDir()
                 + QStringLiteral("/da39a3ee5e6b4b0d3255-768-q88.jpg"));

    const QString dir = m_work + QStringLiteral("/x");
    QVERIFY(QDir().mkpath(dir));
    const QString picture = imageFile(QStringLiteral("x/a.png"), 20, 10);
    QVERIFY(!picture.isEmpty());
    QCOMPARE(Thumbnails::cacheKey(dir + QStringLiteral("/./a.png")),
             Thumbnails::cacheKey(dir + QStringLiteral("/a.png")));

    const QString link = dir + QStringLiteral("/link.png");
    QVERIFY(QFile::link(picture, link));
    QCOMPARE(Thumbnails::cacheKey(link), Thumbnails::cacheKey(picture));

    const QRegularExpression hex20(QStringLiteral("^[0-9a-f]{20}$"));
    const QStringList samples = {
        picture,
        link,
        QStringLiteral("/tmp/a.jpg"),
        QStringLiteral("relative.png"),
        QStringLiteral("/definitely/not/here"),
    };
    for (const QString &sample : samples) {
        const QString key = Thumbnails::cacheKey(sample);
        QVERIFY2(hex20.match(key).hasMatch(), qPrintable(key));
    }
}

void TestThumbnails::downscaleGeometry()
{
    struct Case {
        QString name;
        QSize source;
        QSize thumb;
    };
    const QList<Case> cases = {
        {QStringLiteral("wide.png"), QSize(2000, 100), QSize(768, 38)},
        {QStringLiteral("tall.png"), QSize(100, 2000), QSize(38, 768)},
        {QStringLiteral("ratio.png"), QSize(1536, 600), QSize(768, 300)},
        {QStringLiteral("exact.png"), QSize(768, 100), QSize(768, 100)},
        {QStringLiteral("small.png"), QSize(100, 100), QSize(100, 100)},
    };

    QStringList paths;
    for (const Case &entry : cases) {
        const QString path = imageFile(entry.name, entry.source.width(), entry.source.height());
        QVERIFY2(!path.isEmpty(), qPrintable(entry.name));
        paths << path;
    }

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request(paths);
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), cases.size(), 30000);

    for (int i = 0; i < cases.size(); ++i) {
        QCOMPARE(ready.at(i).at(0).toString(), paths.at(i));
        const QString thumb = ready.at(i).at(1).toString();
        QCOMPARE(thumb, Thumbnails::cacheFile(paths.at(i)));
        QCOMPARE(QImageReader(thumb).size(), cases.at(i).thumb);
        if (cases.at(i).thumb.width() == 768 || cases.at(i).thumb.height() == 768)
            QCOMPARE(qMax(cases.at(i).thumb.width(), cases.at(i).thumb.height()), 768);
    }
}

void TestThumbnails::exifOrientations()
{
    const QString rotate6 = copyFixture(QStringLiteral("rotated.jpg"),
                                        QStringLiteral("exif6.jpg"));
    const QString rotate3 = orientedJpeg(QStringLiteral("exif3.jpg"),
                                         QStringLiteral("portrait.jpg"), 3);
    const QString rotate8 = orientedJpeg(QStringLiteral("exif8.jpg"),
                                         QStringLiteral("big.jpg"), 8);
    QVERIFY(!rotate6.isEmpty());
    QVERIFY2(!rotate3.isEmpty(), "could not build the EXIF orientation 3 JPEG");
    QVERIFY2(!rotate8.isEmpty(), "could not build the EXIF orientation 8 JPEG");

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({rotate3, rotate6, rotate8});
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 3, 30000);

    QHash<QString, QSize> sizes;
    for (const QList<QVariant> &call : ready)
        sizes.insert(call.at(0).toString(), QImageReader(call.at(1).toString()).size());

    QCOMPARE(sizes.value(rotate3), QSize(300, 600));   // 180 degrees, sides unchanged
    QCOMPARE(sizes.value(rotate6), QSize(200, 400));   // 90 clockwise, sides swapped
    QCOMPARE(sizes.value(rotate8), QSize(576, 768));   // 90 counter-clockwise, swapped
}

void TestThumbnails::nonPictureUsesSharedPreview()
{
    const QString picture = copyFixture(QStringLiteral("gray.png"), QStringLiteral("lead.png"));
    const QString text = copyFixture(QStringLiteral("notes.txt"), QStringLiteral("fast.txt"));
    const QString preview = sharedPreview(text);
    QVERIFY2(!preview.isEmpty(), "could not write the freedesktop preview");

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({picture, text});
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 2, 30000);
    QCOMPARE(ready.at(0).at(0).toString(), picture);
    QCOMPARE(ready.at(1).at(0).toString(), text);
    QCOMPARE(ready.at(1).at(1).toString(), preview);
    QVERIFY(!QFileInfo::exists(Thumbnails::cacheFile(text)));
}

void TestThumbnails::nonPictureRouteTimeout()
{
    qputenv("LERP_THUMB_ROUTE_TIMEOUT_MS", QByteArrayLiteral("300"));
    qputenv("XDG_DATA_DIRS", QFile::encodeName(m_home.filePath(QStringLiteral("share"))));
    const QString picture = copyFixture(QStringLiteral("gray.png"), QStringLiteral("before.png"));
    const QString text = copyFixture(QStringLiteral("notes.txt"), QStringLiteral("slow.txt"));

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    QElapsedTimer timer;
    timer.start();
    thumbs.request({picture, text});
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 2, 5000);
    QVERIFY(timer.elapsed() < 5000);
    QCOMPARE(ready.at(0).at(0).toString(), picture);
    QCOMPARE(ready.at(1).at(0).toString(), text);
    QCOMPARE(ready.at(1).at(1).toString(), text);   // timed out to the source
    QVERIFY(!QFileInfo::exists(Thumbnails::cacheFile(text)));
}

void TestThumbnails::nonPictureNoThumbnailerDoesNotStall()
{
    // Leave LERP_THUMB_ROUTE_TIMEOUT_MS unset (30s default). A non-image with no
    // thumbnailer at position 0 must fail fast and not head-of-line stall subsequent images.
    qunsetenv("LERP_THUMB_ROUTE_TIMEOUT_MS");
    qputenv("XDG_DATA_DIRS", QFile::encodeName(m_home.filePath(QStringLiteral("share"))));
    const QString text = copyFixture(QStringLiteral("notes.txt"), QStringLiteral("head.txt"));
    const QString picture = copyFixture(QStringLiteral("gray.png"), QStringLiteral("behind.png"));

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    QElapsedTimer timer;
    timer.start();
    thumbs.request({text, picture});
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 2, 3000);
    QVERIFY2(timer.elapsed() < 3000, "non-picture with no thumbnailer stalled the stream");
    QCOMPARE(ready.at(0).at(0).toString(), text);
    QCOMPARE(ready.at(0).at(1).toString(), text);
    QCOMPARE(ready.at(1).at(0).toString(), picture);
    QCOMPARE(ready.at(1).at(1).toString(), Thumbnails::cacheFile(picture));

    // A second request for the same failed path (cached in PathInfo::m_failed) also resolves immediately.
    ready.clear();
    timer.restart();
    thumbs.request({text});
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, 3000);
    QVERIFY2(timer.elapsed() < 3000, "repeated request for failed non-picture stalled");
    QCOMPARE(ready.at(0).at(0).toString(), text);
    QCOMPARE(ready.at(0).at(1).toString(), text);
}

void TestThumbnails::suffixGate()
{
    QVERIFY(Thumbnails::supported(QStringLiteral("a.JPEG")));
    QVERIFY(Thumbnails::supported(QStringLiteral("a.TIF")));
    QVERIFY(Thumbnails::supported(QStringLiteral("a.avif")));
    QVERIFY(!Thumbnails::supported(QStringLiteral("a.jpg.txt")));
    QVERIFY(!Thumbnails::supported(QStringLiteral("a")));
    QVERIFY(!Thumbnails::supported(QStringLiteral(".jpg")));
    QVERIFY(!Thumbnails::supported(QStringLiteral("/tmp/.jpg")));
}

void TestThumbnails::cacheDirFollowsEnvironment()
{
    const QString first = Thumbnails::cacheDir();
    const QString picture = copyFixture(QStringLiteral("landscape.png"),
                                        QStringLiteral("env.png"));
    const QString firstFile = Thumbnails::cacheFile(picture);

    const QString secondRoot = m_home.filePath(QStringLiteral("cache2"));
    qputenv("XDG_CACHE_HOME", QFile::encodeName(secondRoot));
    QCOMPARE(Thumbnails::cacheDir(), secondRoot + QStringLiteral("/lerp/thumbs"));
    QCOMPARE(Thumbnails::cacheFile(picture),
             secondRoot + QStringLiteral("/lerp/thumbs/")
                 + Thumbnails::cacheKey(picture) + QStringLiteral("-768-q88.jpg"));

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({picture});
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, 30000);
    const QString thumb = ready.first().at(1).toString();
    QVERIFY(thumb.startsWith(secondRoot));
    QVERIFY(QFileInfo::exists(thumb));
    QVERIFY(!QFileInfo::exists(firstFile));
    QCOMPARE(QFileInfo(thumb).absolutePath(), secondRoot + QStringLiteral("/lerp/thumbs"));
    Q_UNUSED(first);
}

void TestThumbnails::staleSharedPreviewIsNotUsed()
{
    qputenv("LERP_THUMB_ROUTE_TIMEOUT_MS", QByteArrayLiteral("200"));
    const QString text = copyFixture(QStringLiteral("notes.txt"), QStringLiteral("stale.txt"));
    const QString stale = sharedPreview(text, -120);
    QVERIFY2(!stale.isEmpty(), "could not write the stale preview");

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request({text});
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, 5000);
    const QString thumb = ready.first().at(1).toString();
    QVERIFY(thumb != stale);
    QCOMPARE(thumb, text);
    QVERIFY(!QFileInfo::exists(Thumbnails::cacheFile(text)));
}

void TestThumbnails::largeBatchKeepsOrder()
{
    constexpr int count = 200;
    QStringList paths;
    for (int i = 0; i < count; ++i) {
        const QString path = imageFile(QStringLiteral("batch-%1.png").arg(i, 3, 10, QLatin1Char('0')),
                                       64, 64, QColor(i % 256, (i * 7) % 256, (i * 13) % 256));
        QVERIFY2(!path.isEmpty(), qPrintable(QString::number(i)));
        paths << path;
    }

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request(paths);
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), count, 30000);

    QStringList seen;
    for (const QList<QVariant> &call : ready)
        seen << call.at(0).toString();
    QCOMPARE(seen, paths);
    QCOMPARE(QSet<QString>(seen.begin(), seen.end()).size(), count);
}

void TestThumbnails::destructionWithWorkInFlight()
{
    const QString picture = copyFixture(QStringLiteral("big.jpg"), QStringLiteral("doomed.jpg"));
    auto *thumbs = new Thumbnails;
    auto *ready = new QSignalSpy(thumbs, &Thumbnails::thumbnailReady);
    thumbs->request({picture});
    delete thumbs;
    QTest::qWait(300);
    QCOMPARE(ready->count(), 0);
    delete ready;

    const QString cache = Thumbnails::cacheFile(picture);
    if (QFileInfo::exists(cache)) {
        QCOMPARE(QFileInfo(cache).size() > 0, true);
        QCOMPARE(QImageReader(cache).size(), QSize(768, 576));
    }
    for (const QString &name : cacheEntries())
        QVERIFY2(name.endsWith(QStringLiteral("-768-q88.jpg")), qPrintable(name));
}

void TestThumbnails::sourceFilesAreUntouched()
{
    const QStringList names = {
        QStringLiteral("big.jpg"),
        QStringLiteral("landscape.png"),
        QStringLiteral("gray.png"),
        QStringLiteral("portrait.jpg"),
        QStringLiteral("rotated.jpg"),
        QStringLiteral("broken.jpg"),
    };
    QStringList paths;
    for (const QString &name : names)
        paths << copyFixture(name);

    QMap<QString, QPair<qint64, QDateTime>> before;
    for (const QString &path : paths)
        before.insert(path, {QFileInfo(path).size(), QFileInfo(path).lastModified()});
    const QStringList workBefore =
        QDir(m_work).entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDir::Name);

    Thumbnails thumbs;
    QSignalSpy ready(&thumbs, &Thumbnails::thumbnailReady);
    thumbs.request(paths);
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), paths.size(), 30000);

    for (auto it = before.cbegin(); it != before.cend(); ++it) {
        QCOMPARE(QFileInfo(it.key()).size(), it.value().first);
        QCOMPARE(QFileInfo(it.key()).lastModified(), it.value().second);
    }
    QCOMPARE(QDir(m_work).entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot,
                                    QDir::Name),
             workBefore);
    for (const QString &name : cacheEntries())
        QVERIFY2(name.endsWith(QStringLiteral("-768-q88.jpg")), qPrintable(name));
}

void TestThumbnails::warmCacheAcrossInstances()
{
    const QString picture = copyFixture(QStringLiteral("portrait.jpg"),
                                        QStringLiteral("shared.jpg"));
    QString thumb;
    QDateTime made;
    {
        Thumbnails first;
        QSignalSpy ready(&first, &Thumbnails::thumbnailReady);
        first.request({picture});
        QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, 30000);
        thumb = ready.first().at(1).toString();
        made = QFileInfo(thumb).lastModified();
    }

    Thumbnails second;
    QSignalSpy ready(&second, &Thumbnails::thumbnailReady);
    QElapsedTimer timer;
    timer.start();
    second.request({picture});
    QCOMPARE(ready.count(), 1);
    QVERIFY(timer.elapsed() < 1000);
    QCOMPARE(ready.first().at(1).toString(), thumb);
    QCOMPARE(QFileInfo(thumb).lastModified(), made);
}

void TestThumbnails::qmlSingletonLoads()
{
    const QString qmlDir = QCoreApplication::applicationDirPath() + QStringLiteral("/qml");
    if (!QFileInfo::exists(qmlDir + QStringLiteral("/LerpFiles/qmldir")))
        QSKIP("LerpFiles QML module is not built next to the test binary");

    QQmlEngine engine;
    engine.addImportPath(qmlDir);
    QQmlComponent component(&engine);
    component.setData(QByteArrayLiteral(R"QML(
        import QtQml
        import LerpFiles

        QtObject {
            property int requestId: Thumbnails.request([])
            property bool sawSignal: false
            property Connections probe: Connections {
                target: Thumbnails
                function onThumbnailReady(src, thumb) { sawSignal = true }
            }
        }
    )QML"),
                      QUrl(QStringLiteral("qrc:/tst_thumbnails/qml.qml")));

    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    QScopedPointer<QObject> object(component.create());
    QVERIFY2(!object.isNull(), qPrintable(component.errorString()));
    QVERIFY(object->property("requestId").toInt() > 0);
}

QTEST_GUILESS_MAIN(TestThumbnails)
#include "tst_thumbnails.moc"
