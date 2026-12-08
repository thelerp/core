#include "PathInfo.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QtEndian>

// LerpFiles.PathInfo: native file facts for the Dock's pinned files and folders.
class TestPathInfo : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void uriUsesGLibEscaping();
    void infoReportsKindMimeAndIcons();
    void sharedThumbnailNeedsMatchingMTime();
    void execExpandsFieldCodes();
    void thumbnailerFillsTheSharedCache();
    void pathNormalizationDeduplicates();
    void pngTextInflatesZtxtAndCapsZipBomb();
    void destructorTerminatesRunningThumbnailer();
    void statReportsMetadataAndLinks();
    void listStackListsEntriesWithLimit();
    void scanDesktopEntriesFiltersAndDeduplicates();
    void writeSolidColorPngValidatesAndWritesRgb();

private:
    QTemporaryDir m_home;
    QString writeFile(const QString &name, const QByteArray &bytes);
};

void TestPathInfo::init()
{
    QVERIFY(m_home.isValid());
    // Keep the user's real caches and thumbnailers out of the test.
    qputenv("XDG_CACHE_HOME", QFile::encodeName(m_home.filePath(QStringLiteral("cache"))));
    qputenv("XDG_DATA_HOME", QFile::encodeName(m_home.filePath(QStringLiteral("data"))));
    // our test thumbnailer dir first; the system dirs stay for shared-mime-info
    qputenv("XDG_DATA_DIRS", QFile::encodeName(m_home.filePath(QStringLiteral("share")))
                                 + ":/usr/local/share:/usr/share");
}

QString TestPathInfo::writeFile(const QString &name, const QByteArray &bytes)
{
    const QString path = m_home.filePath(name);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return QString();
    f.write(bytes);
    return path;
}

void TestPathInfo::uriUsesGLibEscaping()
{
    // Same bytes g_filename_to_uri() produces, so the md5 key matches Nautilus' cache.
    QCOMPARE(PathInfo::fileUri(QStringLiteral("/tmp/My Notes (1)#2.txt")),
             QStringLiteral("file:///tmp/My%20Notes%20(1)%232.txt"));
    QCOMPARE(PathInfo::fileUri(QStringLiteral("/tmp/café")),
             QStringLiteral("file:///tmp/caf%C3%A9"));
    QCOMPARE(PathInfo::thumbnailKey(QStringLiteral("/tmp/a")),
             QString::fromLatin1(QCryptographicHash::hash("file:///tmp/a",
                                                          QCryptographicHash::Md5).toHex()));
}

void TestPathInfo::infoReportsKindMimeAndIcons()
{
    PathInfo info;
    QVERIFY(QDir().mkpath(m_home.filePath(QStringLiteral("Folder"))));
    const QVariantMap dir = info.info(m_home.filePath(QStringLiteral("Folder")));
    QCOMPARE(dir.value(QStringLiteral("kind")).toString(), QStringLiteral("d"));
    QCOMPARE(dir.value(QStringLiteral("icon")).toString(), QStringLiteral("folder"));

    const QString text = writeFile(QStringLiteral("notes.txt"), "hello\n");
    const QVariantMap file = info.info(text);
    QCOMPARE(file.value(QStringLiteral("kind")).toString(), QStringLiteral("f"));
    QCOMPARE(file.value(QStringLiteral("mime")).toString(), QStringLiteral("text/plain"));
    QCOMPARE(file.value(QStringLiteral("icon")).toString(), QStringLiteral("text-plain"));
    QCOMPARE(file.value(QStringLiteral("genericIcon")).toString(), QStringLiteral("text-x-generic"));
    QCOMPARE(file.value(QStringLiteral("thumb")).toString(), QString());

    QCOMPARE(info.info(m_home.filePath(QStringLiteral("gone"))).value(QStringLiteral("kind")).toString(),
             QStringLiteral("x"));
}

