#pragma once

#include <QHash>
#include <QObject>
#include <QString>
#include <QtQml/qqmlregistration.h>

// LerpSystem.HyprlandRequest: synchronous and asynchronous requests to Hyprland's IPC socket.
class HyprlandRequest : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit HyprlandRequest(QObject *parent = nullptr);
    ~HyprlandRequest() override;

    // Deprecated for GUI-thread callers; prefer requestAsync(). Retained for tests.
    Q_INVOKABLE QString request(const QString &socketPath, const QString &command);
    Q_INVOKABLE int requestAsync(const QString &socketPath, const QString &command);
    Q_INVOKABLE void cancel(int requestId);

signals:
    void finished(int requestId, const QString &reply, bool ok);

private:
    struct PendingRequest;

    void completeAsync(int requestId, bool ok, const QString &reply);

    int m_nextId = 0;
    QHash<int, PendingRequest *> m_pending;
};
