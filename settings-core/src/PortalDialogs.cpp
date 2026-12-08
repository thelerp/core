#include "PortalDialogs.h"

#include <QCoreApplication>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusObjectPath>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusServiceWatcher>
#include <QDir>
#include <QFile>
#include <QLoggingCategory>
#include <QTimer>
#include <QUrl>

Q_LOGGING_CATEGORY(lcPortalDialogs, "lerp.portal.dialogs", QtInfoMsg)

namespace {

constexpr auto kDefaultService = "org.freedesktop.portal.Desktop";
constexpr auto kPortalPath = "/org/freedesktop/portal/desktop";
constexpr auto kChooserIface = "org.freedesktop.portal.FileChooser";
constexpr auto kRequestIface = "org.freedesktop.portal.Request";
constexpr auto kResponseSignal = "Response";
constexpr int kOpenFileCallTimeoutMs = 5000;

QString portalServiceName()
{
    const QString override = qEnvironmentVariable("LERP_PORTAL_SERVICE");
    return override.isEmpty() ? QString::fromLatin1(kDefaultService) : override;
}

QString expectedRequestPath(const QDBusConnection &bus, const QString &token)
{
    QString sender = bus.baseService();
    if (sender.startsWith(QLatin1Char(':')))
        sender.remove(0, 1);
    sender.replace(QLatin1Char('.'), QLatin1Char('_'));
    if (sender.isEmpty())
        return {};
    return QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2").arg(sender, token);
}

QVariantMap unpackVariantMap(const QVariant &value)
{
    if (value.canConvert<QDBusArgument>()) {
        QVariantMap map;
        value.value<QDBusArgument>() >> map;
        return map;
    }
    return value.toMap();
}

QStringList unpackStringList(const QVariant &value)
{
    if (value.canConvert<QDBusArgument>()) {
        QStringList list;
        value.value<QDBusArgument>() >> list;
        return list;
    }
    return value.toStringList();
}

} // namespace

PortalDialogs::PortalDialogs(QObject *parent)
    : QObject(parent)
{
}

PortalDialogs::~PortalDialogs()
{
    const auto pending = m_pending;
    m_pending.clear();
    m_pathToId.clear();
    for (const PendingRequest &req : pending)
        unsubscribe(req);
}

QString PortalDialogs::localPathFromPortalResults(uint response, const QVariantMap &results,
                                                  bool *ok)
{
    if (ok)
        *ok = false;
    if (response != 0)
        return {};

    const QStringList uris = unpackStringList(results.value(QStringLiteral("uris")));
    if (uris.isEmpty())
        return {};

    const QString first = uris.first();
    const QUrl url(first);
    QString path;
    if (url.isLocalFile())
        path = url.toLocalFile();
    else if (first.startsWith(QLatin1Char('/')))
        path = first;

    if (path.isEmpty())
        return {};
    if (ok)
        *ok = true;
    return path;
}