void TestPathInfo::sharedThumbnailNeedsMatchingMTime()
{
    const QString doc = writeFile(QStringLiteral("doc.txt"), "x");
    const QString dir = m_home.filePath(QStringLiteral("cache/thumbnails/x-large"));
    QVERIFY(QDir().mkpath(dir));
    const QString thumb = dir + QLatin1Char('/') + PathInfo::thumbnailKey(doc) + QStringLiteral(".png");

    QImage image(8, 8, QImage::Format_RGB32);
    image.fill(Qt::red);
    const QString mtime = QString::number(QFileInfo(doc).lastModified().toSecsSinceEpoch());
    image.setText(QStringLiteral("Thumb::MTime"), QString::number(mtime.toLongLong() - 60));
    QVERIFY(image.save(thumb, "PNG"));
    QCOMPARE(PathInfo::sharedThumbnail(doc), QString());     // stale: the file changed since

    image.setText(QStringLiteral("Thumb::MTime"), mtime);
    QVERIFY(image.save(thumb, "PNG"));
    QCOMPARE(PathInfo::sharedThumbnail(doc), thumb);
    PathInfo info;
    QCOMPARE(info.info(doc).value(QStringLiteral("thumb")).toString(), thumb);
}

void TestPathInfo::execExpandsFieldCodes()
{
    const QStringList argv = PathInfo::expandExec(
        QStringLiteral("thumb -s %s \"%i\" %u -o %o 100%%"),
        QStringLiteral("/tmp/a b.mp4"), QStringLiteral("/tmp/out.png"), 256);
    QCOMPARE(argv, (QStringList{QStringLiteral("thumb"), QStringLiteral("-s"), QStringLiteral("256"),
                                QStringLiteral("/tmp/a b.mp4"), QStringLiteral("file:///tmp/a%20b.mp4"),
                                QStringLiteral("-o"), QStringLiteral("/tmp/out.png"),
                                QStringLiteral("100%")}));
}

void TestPathInfo::thumbnailerFillsTheSharedCache()
{
    // A registered thumbnailer for PNG that just copies its input to %o.
    QVERIFY(QDir().mkpath(m_home.filePath(QStringLiteral("share/thumbnailers"))));
    const QByteArray entry =
        "[Thumbnailer Entry]\nTryExec=sh\nExec=sh -c 'cp \"$0\" \"$1\"' %i %o\nMimeType=image/png;\n";
    QVERIFY(!writeFile(QStringLiteral("share/thumbnailers/copy.thumbnailer"), entry).isEmpty());
    const QList<PathInfo::Thumbnailer> registered = PathInfo::thumbnailers();
    QVERIFY(!registered.isEmpty());
    QVERIFY(registered.first().exec.startsWith(QStringLiteral("sh -c")));   // first dir wins

    const QString picture = m_home.filePath(QStringLiteral("picture.png"));
    QImage image(600, 300, QImage::Format_RGB32);
    image.fill(Qt::blue);
    QVERIFY(image.save(picture, "PNG"));

    PathInfo info;
    QSignalSpy ready(&info, &PathInfo::thumbnailReady);
    info.requestThumbnail(picture);
    QVERIFY(ready.wait(10000));
    const QString thumb = ready.first().at(1).toString();
    QCOMPARE(thumb, m_home.filePath(QStringLiteral("cache/thumbnails/large/"))
                        + PathInfo::thumbnailKey(picture) + QStringLiteral(".png"));

    QCOMPARE(PathInfo::pngText(thumb, QStringLiteral("Thumb::URI")), PathInfo::fileUri(picture));
    QCOMPARE(PathInfo::pngText(thumb, QStringLiteral("Thumb::MTime")),
             QString::number(QFileInfo(picture).lastModified().toSecsSinceEpoch()));
    QCOMPARE(QImageReader(thumb).size(), QSize(256, 128));  // scaled into the "large" bucket
    QCOMPARE(PathInfo::sharedThumbnail(picture), thumb);    // and now found like any cached preview
}

void TestPathInfo::pathNormalizationDeduplicates()
{
    QVERIFY(QDir().mkpath(m_home.filePath(QStringLiteral("sub"))));
    const QString file = writeFile(QStringLiteral("norm.txt"), "hello\n");
    QVERIFY(!file.isEmpty());
    const QString messy = m_home.path() + QStringLiteral("/sub/../norm.txt");

    PathInfo info;
    const QVariantMap result = info.info(messy);
    QCOMPARE(result.value(QStringLiteral("path")).toString(), QFileInfo(file).absoluteFilePath());
    QCOMPARE(result.value(QStringLiteral("kind")).toString(), QStringLiteral("f"));
}

