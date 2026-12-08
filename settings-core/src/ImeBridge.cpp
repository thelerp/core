#include "ImeBridge.h"
#include "DBusHelpers.h"

#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusServiceWatcher>
#include <QLoggingCategory>
#include <QMetaType>
#include <QTimer>

Q_LOGGING_CATEGORY(lcImeBridge, "lerp.system.ime", QtInfoMsg)

namespace {

constexpr int kCallTimeoutMs = 2000;
constexpr int kStatusRefreshDebounceMs = 50;
constexpr auto kDefaultService = "org.fcitx.Fcitx5";
constexpr auto kControllerPath = "/controller";
constexpr auto kControllerInterface = "org.fcitx.Fcitx.Controller1";
constexpr auto kStatusNotifierPath = "/StatusNotifierItem";
constexpr auto kStatusNotifierInterface = "org.kde.StatusNotifierItem";

QString configuredServiceName()
{
    const QString override = qEnvironmentVariable("LERP_IME_SERVICE").trimmed();
    return override.isEmpty() ? QString::fromLatin1(kDefaultService) : override;
}

bool isServiceUnavailableError(const QDBusError &err)
{
    const QDBusError::ErrorType type = err.type();
    return type == QDBusError::ServiceUnknown
        || type == QDBusError::Disconnected
        || err.name() == QLatin1String("org.freedesktop.DBus.Error.NameHasNoOwner");
}

} // namespace

ImeBridge::ImeBridge(QObject *parent)
    : QObject(parent)
{
}

ImeBridge::~ImeBridge()
{
    if (!m_started || m_service.isEmpty())
        return;

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;

    bus.disconnect(m_service, QString::fromLatin1(kControllerPath),
                   QString::fromLatin1(kControllerInterface), QStringLiteral("CurrentIM"),
                   this, SLOT(onCurrentImSignal(QDBusMessage)));
    bus.disconnect(m_service, QString::fromLatin1(kControllerPath),
                   QString::fromLatin1(kControllerInterface), QStringLiteral("InputMethodGroupsChanged"),
                   this, SLOT(onInputMethodGroupsChanged(QDBusMessage)));
    bus.disconnect(m_service, QString::fromLatin1(kStatusNotifierPath),
                   QString::fromLatin1(kStatusNotifierInterface), QStringLiteral("NewIcon"),
                   this, SLOT(onStatusNotifierChanged(QDBusMessage)));
    bus.disconnect(m_service, QString::fromLatin1(kStatusNotifierPath),
                   QString::fromLatin1(kStatusNotifierInterface), QStringLiteral("NewToolTip"),
                   this, SLOT(onStatusNotifierChanged(QDBusMessage)));
}

bool ImeBridge::isValidImName(const QString &im)
{
    if (im.isEmpty() || im.size() > 128)
        return false;
    if (LerpDBus::hasControlChars(im))
        return false;
    return !im.trimmed().isEmpty();
}

QString ImeBridge::resolvedService() const
{
    return (m_started && !m_service.isEmpty()) ? m_service : configuredServiceName();
}

void ImeBridge::setAvailable(bool available)
{
    if (m_available == available)
        return;
    m_available = available;
    emit availableChanged();
}

void ImeBridge::setCurrentImValue(const QString &im)
{
    if (m_currentIm == im)
        return;
    m_currentIm = im;
    emit currentImChanged();
}

void ImeBridge::start()
{
    if (m_started)
        return;

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        qCInfo(lcImeBridge) << "session bus is not available";
        setAvailable(false);
        setCurrentImValue({});
        return;
    }

    m_started = true;
    m_service = configuredServiceName();

    m_watcher = new QDBusServiceWatcher(
        m_service, bus,
        QDBusServiceWatcher::WatchForRegistration | QDBusServiceWatcher::WatchForUnregistration,
        this);
    connect(m_watcher, &QDBusServiceWatcher::serviceRegistered,
            this, &ImeBridge::onServiceRegistered);
    connect(m_watcher, &QDBusServiceWatcher::serviceUnregistered,
            this, &ImeBridge::onServiceUnregistered);

    if (!m_statusRefreshTimer) {
        m_statusRefreshTimer = new QTimer(this);
        m_statusRefreshTimer->setSingleShot(true);
        m_statusRefreshTimer->setInterval(kStatusRefreshDebounceMs);
        connect(m_statusRefreshTimer, &QTimer::timeout, this, &ImeBridge::refresh);
    }

    bus.connect(m_service, QString::fromLatin1(kControllerPath),
                QString::fromLatin1(kControllerInterface), QStringLiteral("CurrentIM"),
                this, SLOT(onCurrentImSignal(QDBusMessage)));
    bus.connect(m_service, QString::fromLatin1(kControllerPath),
                QString::fromLatin1(kControllerInterface), QStringLiteral("InputMethodGroupsChanged"),
                this, SLOT(onInputMethodGroupsChanged(QDBusMessage)));
    bus.connect(m_service, QString::fromLatin1(kStatusNotifierPath),
                QString::fromLatin1(kStatusNotifierInterface), QStringLiteral("NewIcon"),
                this, SLOT(onStatusNotifierChanged(QDBusMessage)));
    bus.connect(m_service, QString::fromLatin1(kStatusNotifierPath),
                QString::fromLatin1(kStatusNotifierInterface), QStringLiteral("NewToolTip"),
                this, SLOT(onStatusNotifierChanged(QDBusMessage)));

    refresh();
}

