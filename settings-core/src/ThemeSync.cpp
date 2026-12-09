#include "ThemeSync.h"
#include "GSettingsBridge.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QProcess>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QStringList>

Q_LOGGING_CATEGORY(lcThemeSync, "lerp.system.themesync", QtInfoMsg)

namespace {

QString xdgConfigHome()
{
    const QString env = qEnvironmentVariable("XDG_CONFIG_HOME");
    return env.isEmpty() ? (QDir::homePath() + QStringLiteral("/.config")) : env;
}

QString xdgDataHome()
{
    const QString env = qEnvironmentVariable("XDG_DATA_HOME");
    return env.isEmpty() ? (QDir::homePath() + QStringLiteral("/.local/share")) : env;
}

bool isSectionHeader(const QString &line, const QString &section)
{
    const QString trimmed = line.trimmed();
    return trimmed.size() == section.size() + 2
        && trimmed.startsWith(QLatin1Char('['))
        && trimmed.endsWith(QLatin1Char(']'))
        && QStringView(trimmed).mid(1, section.size()) == section;
}

QString matchedKeyName(const QString &line)
{
    const int eq = line.indexOf(QLatin1Char('='));
    if (eq <= 0)
        return {};
    const QString trimmedLeft = line.left(eq).trimmed();
    if (trimmedLeft.isEmpty() || trimmedLeft.startsWith(QLatin1Char('#'))
        || trimmedLeft.startsWith(QLatin1Char(';'))) {
        return {};
    }
    return trimmedLeft;
}

void runGsettings(const QString &executable, const QString &key, const QString &value)
{
    QProcess::startDetached(executable,
                            {QStringLiteral("set"),
                             QStringLiteral("org.gnome.desktop.interface"),
                             key,
                             value});
}

} // namespace

ThemeSync::ThemeSync(QObject *parent)
    : QObject(parent)
{
}

QString ThemeSync::resolveGtkTheme(bool dark, const QString &explicitTheme)
{
    if (!explicitTheme.isEmpty())
        return explicitTheme;

    const QString systemAdw = QStringLiteral("/usr/share/themes/adw-gtk3-dark");
    const QString userAdw = xdgDataHome() + QStringLiteral("/themes/adw-gtk3-dark");
    if (QFileInfo(systemAdw).isDir() || QFileInfo(userAdw).isDir())
        return dark ? QStringLiteral("adw-gtk3-dark") : QStringLiteral("adw-gtk3");
    return dark ? QStringLiteral("Adwaita-dark") : QStringLiteral("Adwaita");
}

bool ThemeSync::updateIniFile(const QString &filePath, const QString &section,
                              const QList<QPair<QString, QString>> &entries)
{
    if (filePath.isEmpty() || section.isEmpty())
        return false;
    if (entries.isEmpty())
        return true;

    const QString parentDir = QFileInfo(filePath).absolutePath();
    if (!QDir().mkpath(parentDir))
        return false;

    QStringList inputLines;
    QFile existing(filePath);
    if (existing.exists()) {
        if (!existing.open(QIODevice::ReadOnly))
            return false;
        const QString text = QString::fromUtf8(existing.readAll());
        inputLines = text.split(QLatin1Char('\n'));
        // Preserve lack of phantom empty line caused by trailing newline.
        if (!inputLines.isEmpty() && inputLines.last().isEmpty())
            inputLines.removeLast();
    }

    QHash<QString, QString> wanted;
    QStringList order;
    for (const auto &pair : entries) {
        if (!wanted.contains(pair.first))
            order.append(pair.first);
        wanted.insert(pair.first, pair.second);
    }

    QStringList outputLines;
    outputLines.reserve(inputLines.size() + order.size() + 2);

    bool inSection = false;
    bool seenSection = false;
    QSet<QString> writtenKeys;

    auto flushMissingKeys = [&]() {
        for (const QString &key : std::as_const(order)) {
            if (!writtenKeys.contains(key)) {
                outputLines.append(key + QLatin1Char('=') + wanted.value(key));
                writtenKeys.insert(key);
            }
        }
    };

    for (const QString &rawLine : std::as_const(inputLines)) {
        QString line = rawLine;
        if (line.endsWith(QLatin1Char('\r')))
            line.chop(1);

        if (isSectionHeader(line, section)) {
            inSection = true;
            seenSection = true;
            outputLines.append(line);
            continue;
        }
        if (line.startsWith(QLatin1Char('['))) {
            if (inSection)
                flushMissingKeys();
            inSection = false;
            outputLines.append(line);
            continue;
        }
        if (inSection) {
            const QString key = matchedKeyName(line);
            if (!key.isEmpty() && wanted.contains(key)) {
                if (!writtenKeys.contains(key)) {
                    outputLines.append(key + QLatin1Char('=') + wanted.value(key));
                    writtenKeys.insert(key);
                }
                continue;
            }
        }
        outputLines.append(line);
    }

    if (!seenSection) {
        outputLines.append(QLatin1Char('[') + section + QLatin1Char(']'));
        flushMissingKeys();
    } else if (inSection) {
        flushMissingKeys();
    }

    QByteArray payload;
    for (const QString &line : std::as_const(outputLines)) {
        payload.append(line.toUtf8());
        payload.append('\n');
    }

    QSaveFile out(filePath);
    out.setDirectWriteFallback(false);
    if (!out.open(QIODevice::WriteOnly)) {
        qCInfo(lcThemeSync) << "cannot open" << filePath << out.errorString();
        return false;
    }
    if (out.write(payload) != payload.size()) {
        out.cancelWriting();
        return false;
    }
    if (!out.commit()) {
        qCInfo(lcThemeSync) << "cannot commit" << filePath << out.errorString();
        return false;
    }
    return true;
}

