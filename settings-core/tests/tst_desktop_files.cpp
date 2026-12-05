#include "AtomicFile.h"
#include "DesktopFiles.h"
#include "FileUtils.h"
#include "Trash.h"
#include "XdgDirs.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

#include <unistd.h>

class TestDesktopFiles : public QObject
{
    Q_OBJECT

private slots:
    void xdgDesktopParsing();
    void entriesAndWatcher();
    void fileActions();
    void atomicFileWriteAndNoFallback();
    void movePathRejectsCollisionsAndSelfIntoChild();
    void desktopFilesGuardsAndLaunch();
    void duplicateAliasesAndLinkFolder();
    void trashFollowsSpec();
    void trashTrailingSlashAndAtomicInfo();
};

void TestDesktopFiles::xdgDesktopParsing()
{
    QCOMPARE(XdgDirs::parseDesktopDir(
                 "XDG_DESKTOP_DIR=\"$HOME/Desktop\"\n", QStringLiteral("/home/me")),
             QStringLiteral("/home/me/Desktop"));
    QCOMPARE(XdgDirs::parseDesktopDir(
                 "XDG_DESKTOP_DIR=\"${HOME}/Schreibtisch\"\n", QStringLiteral("/home/me")),
             QStringLiteral("/home/me/Schreibtisch"));
    QVERIFY(XdgDirs::parseDesktopDir("XDG_DOWNLOAD_DIR=\"x\"\n", QStringLiteral("/home/me")).isEmpty());
}

void TestDesktopFiles::entriesAndWatcher()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QFile file(temp.filePath(QStringLiteral("note.txt")));
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("x");
    file.close();
    QVERIFY(QDir(temp.path()).mkdir(QStringLiteral("Folder")));
    QFile image(temp.filePath(QStringLiteral("photo.JPG")));
    QVERIFY(image.open(QIODevice::WriteOnly));
    image.close();
    QFile hidden(temp.filePath(QStringLiteral(".hidden")));
    QVERIFY(hidden.open(QIODevice::WriteOnly));
    hidden.close();

    DesktopFiles files;
    files.setPath(temp.path());
    QCOMPARE(files.entries().size(), 3);
    QCOMPARE(files.entries().first().toMap().value(QStringLiteral("name")).toString(),
             QStringLiteral("Folder"));
    QCOMPARE(files.entries().first().toMap().value(QStringLiteral("isDir")).toBool(), true);
    bool noteFile = false, photoImage = false;
    for (const QVariant &entry : files.entries()) {
        const QVariantMap row = entry.toMap();
        if (row.value(QStringLiteral("name")).toString() == QLatin1String("note.txt"))
            noteFile = row.value(QStringLiteral("kind")).toString() == QLatin1String("File");
        if (row.value(QStringLiteral("name")).toString() == QLatin1String("photo.JPG"))
            photoImage = row.value(QStringLiteral("kind")).toString() == QLatin1String("Image");
    }
    QVERIFY(noteFile);
    QVERIFY(photoImage);

    QSignalSpy spy(&files, &DesktopFiles::entriesChanged);
    QFile created(temp.filePath(QStringLiteral("new.txt")));
    QVERIFY(created.open(QIODevice::WriteOnly));
    created.close();
    QTRY_VERIFY_WITH_TIMEOUT(spy.count() >= 1, 2000);
    QCOMPARE(files.entries().size(), 4);
}

