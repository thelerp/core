#include "PortalSettings.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusVariant>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcPortalSettings, "lerp.portal.settings", QtInfoMsg)

namespace {

constexpr auto kService = "org.freedesktop.portal.Desktop";
constexpr auto kPath = "/org/freedesktop/portal/desktop";
constexpr auto kInterface = "org.freedesktop.portal.Settings";
constexpr auto kNameSpace = "org.freedesktop.appearance";
constexpr auto kKey = "color-scheme";

} // namespace

PortalSettings::PortalSettings(QObject *parent)
    : QObject(parent)
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        qCInfo(lcPortalSettings) << "session bus is not available";
        return;
    }
    const bool connected = bus.connect(QString::fromLatin1(kService), QString::fromLatin1(kPath),
                                       QString::fromLatin1(kInterface),
                                       QStringLiteral("SettingChanged"), this,
                                       SLOT(settingChanged(QString, QString, QDBusVariant)));
    if (!connected)
        qCInfo(lcPortalSettings) << "settings portal is not available";
    readInitial();
}

int PortalSettings::schemeFromVariant(const QVariant &value)
{
    QVariant inner = value;
    // Unwrap nested QDBusVariant layers; some portals send a plain uint.
    for (int i = 0; i < 3 && inner.userType() == qMetaTypeId<QDBusVariant>(); ++i)
        inner = inner.value<QDBusVariant>().variant();
    bool ok = false;
    const uint scheme = inner.toUInt(&ok);
    return (ok && scheme <= 2) ? int(scheme) : -1;
}

void PortalSettings::readInitial()
{
    QDBusMessage message = QDBusMessage::createMethodCall(
        QString::fromLatin1(kService), QString::fromLatin1(kPath),
        QString::fromLatin1(kInterface), QStringLiteral("ReadOne"));
    message << QString::fromLatin1(kNameSpace) << QString::fromLatin1(kKey);
    auto *watcher = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(message, 1000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() != QDBusMessage::ReplyMessage) {
                    qCInfo(lcPortalSettings) << "ReadOne failed:" << reply.errorMessage();
                    return;
                }
                const int scheme = schemeFromVariant(reply.arguments().value(0));
                if (scheme < 0)
                    return;
                const bool wasAvailable = m_available;
                m_available = true;
                if (m_colorScheme != scheme) {
                    m_colorScheme = scheme;
                    emit colorSchemeChanged();
                }
                if (!wasAvailable)
                    emit availableChanged();
            });
}

void PortalSettings::settingChanged(const QString &nameSpace, const QString &key,
                                    const QDBusVariant &value)
{
    if (nameSpace != QLatin1String(kNameSpace) || key != QLatin1String(kKey))
        return;
    const int scheme = schemeFromVariant(value.variant());
    if (scheme < 0)
        return;
    if (!m_available) {
        m_available = true;
        emit availableChanged();
    }
    if (m_colorScheme == scheme)
        return;
    m_colorScheme = scheme;
    emit colorSchemeChanged();
}