bool ThemeSync::syncDesktopTheme(bool dark, const QString &gtkTheme,
                                 const QString &iconTheme, const QString &fontName)
{
    const QString cfg = xdgConfigHome();
    const QString effectiveIcon =
        (iconTheme == QLatin1String("hicolor")) ? QString() : iconTheme;
    const QString resolvedGtk = resolveGtkTheme(dark, gtkTheme);
    const QString darkFlag = dark ? QStringLiteral("1") : QStringLiteral("0");

    bool ok = true;

    QList<QPair<QString, QString>> gtk3Entries = {
        {QStringLiteral("gtk-application-prefer-dark-theme"), darkFlag},
    };
    QList<QPair<QString, QString>> gtk4Entries = {
        {QStringLiteral("gtk-application-prefer-dark-theme"), darkFlag},
    };
    if (!resolvedGtk.isEmpty())
        gtk3Entries.append({QStringLiteral("gtk-theme-name"), resolvedGtk});
    if (!effectiveIcon.isEmpty()) {
        gtk3Entries.append({QStringLiteral("gtk-icon-theme-name"), effectiveIcon});
        gtk4Entries.append({QStringLiteral("gtk-icon-theme-name"), effectiveIcon});
    }
    if (!fontName.isEmpty()) {
        gtk3Entries.append({QStringLiteral("gtk-font-name"), fontName});
        gtk4Entries.append({QStringLiteral("gtk-font-name"), fontName});
    }

    ok = updateIniFile(cfg + QStringLiteral("/gtk-3.0/settings.ini"),
                       QStringLiteral("Settings"), gtk3Entries) && ok;
    ok = updateIniFile(cfg + QStringLiteral("/gtk-4.0/settings.ini"),
                       QStringLiteral("Settings"), gtk4Entries) && ok;

    if (!effectiveIcon.isEmpty()) {
        const QList<QPair<QString, QString>> qtEntries = {
            {QStringLiteral("icon_theme"), effectiveIcon},
        };
        for (const QString &qt : {QStringLiteral("qt6ct"), QStringLiteral("qt5ct")}) {
            const QString confPath =
                cfg + QLatin1Char('/') + qt + QLatin1Char('/') + qt + QStringLiteral(".conf");
            if (QFileInfo::exists(confPath)) {
                ok = updateIniFile(confPath, QStringLiteral("Appearance"), qtEntries) && ok;
            }
        }
    }

    if (qEnvironmentVariableIntValue("LERP_SKIP_GSETTINGS") == 0) {
        const QString scheme =
            dark ? QStringLiteral("prefer-dark") : QStringLiteral("prefer-light");
        if (GSettingsBridge::isGioAvailable()) {
            const QString iface = QStringLiteral("org.gnome.desktop.interface");
            GSettingsBridge::writeKey(iface, QStringLiteral("color-scheme"), scheme);
            GSettingsBridge::writeKey(iface, QStringLiteral("gtk-theme"), resolvedGtk);
            if (!effectiveIcon.isEmpty())
                GSettingsBridge::writeKey(iface, QStringLiteral("icon-theme"), effectiveIcon);
            if (!fontName.isEmpty())
                GSettingsBridge::writeKey(iface, QStringLiteral("font-name"), fontName);
        } else {
            const QString gsettings = QStandardPaths::findExecutable(QStringLiteral("gsettings"));
            if (!gsettings.isEmpty()) {
                runGsettings(gsettings, QStringLiteral("color-scheme"), scheme);
                runGsettings(gsettings, QStringLiteral("gtk-theme"), resolvedGtk);
                if (!effectiveIcon.isEmpty())
                    runGsettings(gsettings, QStringLiteral("icon-theme"), effectiveIcon);
                if (!fontName.isEmpty())
                    runGsettings(gsettings, QStringLiteral("font-name"), fontName);
            }
        }
    }

    return ok;
}