void TestDesktopFiles::fileActions()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    DesktopFiles files;
    files.setPath(temp.path());

    const QString folder = files.newFolder();
    QVERIFY(!folder.isEmpty());
    QVERIFY(QFileInfo::exists(folder));
    QVERIFY(files.newFolder().endsWith(QStringLiteral("untitled folder 2")));

    QFile first(temp.filePath(QStringLiteral("one.txt")));
    QVERIFY(first.open(QIODevice::WriteOnly));
    first.close();
    QFile second(temp.filePath(QStringLiteral("two.txt")));
    QVERIFY(second.open(QIODevice::WriteOnly));
    second.close();

    QVERIFY(files.rename(temp.filePath(QStringLiteral("one.txt")), QStringLiteral("renamed.txt")));
    QVERIFY(QFileInfo::exists(temp.filePath(QStringLiteral("renamed.txt"))));
    QVERIFY(!files.rename(temp.filePath(QStringLiteral("renamed.txt")),
                          QStringLiteral("two.txt")));

    QVERIFY(files.moveInto({temp.filePath(QStringLiteral("two.txt"))}, folder));
    QVERIFY(QFileInfo::exists(folder + QStringLiteral("/two.txt")));

    QVERIFY(files.combine(temp.filePath(QStringLiteral("renamed.txt")), folder));

    // Moving a symlink to a directory must move the link itself, not the target directory.
    const QString realDir = temp.filePath(QStringLiteral("real_dir"));
    QVERIFY(QDir().mkpath(realDir));
    QFile inside(realDir + QStringLiteral("/keep.txt"));
    QVERIFY(inside.open(QIODevice::WriteOnly));
    inside.write("stay");
    inside.close();
    const QString dirLink = temp.filePath(QStringLiteral("dir_link"));
    QVERIFY(QFile::link(realDir, dirLink));
    const QString movedLink = temp.filePath(QStringLiteral("moved_link"));
    QVERIFY(FileUtils::movePath(dirLink, movedLink));
    QVERIFY(QFileInfo(movedLink).isSymLink());
    QCOMPARE(QFileInfo(movedLink).symLinkTarget(), realDir);
    QVERIFY(QFileInfo::exists(realDir + QStringLiteral("/keep.txt")));
}

