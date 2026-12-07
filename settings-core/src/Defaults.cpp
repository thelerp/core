#include "Defaults.h"

#include "EmbeddedData.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcDefaults, "settingscore.defaults")

namespace SettingsCore {

const Defaults &Defaults::instance()
{
    static const Defaults defaults;
    return defaults;
}

Defaults::Defaults()
{
    QJsonParseError error;
    const QByteArray bytes(Embedded::DefaultsJson);
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        qCCritical(lcDefaults) << "cannot parse embedded defaults.json:" << error.errorString();
        return;
    }

    const QJsonObject root = document.object();
    m_schemaVersion = root.value(QStringLiteral("schemaVersion")).toInt(1);
    const QJsonObject defaults = root.value(QStringLiteral("defaults")).toObject();
    for (auto it = defaults.begin(); it != defaults.end(); ++it)
        m_sections.insert(it.key(), it.value().toObject().toVariantMap());
}

int Defaults::schemaVersion() const
{
    return m_schemaVersion;
}

QStringList Defaults::sections() const
{
    return m_sections.keys();
}

bool Defaults::contains(const QString &section) const
{
    return m_sections.contains(section);
}

QVariantMap Defaults::section(const QString &section) const
{
    return m_sections.value(section).toMap();
}

} // namespace SettingsCore
