#include "HyprlandRequest.h"

#include <QElapsedTimer>
#include <QLocalSocket>
#include <QLoggingCategory>
#include <QTimer>

Q_LOGGING_CATEGORY(lcHyprlandRequest, "lerp.hyprland.request", QtInfoMsg)

namespace {
constexpr int kAsyncTimeoutMs = 8000;
} // namespace

struct HyprlandRequest::PendingRequest
{
    QLocalSocket *socket = nullptr;
    QTimer *timeout = nullptr;
    QByteArray buffer;
    bool connected = false;
};

HyprlandRequest::HyprlandRequest(QObject *parent)
    : QObject(parent)
{
}

HyprlandRequest::~HyprlandRequest()
{
    const auto pending = m_pending;
    m_pending.clear();
    for (PendingRequest *req : pending) {
        if (req->timeout)
            req->timeout->stop();
        if (req->socket) {
            req->socket->disconnect(this);
            req->socket->abort();
            delete req->socket;
        }
        delete req;
    }
}

QString HyprlandRequest::request(const QString &socketPath, const QString &command)
{
    if (socketPath.isEmpty()) {
        qCInfo(lcHyprlandRequest) << "Hyprland IPC socket path is empty";
        return {};
    }

    QLocalSocket socket;
    socket.connectToServer(socketPath);
    if (!socket.waitForConnected(1000)) {
        qCInfo(lcHyprlandRequest) << "cannot connect to" << socketPath << socket.errorString();
        return {};
    }

    socket.write(command.toUtf8());
    if (!socket.waitForBytesWritten(1000)) {
        qCInfo(lcHyprlandRequest) << "cannot write to" << socketPath << socket.errorString();
        return {};
    }

    QByteArray data;
    QElapsedTimer elapsed;
    elapsed.start();
    while (elapsed.elapsed() < 2000) {
        if (socket.bytesAvailable() > 0)
            data += socket.readAll();
        if (socket.state() == QLocalSocket::UnconnectedState)
            break;
        socket.waitForReadyRead(50);
    }
    if (socket.bytesAvailable() > 0)
        data += socket.readAll();

    if (data.isEmpty() && socket.state() != QLocalSocket::UnconnectedState) {
        qCInfo(lcHyprlandRequest) << "no reply from" << socketPath;
        return {};
    }
    socket.disconnectFromServer();

    return QString::fromUtf8(data).trimmed();
}

int HyprlandRequest::requestAsync(const QString &socketPath, const QString &command)
{
    int id = ++m_nextId;
    if (id <= 0) {
        m_nextId = 1;
        id = 1;
    }

    if (socketPath.isEmpty()) {
        qCInfo(lcHyprlandRequest) << "Hyprland IPC socket path is empty";
        auto *req = new PendingRequest;
        m_pending.insert(id, req);
        QTimer::singleShot(0, this, [this, id]() { completeAsync(id, false, {}); });
        return id;
    }

    auto *req = new PendingRequest;
    req->socket = new QLocalSocket(this);
    req->timeout = new QTimer(req->socket);
    req->timeout->setSingleShot(true);
    m_pending.insert(id, req);

    const QByteArray payload = command.toUtf8();
    connect(req->socket, &QLocalSocket::connected, this, [this, id, payload]() {
        PendingRequest *current = m_pending.value(id);
        if (!current)
            return;
        current->connected = true;
        if (current->socket->write(payload) < 0)
            completeAsync(id, false, {});
    });

    connect(req->socket, &QLocalSocket::readyRead, this, [this, id]() {
        if (PendingRequest *current = m_pending.value(id))
            current->buffer += current->socket->readAll();
    });

    connect(req->socket, &QLocalSocket::disconnected, this, [this, id]() {
        PendingRequest *current = m_pending.value(id);
        if (!current)
            return;
        if (current->socket->bytesAvailable() > 0)
            current->buffer += current->socket->readAll();
        const bool ok = current->connected;
        const QString reply = ok ? QString::fromUtf8(current->buffer).trimmed() : QString();
        completeAsync(id, ok, reply);
    });

    connect(req->socket, &QLocalSocket::errorOccurred, this,
            [this, id, socketPath](QLocalSocket::LocalSocketError error) {
                PendingRequest *current = m_pending.value(id);
                if (!current)
                    return;
                if (error == QLocalSocket::PeerClosedError) {
                    if (current->socket->bytesAvailable() > 0)
                        current->buffer += current->socket->readAll();
                    const bool ok = current->connected;
                    const QString reply = ok ? QString::fromUtf8(current->buffer).trimmed() : QString();
                    completeAsync(id, ok, reply);
                    return;
                }
                qCInfo(lcHyprlandRequest) << "async IPC failed for" << socketPath
                                          << current->socket->errorString();
                completeAsync(id, false, {});
            });

    connect(req->timeout, &QTimer::timeout, this, [this, id, socketPath]() {
        PendingRequest *current = m_pending.value(id);
        if (!current)
            return;
        qCInfo(lcHyprlandRequest) << "async IPC timed out for" << socketPath;
        completeAsync(id, false, {});
    });

    req->timeout->start(kAsyncTimeoutMs);
    // Defer connect so immediate socket errors never emit finished() before requestAsync() returns.
    QTimer::singleShot(0, this, [this, id, socketPath]() {
        PendingRequest *current = m_pending.value(id);
        if (!current || !current->socket)
            return;
        current->socket->connectToServer(socketPath);
    });
    return id;
}

void HyprlandRequest::cancel(int requestId)
{
    PendingRequest *req = m_pending.take(requestId);
    if (!req)
        return;
    if (req->timeout)
        req->timeout->stop();
    if (req->socket) {
        req->socket->disconnect(this);
        req->socket->abort();
        req->socket->deleteLater();
    }
    delete req;
}

void HyprlandRequest::completeAsync(int requestId, bool ok, const QString &reply)
{
    PendingRequest *req = m_pending.take(requestId);
    if (!req)
        return;
    if (req->timeout)
        req->timeout->stop();
    if (req->socket) {
        req->socket->disconnect(this);
        if (req->socket->state() != QLocalSocket::UnconnectedState)
            req->socket->abort();
        req->socket->deleteLater();
    }
    delete req;
    emit finished(requestId, reply, ok);
}