void TestDesktopFiles::atomicFileWriteAndNoFallback()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    AtomicFile writer;

    QVERIFY(!writer.write(QString(), QStringLiteral("nope")));

    const QString target = temp.filePath(QStringLiteral("sub/state.json"));
    QVERIFY(writer.write(target, QStringLiteral("{\"v\":1}\n")));
    {
        QFile f(target);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("{\"v\":1}\n"));
    }

    QVERIFY(writer.write(target, QStringLiteral("{\"v\":2}\n")));
    {
        QFile f(target);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("{\"v\":2}\n"));
    }

    if (::geteuid() != 0) {
        const QString roDir = temp.filePath(QStringLiteral("ro"));
        QVERIFY(QDir().mkpath(roDir));
        const QString roFile = roDir + QStringLiteral("/locked.json");
        {
            QFile f(roFile);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("original");
        }
        QVERIFY(QFile::setPermissions(roDir,
                                      QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        QVERIFY(!writer.write(roFile, QStringLiteral("overwritten")));
        QVERIFY(QFile::setPermissions(roDir,
                                      QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                          | QFileDevice::ExeOwner));
        QFile check(roFile);
        QVERIFY(check.open(QIODevice::ReadOnly));
        QCOMPARE(check.readAll(), QByteArray("original"));
    }
}

void TestDesktopFiles::movePathRejectsCollisionsAndSelfIntoChild()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString a = temp.filePath(QStringLiteral("a.txt"));
    const QString b = temp.filePath(QStringLiteral("b.txt"));
    {
        QFile fa(a);
        QVERIFY(fa.open(QIODevice::WriteOnly));
        fa.write("aaa");
        QFile fb(b);
        QVERIFY(fb.open(QIODevice::WriteOnly));
        fb.write("bbb");
    }
    QVERIFY(!FileUtils::movePath(a, b));
    {
        QFile fa(a);
        QVERIFY(fa.open(QIODevice::ReadOnly));
        QCOMPARE(fa.readAll(), QByteArray("aaa"));
        QFile fb(b);
        QVERIFY(fb.open(QIODevice::ReadOnly));
        QCOMPARE(fb.readAll(), QByteArray("bbb"));
    }

    const QString brokenLink = temp.filePath(QStringLiteral("dangling"));
    QVERIFY(QFile::link(temp.filePath(QStringLiteral("does-not-exist")), brokenLink));
    QVERIFY(!FileUtils::movePath(a, brokenLink));
    QVERIFY(QFileInfo::exists(a));

    const QString dir1 = temp.filePath(QStringLiteral("dir1"));
    const QString dir2 = temp.filePath(QStringLiteral("dir2"));
    QVERIFY(QDir().mkpath(dir1 + QStringLiteral("/child")));
    QVERIFY(QDir().mkpath(dir2));
    {
        QFile f(dir1 + QStringLiteral("/in1.txt"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("1");
    }
    QVERIFY(!FileUtils::movePath(dir1, dir2));
    QVERIFY(QFileInfo::exists(dir1 + QStringLiteral("/in1.txt")));
    QVERIFY(!QFileInfo::exists(dir2 + QStringLiteral("/in1.txt")));

    QVERIFY(!FileUtils::movePath(dir1, dir1 + QStringLiteral("/nested")));
    QVERIFY(!FileUtils::movePath(dir1, dir1 + QStringLiteral("/child/nested")));
    const QString dirLink = temp.filePath(QStringLiteral("link_to_dir1"));
    QVERIFY(QFile::link(dir1, dirLink));
    QVERIFY(!FileUtils::movePath(dir1, dirLink + QStringLiteral("/nested")));
    QVERIFY(QFileInfo::exists(dir1 + QStringLiteral("/in1.txt")));
}

void TestDesktopFiles::desktopFilesGuardsAndLaunch()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QTemporaryDir outside;
    QVERIFY(outside.isValid());

    const QString outsideFile = outside.filePath(QStringLiteral("secret.txt"));
    {
        QFile f(outsideFile);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("keep");
    }

    DesktopFiles unset;
    QVERIFY(unset.newFolder().isEmpty());
    QVERIFY(!unset.rename(outsideFile, QStringLiteral("x")));
    QVERIFY(!unset.combine(outsideFile, outsideFile));
    QVERIFY(!unset.moveInto({outsideFile}, temp.path()));

    DesktopFiles files;
    files.setPath(temp.path());
    const QString insideFile = temp.filePath(QStringLiteral("local.txt"));
    {
        QFile f(insideFile);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("ok");
    }
    const QString insideDir = temp.filePath(QStringLiteral("sub"));
    QVERIFY(QDir().mkpath(insideDir));
    const QString escapeLink = temp.filePath(QStringLiteral("escape_dir"));
    QVERIFY(QFile::link(outside.path(), escapeLink));

    QVERIFY(!files.rename(outsideFile, QStringLiteral("stolen.txt")));
    QVERIFY(!files.rename(insideFile, QStringLiteral("..")));
    QVERIFY(!files.rename(insideFile, QStringLiteral(".")));
    QVERIFY(!files.rename(insideFile, QStringLiteral("a/b")));
    QVERIFY(!files.combine(outsideFile, insideFile));
    QVERIFY(!files.combine(insideFile, insideFile));
    QVERIFY(!files.moveInto({outsideFile}, insideDir));
    QVERIFY(!files.moveInto({insideFile}, outside.path()));
    QVERIFY(!files.moveInto({insideFile}, escapeLink));
    QVERIFY(QFileInfo::exists(outsideFile));
    QVERIFY(QFileInfo::exists(insideFile));

    QCOMPARE(DesktopFiles::parseExec(QStringLiteral("app --flag \"hello world\" 'a b' %U %f %i %c %k 100%%")),
             (QStringList{QStringLiteral("app"), QStringLiteral("--flag"),
                          QStringLiteral("hello world"), QStringLiteral("a b"),
                          QStringLiteral("100%")}));
    QCOMPARE(DesktopFiles::parseExec(QStringLiteral("/usr/bin/foo --arg=\"a\\\"b\" --empty=\"\" ; $(id) %F")),
             (QStringList{QStringLiteral("/usr/bin/foo"), QStringLiteral("--arg=a\"b"),
                          QStringLiteral("--empty="), QStringLiteral(";"),
                          QStringLiteral("$(id)")}));
    QVERIFY(DesktopFiles::parseExec(QStringLiteral("%U %f")).isEmpty());

    QVERIFY(!files.launchDesktopFile(temp.filePath(QStringLiteral("missing.desktop"))));
    const QString noExec = temp.filePath(QStringLiteral("noexec.desktop"));
    {
        QFile f(noExec);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
        f.write("[Desktop Entry]\nType=Application\nName=Empty\n");
    }
    QVERIFY(!files.launchDesktopFile(noExec));

    const QString touchBin = QStandardPaths::findExecutable(QStringLiteral("touch"));
    if (!touchBin.isEmpty()) {
        const QString marker = temp.filePath(QStringLiteral("launched file; $(nope).ok"));
        const QString desktop = temp.filePath(QStringLiteral("run.desktop"));
        {
            QFile f(desktop);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            const QString content = QStringLiteral(
                "[Desktop Entry]\n"
                "Type=Application\n"
                "Name=TouchTest\n"
                "Exec=\"%1\" \"%2\" %U\n"
                "Terminal=false\n").arg(touchBin, marker);
            f.write(content.toUtf8());
        }
        QVERIFY(files.launchDesktopFile(desktop));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(marker), 5000);
    }
}