void TestPathInfo::pngTextInflatesZtxtAndCapsZipBomb()
{
    auto writePngWithZtxt = [&](const QString &name, const QByteArray &plain) {
        const QByteArray compressed = qCompress(plain, 9).mid(4);
        QByteArray chunkData = QByteArrayLiteral("Thumb::MTime");
        chunkData.append('\0');
        chunkData.append('\0');
        chunkData.append(compressed);

        QByteArray png("\x89PNG\r\n\x1a\n", 8);
        QByteArray header(8, '\0');
        qToBigEndian<quint32>(static_cast<quint32>(chunkData.size()), header.data());
        memcpy(header.data() + 4, "zTXt", 4);
        png.append(header);
        png.append(chunkData);
        png.append(QByteArray(4, '\0')); // dummy CRC (pngText skips CRC)

        QByteArray iend("\x00\x00\x00\x00IEND\x00\x00\x00\x00", 12);
        png.append(iend);
        return writeFile(name, png);
    };

    const QString normal = writePngWithZtxt(QStringLiteral("ok-ztxt.png"), QByteArrayLiteral("1700000000"));
    QVERIFY(!normal.isEmpty());
    QCOMPARE(PathInfo::pngText(normal, QStringLiteral("Thumb::MTime")), QStringLiteral("1700000000"));

    // 17 MiB compresses under the 1 MiB chunk cap, so the inflate limit must reject it.
    const QByteArray bombPayload(17 * 1024 * 1024, 'A');
    const QString bomb = writePngWithZtxt(QStringLiteral("bomb-ztxt.png"), bombPayload);
    QVERIFY(!bomb.isEmpty());
    QCOMPARE(PathInfo::pngText(bomb, QStringLiteral("Thumb::MTime")), QString());
}

void TestPathInfo::destructorTerminatesRunningThumbnailer()
{
    QVERIFY(QDir().mkpath(m_home.filePath(QStringLiteral("share/thumbnailers"))));
    const QByteArray entry =
        "[Thumbnailer Entry]\nTryExec=sh\nExec=sh -c 'sleep 30'\nMimeType=image/png;\n";
    QVERIFY(!writeFile(QStringLiteral("share/thumbnailers/00-slow.thumbnailer"), entry).isEmpty());

    const QString picture = m_home.filePath(QStringLiteral("slow.png"));
    QImage image(32, 32, QImage::Format_RGB32);
    image.fill(Qt::green);
    QVERIFY(image.save(picture, "PNG"));

    QElapsedTimer timer;
    timer.start();
    {
        PathInfo info;
        info.requestThumbnail(picture);
        QTest::qWait(100);
    }
    QVERIFY2(timer.elapsed() < 5000, "PathInfo destructor hung waiting on running thumbnailer");

    const QDir staging(m_home.filePath(QStringLiteral("cache/thumbnails/.lerp-staging")));
    if (staging.exists()) {
        QVERIFY(staging.entryList(QDir::Files | QDir::NoDotAndDotDot).isEmpty());
    }
}

void TestPathInfo::statReportsMetadataAndLinks()
{
    PathInfo info;
    const QString text = writeFile(QStringLiteral("sample.txt"), "hello world\n");
    QVERIFY(!text.isEmpty());

    const QVariantMap fileStat = info.stat(text);
    QCOMPARE(fileStat.value(QStringLiteral("ready")).toBool(), true);
    QCOMPARE(fileStat.value(QStringLiteral("size")).toLongLong(), 12LL);
    QVERIFY(fileStat.value(QStringLiteral("mod")).toLongLong() > 0);
    QVERIFY(fileStat.value(QStringLiteral("perms")).toString().startsWith(QLatin1Char('-')));
    QVERIFY(!fileStat.value(QStringLiteral("owner")).toString().isEmpty());
    QCOMPARE(fileStat.value(QStringLiteral("extra")).toString(), QStringLiteral("text/plain"));
    QCOMPARE(fileStat.value(QStringLiteral("link")).toString(), QString());

    const QString dirPath = m_home.filePath(QStringLiteral("stat-dir"));
    QVERIFY(QDir().mkpath(dirPath));
    QVERIFY(!writeFile(QStringLiteral("stat-dir/a.txt"), "a").isEmpty());
    QVERIFY(!writeFile(QStringLiteral("stat-dir/.hidden"), "h").isEmpty());
    const QVariantMap dirStat = info.stat(dirPath);
    QCOMPARE(dirStat.value(QStringLiteral("ready")).toBool(), true);
    QVERIFY(dirStat.value(QStringLiteral("perms")).toString().startsWith(QLatin1Char('d')));
    QCOMPARE(dirStat.value(QStringLiteral("extra")).toString(), QStringLiteral("2"));

    const QString sym = m_home.filePath(QStringLiteral("sample-link"));
    QVERIFY(QFile::link(text, sym));
    const QVariantMap linkStat = info.stat(sym);
    QCOMPARE(linkStat.value(QStringLiteral("ready")).toBool(), true);
    QCOMPARE(linkStat.value(QStringLiteral("link")).toString(), QFileInfo(text).canonicalFilePath());

    const QVariantMap missingStat = info.stat(m_home.filePath(QStringLiteral("no-such-file")));
    QCOMPARE(missingStat.value(QStringLiteral("ready")).toBool(), false);
}