int PortalDialogs::pickFolder(const QString &title, const QString &startDir)
{
    int id = ++m_nextId;
    if (id <= 0) {
        m_nextId = 1;
        id = 1;
    }

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        qCInfo(lcPortalDialogs) << "session bus unavailable for pickFolder";
        QTimer::singleShot(0, this, [this, id]() { emit folderPicked(id, {}, false); });
        return id;
    }

    const QString service = portalServiceName();
    ensureServiceWatcher(service);
    const QString token =
        QStringLiteral("lerp_pick_%1_%2").arg(QCoreApplication::applicationPid()).arg(id);
    const QString predictedPath = expectedRequestPath(bus, token);

    PendingRequest req;
    req.id = id;
    req.service = service;
    req.handlePath = predictedPath;
    m_pending.insert(id, req);

    if (!predictedPath.isEmpty()) {
        m_pathToId.insert(predictedPath, id);
        bus.connect(service, predictedPath, QString::fromLatin1(kRequestIface),
                    QString::fromLatin1(kResponseSignal), this,
                    SLOT(onRequestResponse(QDBusMessage)));
    }

    QVariantMap options;
    options.insert(QStringLiteral("directory"), true);
    options.insert(QStringLiteral("handle_token"), token);
    if (!startDir.isEmpty()) {
        QByteArray encoded = QFile::encodeName(QDir::cleanPath(startDir));
        if (!encoded.isEmpty()) {
            // xdg-desktop-portal requires a NUL-terminated byte array for current_folder.
            encoded.append('\0');
            options.insert(QStringLiteral("current_folder"), encoded);
        }
    }

    QDBusMessage call = QDBusMessage::createMethodCall(
        service, QString::fromLatin1(kPortalPath),
        QString::fromLatin1(kChooserIface), QStringLiteral("OpenFile"));
    call << QString() << title << options;

    auto *watcher =
        new QDBusPendingCallWatcher(bus.asyncCall(call, kOpenFileCallTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, id](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (!m_pending.contains(id))
                    return;

                if (reply.type() != QDBusMessage::ReplyMessage) {
                    qCInfo(lcPortalDialogs) << "FileChooser.OpenFile failed:"
                                            << reply.errorName() << reply.errorMessage();
                    finishRequest(id, {}, false);
                    return;
                }

                const QString actualPath =
                    reply.arguments().value(0).value<QDBusObjectPath>().path();
                if (actualPath.isEmpty()) {
                    finishRequest(id, {}, false);
                    return;
                }

                PendingRequest &current = m_pending[id];
                if (current.handlePath != actualPath) {
                    unsubscribe(current);
                    m_pathToId.remove(current.handlePath);
                    current.handlePath = actualPath;
                    m_pathToId.insert(actualPath, id);
                    QDBusConnection::sessionBus().connect(
                        current.service, actualPath, QString::fromLatin1(kRequestIface),
                        QString::fromLatin1(kResponseSignal), this,
                        SLOT(onRequestResponse(QDBusMessage)));
                }
            });

    return id;
}

void PortalDialogs::onRequestResponse(const QDBusMessage &message)
{
    const QString path = message.path();
    const auto it = m_pathToId.constFind(path);
    if (it == m_pathToId.constEnd())
        return;

    const int id = it.value();
    const QList<QVariant> args = message.arguments();
    bool uintOk = false;
    const uint response = args.value(0).toUInt(&uintOk);
    if (!uintOk) {
        finishRequest(id, {}, false);
        return;
    }

    const QVariantMap results = unpackVariantMap(args.value(1));
    bool pickedOk = false;
    const QString localPath = localPathFromPortalResults(response, results, &pickedOk);
    finishRequest(id, localPath, pickedOk);
}

void PortalDialogs::ensureServiceWatcher(const QString &service)
{
    if (service.isEmpty())
        return;
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;
    if (!m_serviceWatcher) {
        m_serviceWatcher = new QDBusServiceWatcher(
            service, bus, QDBusServiceWatcher::WatchForUnregistration, this);
        connect(m_serviceWatcher, &QDBusServiceWatcher::serviceUnregistered,
                this, &PortalDialogs::onPortalServiceUnregistered);
        return;
    }
    if (!m_serviceWatcher->watchedServices().contains(service))
        m_serviceWatcher->addWatchedService(service);
}

void PortalDialogs::onPortalServiceUnregistered(const QString &service)
{
    QList<int> orphanedIds;
    for (auto it = m_pending.cbegin(); it != m_pending.cend(); ++it) {
        if (it.value().service == service)
            orphanedIds.append(it.key());
    }
    for (int id : orphanedIds)
        finishRequest(id, {}, false);
}

void PortalDialogs::unsubscribe(const PendingRequest &req)
{
    if (req.handlePath.isEmpty())
        return;
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;
    bus.disconnect(req.service, req.handlePath, QString::fromLatin1(kRequestIface),
                   QString::fromLatin1(kResponseSignal), this,
                   SLOT(onRequestResponse(QDBusMessage)));
}

void PortalDialogs::finishRequest(int requestId, const QString &path, bool ok)
{
    if (!m_pending.contains(requestId))
        return;
    const PendingRequest req = m_pending.take(requestId);
    if (!req.handlePath.isEmpty() && m_pathToId.value(req.handlePath) == requestId)
        m_pathToId.remove(req.handlePath);
    unsubscribe(req);
    emit folderPicked(requestId, path, ok);
}