void TestDesktopFiles::duplicateAliasesAndLinkFolder()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QTemporaryDir outside;
    QVERIFY(outside.isValid());

    const QString outsideTarget = outside.filePath(QStringLiteral("projects"));
    QVERIFY(QDir().mkpath(outsideTarget));
    const QString outsideFile = outside.filePath(QStringLiteral("secret.txt"));
    {
        QFile f(outsideFile);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("nope");
    }

    DesktopFiles files;
    files.setPath(temp.path());

    const QString note = temp.filePath(QStringLiteral("note.txt"));
    {
        QFile f(note);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("hello");
    }
    const QString plain = temp.filePath(QStringLiteral("README"));
    {
        QFile f(plain);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("readme");
    }
    const QString folder = temp.filePath(QStringLiteral("Folder"));
    QVERIFY(QDir().mkpath(folder + QStringLiteral("/nested")));
    {
        QFile f(folder + QStringLiteral("/nested/item.txt"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("nested");
    }
    const QString sym = temp.filePath(QStringLiteral("sym.link"));
    QVERIFY(QFile::link(note, sym));

    QVERIFY(files.duplicate({note, plain, folder, sym}));
    QVERIFY(QFileInfo::exists(temp.filePath(QStringLiteral("note copy.txt"))));
    QVERIFY(QFileInfo::exists(temp.filePath(QStringLiteral("README copy"))));
    QVERIFY(QFileInfo::exists(temp.filePath(QStringLiteral("Folder copy/nested/item.txt"))));
    QVERIFY(QFileInfo(temp.filePath(QStringLiteral("sym copy.link"))).isSymLink());

    QVERIFY(files.duplicate({note}));
    QVERIFY(QFileInfo::exists(temp.filePath(QStringLiteral("note copy 2.txt"))));

    QVERIFY(!files.duplicate({outsideFile}));
    QVERIFY(!files.duplicate({}));

    QVERIFY(files.makeAliases({note}));
    QVERIFY(files.makeAliases({note}));
    const QString alias1 = temp.filePath(QStringLiteral("note.txt alias"));
    const QString alias2 = temp.filePath(QStringLiteral("note.txt alias 2"));
    QVERIFY(QFileInfo(alias1).isSymLink());
    QCOMPARE(QFileInfo(alias1).symLinkTarget(), QFileInfo(note).absoluteFilePath());
    QVERIFY(QFileInfo(alias2).isSymLink());
    QVERIFY(!files.makeAliases({outsideFile}));
    QVERIFY(!files.makeAliases({}));

    QVERIFY(files.linkFolder(outsideTarget + QStringLiteral("/")));
    QVERIFY(files.linkFolder(outsideTarget));
    const QString link1 = temp.filePath(QStringLiteral("projects"));
    const QString link2 = temp.filePath(QStringLiteral("projects 2"));
    QVERIFY(QFileInfo(link1).isSymLink());
    QCOMPARE(QFileInfo(link1).symLinkTarget(), outsideTarget);
    QVERIFY(QFileInfo(link2).isSymLink());
    QVERIFY(!files.linkFolder(outside.filePath(QStringLiteral("does-not-exist"))));
    QVERIFY(!files.linkFolder(QString()));
}

void TestDesktopFiles::trashFollowsSpec()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("XDG_DATA_HOME", temp.filePath(QStringLiteral("data")).toUtf8());
    QDir().mkpath(temp.filePath(QStringLiteral("data")));
    QFile source(temp.filePath(QStringLiteral("keep me.txt")));
    QVERIFY(source.open(QIODevice::WriteOnly));
    source.write("hello");
    source.close();

    Trash trash;
    QVERIFY(!trash.full());
    QVERIFY(trash.trash({temp.filePath(QStringLiteral("keep me.txt"))}));
    QVERIFY(!QFileInfo::exists(temp.filePath(QStringLiteral("keep me.txt"))));
    QVERIFY(QFileInfo::exists(temp.filePath(QStringLiteral("data/Trash/files/keep me.txt"))));
    QFile info(temp.filePath(QStringLiteral("data/Trash/info/keep me.txt.trashinfo")));
    QVERIFY(info.open(QIODevice::ReadOnly));
    const QByteArray record = info.readAll();
    QVERIFY(record.startsWith("[Trash Info]\nPath="));
    QVERIFY(record.contains("DeletionDate="));
    QVERIFY(record.contains("keep%20me.txt"));
    QVERIFY(trash.full());

    QVERIFY(trash.empty());
    QVERIFY(!trash.full());
    QSignalSpy watchSpy(&trash, &Trash::changed);
    QFile direct(temp.filePath(QStringLiteral("data/Trash/files/direct.txt")));
    QVERIFY(direct.open(QIODevice::WriteOnly));
    direct.close();
    QTRY_VERIFY_WITH_TIMEOUT(watchSpy.count() >= 1, 2000);
    QVERIFY(trash.full());
    QVERIFY(trash.empty());
    QVERIFY(!trash.full());
    QVERIFY(QDir(temp.filePath(QStringLiteral("data/Trash/files"))).exists());
    qunsetenv("XDG_DATA_HOME");
}

