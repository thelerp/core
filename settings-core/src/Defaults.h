#pragma once

#include <QString>
#include <QStringList>
#include <QVariantMap>

namespace SettingsCore {

// Embedded defaults from qml/LerpCore/settings/schema/defaults.json.
class Defaults
{
public:
    static const Defaults &instance();

    int schemaVersion() const;
    QStringList sections() const;
    bool contains(const QString &section) const;
    QVariantMap section(const QString &section) const;

private:
    Defaults();

    QVariantMap m_sections;
    int m_schemaVersion = 1;
};

} // namespace SettingsCore