void ImeBridge::refresh()
{
    if (!m_started) {
        start();
        return;
    }

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        ++m_refreshSeq;
        setAvailable(false);
        setCurrentImValue({});
        return;
    }

    const quint64 seq = ++m_refreshSeq;
    QDBusMessage msg = QDBusMessage::createMethodCall(
        resolvedService(),
        QString::fromLatin1(kControllerPath),
        QString::fromLatin1(kControllerInterface),
        QStringLiteral("CurrentInputMethod"));

    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg, kCallTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, seq](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                if (seq != m_refreshSeq)
                    return;

                const QDBusMessage reply = w->reply();
                if (reply.type() != QDBusMessage::ReplyMessage) {
                    const QDBusError err(reply);
                    qCInfo(lcImeBridge) << "CurrentInputMethod failed:"
                                        << LerpDBus::formatError(err);
                    setAvailable(false);
                    setCurrentImValue({});
                    return;
                }

                QString im;
                if (!reply.arguments().isEmpty()) {
                    const QVariant val = LerpDBus::unwrapVariant(reply.arguments().at(0));
                    im = val.toString().trimmed();
                }
                setAvailable(true);
                setCurrentImValue(im);
            });
}

void ImeBridge::toggle()
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;

    QDBusMessage msg = QDBusMessage::createMethodCall(
        resolvedService(),
        QString::fromLatin1(kControllerPath),
        QString::fromLatin1(kControllerInterface),
        QStringLiteral("Toggle"));

    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg, kCallTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() != QDBusMessage::ReplyMessage) {
                    const QDBusError err(reply);
                    qCInfo(lcImeBridge) << "Toggle failed:" << LerpDBus::formatError(err);
                    if (isServiceUnavailableError(err)) {
                        ++m_refreshSeq;
                        setAvailable(false);
                        setCurrentImValue({});
                    }
                    return;
                }
                refresh();
            });
}

void ImeBridge::setCurrentIm(const QString &im)
{
    if (!isValidImName(im))
        return;

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;

    QDBusMessage msg = QDBusMessage::createMethodCall(
        resolvedService(),
        QString::fromLatin1(kControllerPath),
        QString::fromLatin1(kControllerInterface),
        QStringLiteral("SetCurrentIM"));
    msg << im;

    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg, kCallTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() != QDBusMessage::ReplyMessage) {
                    const QDBusError err(reply);
                    qCInfo(lcImeBridge) << "SetCurrentIM failed:" << LerpDBus::formatError(err);
                    if (isServiceUnavailableError(err)) {
                        ++m_refreshSeq;
                        setAvailable(false);
                        setCurrentImValue({});
                    }
                    return;
                }
                refresh();
            });
}

void ImeBridge::onServiceRegistered(const QString &service)
{
    if (service != m_service)
        return;
    refresh();
}

void ImeBridge::onServiceUnregistered(const QString &service)
{
    if (service != m_service)
        return;
    if (m_statusRefreshTimer)
        m_statusRefreshTimer->stop();
    ++m_refreshSeq;
    setAvailable(false);
    setCurrentImValue({});
}

void ImeBridge::onCurrentImSignal(const QDBusMessage &message)
{
    const QList<QVariant> args = message.arguments();
    int idx = -1;
    if (args.size() >= 3)
        idx = 1;
    else if (args.size() == 1)
        idx = 0;

    if (idx >= 0) {
        const QVariant val = LerpDBus::unwrapVariant(args.at(idx));
        if (val.typeId() == QMetaType::QString) {
            ++m_refreshSeq;
            setAvailable(true);
            setCurrentImValue(val.toString().trimmed());
            return;
        }
    }
    refresh();
}

void ImeBridge::onInputMethodGroupsChanged(const QDBusMessage &message)
{
    Q_UNUSED(message);
    refresh();
}

void ImeBridge::onStatusNotifierChanged(const QDBusMessage &message)
{
    Q_UNUSED(message);
    if (m_statusRefreshTimer)
        m_statusRefreshTimer->start();
    else
        refresh();
}