void TestDesktopFiles::trashTrailingSlashAndAtomicInfo()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("XDG_DATA_HOME", temp.filePath(QStringLiteral("data")).toUtf8());
    QDir().mkpath(temp.filePath(QStringLiteral("data")));

    const QString folder = temp.filePath(QStringLiteral("folder_slash"));
    QVERIFY(QDir().mkpath(folder));
    {
        QFile f(folder + QStringLiteral("/inside.txt"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("data");
    }

    Trash trash;
    QVERIFY(!trash.trash({QStringLiteral("/")}));
    QVERIFY(trash.trash({folder + QStringLiteral("///")}));
    QVERIFY(!QFileInfo::exists(folder));
    QVERIFY(QFileInfo::exists(temp.filePath(QStringLiteral("data/Trash/files/folder_slash/inside.txt"))));
    const QString folderInfo = temp.filePath(QStringLiteral("data/Trash/info/folder_slash.trashinfo"));
    QVERIFY(QFileInfo::exists(folderInfo));
    {
        QFile info(folderInfo);
        QVERIFY(info.open(QIODevice::ReadOnly));
        const QByteArray record = info.readAll();
        QVERIFY(record.contains("Path="));
        QVERIFY(record.contains("/folder_slash\n"));
    }

    const QString preInfoPath = temp.filePath(QStringLiteral("data/Trash/info/dup.txt.trashinfo"));
    {
        QFile pre(preInfoPath);
        QVERIFY(pre.open(QIODevice::WriteOnly));
        pre.write("[Trash Info]\nPath=/other/dup.txt\nDeletionDate=2025-01-01T00:00:00\n");
    }
    const QString dupFile = temp.filePath(QStringLiteral("dup.txt"));
    {
        QFile f(dupFile);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("dup");
    }
    QVERIFY(trash.trash({dupFile}));
    QVERIFY(QFileInfo::exists(temp.filePath(QStringLiteral("data/Trash/files/dup.txt.1"))));
    QVERIFY(QFileInfo::exists(temp.filePath(QStringLiteral("data/Trash/info/dup.txt.1.trashinfo"))));
    {
        QFile pre(preInfoPath);
        QVERIFY(pre.open(QIODevice::ReadOnly));
        QVERIFY(pre.readAll().contains("Path=/other/dup.txt"));
    }

    qunsetenv("XDG_DATA_HOME");
}

QTEST_MAIN(TestDesktopFiles)
#include "tst_desktop_files.moc"