void TestPathInfo::listStackListsEntriesWithLimit()
{
    const QString stackDir = m_home.filePath(QStringLiteral("stack"));
    QVERIFY(QDir().mkpath(stackDir + QStringLiteral("/SubFolder")));
    QVERIFY(!writeFile(QStringLiteral("stack/.hidden.png"), "x").isEmpty());
    QVERIFY(!writeFile(QStringLiteral("stack/a_photo.JPG"), "x").isEmpty());
    QVERIFY(!writeFile(QStringLiteral("stack/b_icon.svg"), "<svg/>").isEmpty());
    QVERIFY(!writeFile(QStringLiteral("stack/c_doc.txt"), "hi").isEmpty());
    QVERIFY(QFile::link(m_home.filePath(QStringLiteral("absent")),
                        stackDir + QStringLiteral("/d_broken")));

    PathInfo info;
    const QVariantList all = info.listStack(stackDir, 12);
    QCOMPARE(all.size(), 4);
    QCOMPARE(all.at(0).toMap().value(QStringLiteral("name")).toString(), QStringLiteral("SubFolder"));
    QCOMPARE(all.at(0).toMap().value(QStringLiteral("isDir")).toBool(), true);
    QCOMPARE(all.at(0).toMap().value(QStringLiteral("isImage")).toBool(), false);

    QCOMPARE(all.at(1).toMap().value(QStringLiteral("name")).toString(), QStringLiteral("a_photo.JPG"));
    QCOMPARE(all.at(1).toMap().value(QStringLiteral("isImage")).toBool(), true);

    QCOMPARE(all.at(2).toMap().value(QStringLiteral("name")).toString(), QStringLiteral("b_icon.svg"));
    QCOMPARE(all.at(2).toMap().value(QStringLiteral("isImage")).toBool(), true);

    QCOMPARE(all.at(3).toMap().value(QStringLiteral("name")).toString(), QStringLiteral("c_doc.txt"));
    QCOMPARE(all.at(3).toMap().value(QStringLiteral("isImage")).toBool(), false);

    QCOMPARE(info.listStack(stackDir, 2).size(), 2);
    QVERIFY(info.listStack(m_home.filePath(QStringLiteral("missing")), 12).isEmpty());
}

