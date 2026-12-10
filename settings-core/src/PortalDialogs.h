#pragma once

#include <QDBusMessage>
#include <QHash>
#include <QObject>
#include <QString>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

class QDBusServiceWatcher;

// LerpSystem.PortalDialogs: async xdg-desktop-portal FileChooser folder picker.
class PortalDialogs : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit PortalDialogs(QObject *parent = nullptr);
    ~PortalDialogs() override;

    Q_INVOKABLE int pickFolder(const QString &title, const QString &startDir = QString());
    Q_INVOKABLE bool openPath(const QString &path);
    Q_INVOKABLE bool openFolder(const QString &dir);

    static QString localPathFromPortalResults(uint response, const QVariantMap &results,
                                              bool *ok = nullptr);
    static bool isNonTerminalDesktopEntry(const QString &desktopFilePath,
                                          bool requireFileManager = false);
    static bool isTrustedDesktopFile(const QString &desktopFilePath);

signals:
    void folderPicked(int requestId, const QString &path, bool ok);

private slots:
    void onRequestResponse(const QDBusMessage &message);
    void onPortalServiceUnregistered(const QString &service);

private:
    struct PendingRequest
    {
        int id = 0;
        QString service;
        QString handlePath;
    };

    void ensureServiceWatcher(const QString &service);
    void unsubscribe(const PendingRequest &req);
    void finishRequest(int requestId, const QString &path, bool ok);

    int m_nextId = 0;
    QDBusServiceWatcher *m_serviceWatcher = nullptr;
    QHash<int, PendingRequest> m_pending;
    QHash<QString, int> m_pathToId;
};
