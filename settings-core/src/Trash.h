#pragma once

#include <QObject>
#include <QStringList>
#include <QtQml/qqmlregistration.h>

class QFileSystemWatcher;
class QTimer;

// LerpFiles.Trash: freedesktop home trash ($XDG_DATA_HOME/Trash/{files,info}).
class Trash : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(bool full READ full NOTIFY changed)

public:
    explicit Trash(QObject *parent = nullptr);

    bool full() const { return m_full; }

    Q_INVOKABLE void refresh();
    Q_INVOKABLE bool trash(const QStringList &paths);
    Q_INVOKABLE bool empty();

signals:
    void changed();

private:
    void update();
    QString reserveInfo(const QString &base, const QString &source);

    QFileSystemWatcher *m_watcher = nullptr;
    QTimer *m_debounce = nullptr;
    QString m_root;
    QString m_files;
    QString m_info;
    bool m_full = false;
};