void TestPathInfo::scanDesktopEntriesFiltersAndDeduplicates()
{
    const QString userApps = m_home.filePath(QStringLiteral("user-apps"));
    const QString sysApps = m_home.filePath(QStringLiteral("sys-apps"));
    QVERIFY(QDir().mkpath(userApps));
    QVERIFY(QDir().mkpath(sysApps));

    writeFile(QStringLiteral("user-apps/firefox.desktop"),
              "[Desktop Entry]\nType=Application\nName=Firefox\nExec=firefox %u\nIcon=firefox-user\n"
              "MimeType=text/html;x-scheme-handler/https;\n");
    writeFile(QStringLiteral("sys-apps/firefox-sys.desktop"),
              "[Desktop Entry]\nType=Application\nName=firefox\nExec=firefox-sys\nIcon=firefox-sys\n"
              "MimeType=x-scheme-handler/https;\n");
    writeFile(QStringLiteral("sys-apps/alpha.desktop"),
              "[Desktop Entry]\nType=Application\nName=Alpha App\nExec=alpha\nIcon=alpha\n"
              "X-Flatpak=org.example.Alpha\n");
    writeFile(QStringLiteral("sys-apps/noexec.desktop"),
              "[Desktop Entry]\nType=Application\nName=Beta NoExec\nIcon=beta\n");
    writeFile(QStringLiteral("sys-apps/hidden.desktop"),
              "[Desktop Entry]\nType=Application\nName=Hidden App\nExec=h\nNoDisplay=true\n");
    writeFile(QStringLiteral("sys-apps/link.desktop"),
              "[Desktop Entry]\nType=Link\nName=Some Link\nURL=https://example.com\n");

    PathInfo info;
    const QVariantList all = info.scanDesktopEntries({userApps, sysApps});
    QCOMPARE(all.size(), 3);
    QCOMPARE(all.at(0).toMap().value(QStringLiteral("name")).toString(), QStringLiteral("Alpha App"));
    QCOMPARE(all.at(0).toMap().value(QStringLiteral("flatpak")).toString(),
             QStringLiteral("org.example.Alpha"));
    QCOMPARE(all.at(1).toMap().value(QStringLiteral("name")).toString(), QStringLiteral("Beta NoExec"));
    QCOMPARE(all.at(2).toMap().value(QStringLiteral("name")).toString(), QStringLiteral("Firefox"));
    QCOMPARE(all.at(2).toMap().value(QStringLiteral("icon")).toString(), QStringLiteral("firefox-user"));
    QCOMPARE(all.at(2).toMap().value(QStringLiteral("id")).toString(), QStringLiteral("firefox"));

    const QVariantList withExec = info.scanDesktopEntries(
        {userApps, sysApps}, {{QStringLiteral("requireExec"), true}});
    QCOMPARE(withExec.size(), 2);

    const QVariantList browsers = info.scanDesktopEntries(
        {userApps, sysApps}, {{QStringLiteral("mimeRegex"), QStringLiteral("x-scheme-handler/https?;")}});
    QCOMPARE(browsers.size(), 1);
    QCOMPARE(browsers.first().toMap().value(QStringLiteral("id")).toString(), QStringLiteral("firefox"));

    const QVariantList limited = info.scanDesktopEntries(
        {userApps, sysApps}, {{QStringLiteral("limit"), 1}});
    QCOMPARE(limited.size(), 1);
    QCOMPARE(limited.first().toMap().value(QStringLiteral("name")).toString(), QStringLiteral("Alpha App"));
}

void TestPathInfo::writeSolidColorPngValidatesAndWritesRgb()
{
    PathInfo info;

    const QString out = info.writeSolidColorPng(QStringLiteral("1a2b3c"));
    const QString expected = m_home.filePath(QStringLiteral("cache/lerp/solid-wallpapers/solid-1a2b3c.png"));
    QCOMPARE(out, expected);
    QVERIFY(QFileInfo::exists(out));

    QImage img(out);
    QVERIFY(!img.isNull());
    QCOMPARE(img.size(), QSize(64, 64));
    QCOMPARE(img.pixelColor(0, 0), QColor(0x1a, 0x2b, 0x3c));
    QCOMPARE(img.pixelColor(63, 63), QColor(0x1a, 0x2b, 0x3c));

    const QString upper = info.writeSolidColorPng(QStringLiteral("#ABCDEF"));
    QCOMPARE(upper, m_home.filePath(QStringLiteral("cache/lerp/solid-wallpapers/solid-abcdef.png")));
    QImage upperImg(upper);
    QVERIFY(!upperImg.isNull());
    QCOMPARE(upperImg.size(), QSize(64, 64));
    QCOMPARE(upperImg.pixelColor(10, 20), QColor(0xab, 0xcd, 0xef));

    const QStringList invalid = {
        QString(),
        QStringLiteral("#"),
        QStringLiteral("12345"),
        QStringLiteral("#1234567"),
        QStringLiteral("gggggg"),
        QStringLiteral("1a2b3g"),
        QStringLiteral("##1a2b3c"),
        QStringLiteral("../1a2b3c"),
        QStringLiteral(" 1a2b3c"),
        QStringLiteral("1a2b3c\n"),
    };
    for (const QString &bad : invalid)
        QCOMPARE(info.writeSolidColorPng(bad), QString());
}

QTEST_GUILESS_MAIN(TestPathInfo)
#include "tst_pathinfo.moc"
