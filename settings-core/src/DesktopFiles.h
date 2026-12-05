#pragma once

#include <QObject>
#include <QStringList>
#include <QVariantList>
#include <QtQml/qqmlregistration.h>

class QFileSystemWatcher;
class QTimer;

// LerpFiles.DesktopFiles: watched direct children of the desktop folder and
// basic file operations.
class DesktopFiles : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString path READ path WRITE setPath NOTIFY pathChanged)
    Q_PROPERTY(QVariantList entries READ entries NOTIFY entriesChanged)

public:
    explicit DesktopFiles(QObject *parent = nullptr);

    QString path() const { return m_path; }
    void setPath(const QString &path);
    QVariantList entries() const { return m_entries; }

    Q_INVOKABLE void refresh();
    Q_INVOKABLE QString newFolder();
    Q_INVOKABLE bool rename(const QString &oldPath, const QString &name);
    Q_INVOKABLE bool combine(const QString &first, const QString &second);
    Q_INVOKABLE bool moveInto(const QStringList &paths, const QString &folder);
    Q_INVOKABLE bool duplicate(const QStringList &paths);
    Q_INVOKABLE bool makeAliases(const QStringList &paths);
    Q_INVOKABLE bool linkFolder(const QString &srcPath);
    Q_INVOKABLE QString desktopIcon(const QString &path) const;
    Q_INVOKABLE bool launchDesktopFile(const QString &path) const;

    static QStringList parseExec(const QString &exec);

signals:
    void pathChanged();
    void entriesChanged();

private:
    void scan();
    void watch();
    QString uniqueName(const QString &base) const;
    bool isContained(const QString &candidate) const;

    QFileSystemWatcher *m_watcher = nullptr;
    QTimer *m_debounce = nullptr;
    QString m_path;
    QVariantList m_entries;
};
