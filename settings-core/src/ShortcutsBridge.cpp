#include "ShortcutsBridge.h"
#include "DBusHelpers.h"
#include "HyprIpcHelpers.h"
#include "PosixHelpers.h"

#include <QDateTime>
#include <QDir>
#include <QFileDevice>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QMap>
#include <QStringList>
#include <QVariantMap>

#include <utility>

namespace {

constexpr qsizetype kMaxShortcutsJsonBytes = 512 * 1024;

struct BuiltinShortcut {
    QString id;
    QString category;
    QString title;
    QString defaultChord;
    QString lua;
    bool defaultEnabled = true;
};

struct ShortcutOverride {
    bool hasChord = false;
    QString chord;
    bool hasEnabled = false;
    bool enabled = true;
};

struct CustomShortcut {
    QString id;
    QString title;
    QString chord;
    QString command;
    bool enabled = true;
};

struct ShortcutState {
    QMap<QString, ShortcutOverride> overrides;
    QList<CustomShortcut> custom;
};

QString lerpConfigDir()
{
    return LerpPosix::xdgDir("XDG_CONFIG_HOME", QStringLiteral(".config"))
        + QStringLiteral("/lerp");
}

QString stateJsonPath()
{
    return lerpConfigDir() + QStringLiteral("/shortcuts.json");
}

QString luaStr(const QString &s)
{
    QString sanitized;
    sanitized.reserve(s.size());
    for (const QChar c : s) {
        const ushort u = c.unicode();
        if (u == '\n' || u == '\t')
            sanitized.append(QLatin1Char(' '));
        else if (u >= 0x20 && u != 0x7f)
            sanitized.append(c);
    }
    return QLatin1Char('"') + LerpHypr::luaEscape(sanitized) + QLatin1Char('"');
}

QString shSingleQuote(const QString &s)
{
    QString out = s;
    out.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
    return QLatin1Char('\'') + out + QLatin1Char('\'');
}

QString luaUnbind(const QString &chord)
{
    return QStringLiteral("pcall(hl.unbind, %1)").arg(luaStr(chord));
}

QString luaBind(const QString &chord, const QString &luaAction)
{
    return QStringLiteral("hl.bind(%1, %2)").arg(luaStr(chord), luaAction);
}

QString luaExecCmd(const QString &cmd)
{
    return QStringLiteral("hl.dsp.exec_cmd(%1)").arg(luaStr(cmd));
}

QString cfgSh(const QString &rel, const QString &args = QString())
{
    static const QString kXdgCfg = QStringLiteral(
        "(os.getenv(\"XDG_CONFIG_HOME\") or ((os.getenv(\"HOME\") or \"\") .. \"/.config\"))");
    const QString tail = args.isEmpty() ? QString() : (QLatin1Char(' ') + args);
    return QStringLiteral("hl.dsp.exec_cmd(\"sh '\" .. %1 .. \"/%2'%3\")")
        .arg(kXdgCfg, rel, tail);
}

QString assetSh(const QString &name, const QString &args,
                const QString &assetsDir, const QString &dataHome)
{
    static const QString kXdgData = QStringLiteral(
        "(os.getenv(\"XDG_DATA_HOME\") or ((os.getenv(\"HOME\") or \"\") .. \"/.local/share\"))");
    const QString tail = args.isEmpty() ? QString() : (QLatin1Char(' ') + args);

    const QString installedAssets = dataHome + QStringLiteral("/lerp/qml/LerpCore/assets");
    if (!assetsDir.isEmpty() && !LerpDBus::hasControlChars(assetsDir)
        && QDir::isAbsolutePath(assetsDir) && !LerpPosix::hasParentTraversalSegment(assetsDir)) {
        const QString cand = QDir::cleanPath(assetsDir) + QLatin1Char('/') + name;
        if (QFileInfo(cand).isFile()) {
            const QString canonHere = QFileInfo(assetsDir).canonicalFilePath();
            const QString canonInst = QFileInfo(installedAssets).canonicalFilePath();
            if (canonHere.isEmpty() || canonHere != canonInst)
                return luaExecCmd(QStringLiteral("sh ") + shSingleQuote(cand) + tail);
        }
    }
    return QStringLiteral("hl.dsp.exec_cmd(\"sh '\" .. %1 .. \"/lerp/qml/LerpCore/assets/%2'%3\")")
        .arg(kXdgData, name, tail);
}

QList<BuiltinShortcut> buildBuiltins(const QString &assetsDir, const QString &dataHome)
{
    static const QString kXdgBin = QStringLiteral(
        "(os.getenv(\"XDG_BIN_HOME\") or ((os.getenv(\"HOME\") or \"\") .. \"/.local/bin\"))");

    QList<BuiltinShortcut> list;
    list.reserve(33);
    auto add = [&](const char *id, const char *cat, const char *title,
                   const char *chord, const QString &lua, bool defEn = true) {
        list.append({
            QString::fromLatin1(id),
            QString::fromLatin1(cat),
            QString::fromLatin1(title),
            QString::fromLatin1(chord),
            lua,
            defEn,
        });
    };

    add("win.menubar", "Dock", "Show / Hide Menu Bar", "SUPER + SHIFT + B",
        QStringLiteral("hl.dsp.global(\"lerp:bar-toggle\")"));
    add("win.titlebars", "Dock", "Show / Hide Title Bars", "SUPER + SHIFT + W",
        QStringLiteral("hl.dsp.exec_cmd(\"sh '\" .. %1 .. \"/hypr-titlebars'\")").arg(kXdgBin));
    add("shell.wallpapers", "Dock", "Open Wallpaper Picker", "CTRL + ALT + W",
        QStringLiteral("hl.dsp.global(\"lerp:wallpapers\")"));

    add("disp.bright_down", "Display", "Decrease display brightness", "XF86MonBrightnessDown",
        QStringLiteral("hl.dsp.global(\"lerp:hardware-brightness-down\")"));
    add("disp.bright_up", "Display", "Increase display brightness", "XF86MonBrightnessUp",
        QStringLiteral("hl.dsp.global(\"lerp:hardware-brightness-up\")"));

    add("shell.switcher_next", "Mission Control", "Switch to Next App", "ALT + TAB",
        QStringLiteral("hl.dsp.global(\"lerp:switcher-next\")"));
    add("shell.switcher_prev", "Mission Control", "Switch to Previous App", "ALT + SHIFT + TAB",
        QStringLiteral("hl.dsp.global(\"lerp:switcher-prev\")"));
    for (int i = 1; i <= 5; ++i) {
        list.append({
            QStringLiteral("ws.%1").arg(i),
            QStringLiteral("Mission Control"),
            QStringLiteral("Switch to Desktop %1").arg(i),
            QStringLiteral("SUPER + %1").arg(i),
            QStringLiteral("hl.dsp.focus({ workspace = %1 })").arg(i),
            true,
        });
    }
    add("ws.special", "Mission Control", "Toggle Scratchpad Desktop", "SUPER + S",
        QStringLiteral("hl.dsp.workspace.toggle_special(\"magic\")"));
    add("ws.move_special", "Mission Control", "Move Window to Scratchpad", "SUPER + SHIFT + S",
        QStringLiteral("hl.dsp.window.move({ workspace = \"special:magic\" })"));

    add("win.close", "Windows", "Close Window", "SUPER + W",
        QStringLiteral("hl.dsp.window.close()"));
    add("win.close_alt", "Windows", "Close Window (Alternate)", "SUPER + Q",
        QStringLiteral("hl.dsp.window.close()"));
    add("win.float", "Windows", "Toggle Floating Window", "SUPER + CTRL + T",
        QStringLiteral("hl.dsp.window.float({ action = \"toggle\" })"));
    add("win.workspace_mode", "Windows", "Toggle Workspace Tiling", "SUPER + T",
        QStringLiteral("hl.dsp.exec_cmd(\"hyprctl eval 'hl.lerp.decor.toggle_workspace_mode()'\")"));
    add("win.split", "Windows", "Toggle Split Direction", "SUPER + J",
        QStringLiteral("hl.dsp.layout(\"togglesplit\")"));

    add("app.terminal", "Keyboard", "Open Terminal", "SUPER + Return",
        QStringLiteral("hl.dsp.exec_cmd(\"sh -c 'for t in ${LERP_TERMINAL:-} kitty foot alacritty wezterm ghostty konsole; do [ -n \\\"$t\\\" ] && command -v \\\"$t\\\" >/dev/null 2>&1 && exec \\\"$t\\\"; done'\")"));
    add("app.files", "Keyboard", "Open File Manager", "SUPER + E",
        QStringLiteral("hl.dsp.exec_cmd(\"sh -c 'xdg-open \\\"$HOME\\\"'\")"));
    add("app.browser", "Keyboard", "Open Browser", "SUPER + B",
        QStringLiteral("hl.dsp.exec_cmd(\"sh -c 'for b in zen-browser zen firefox chromium google-chrome-stable brave; do command -v \\\"$b\\\" >/dev/null 2>&1 && exec \\\"$b\\\"; done'\")"));
    add("app.settings", "Keyboard", "Open System Settings", "SUPER + comma",
        QStringLiteral("hl.dsp.global(\"lerp:settings\")"));
    add("shell.lock", "Keyboard", "Lock Screen", "SUPER + L",
        cfgSh(QStringLiteral("quickshell/LerpLock/lock-via-ipc.sh")));

    add("shot.region", "Screenshots", "Copy picture of selected area to the clipboard", "PRINT",
        QStringLiteral("hl.dsp.global(\"lerp:screenshot-region\")"));
    add("shot.screen", "Screenshots", "Save picture of screen as a file", "SHIFT + PRINT",
        QStringLiteral("hl.dsp.exec_cmd(\"sh -c 'grim \\\"${XDG_PICTURES_DIR:-$HOME/Pictures}/Screenshot-$(date +%Y%m%d-%H%M%S).png\\\"'\")"),
        false);

    add("shell.spotlight", "Spotlight", "Show Spotlight search", "SUPER + Space",
        QStringLiteral("hl.dsp.global(\"lerp:spotlight\")"));
    add("shell.clipboard", "Spotlight", "Show Clipboard history", "SUPER + V",
        QStringLiteral("hl.dsp.global(\"lerp:clipboard\")"));
    add("shell.emoji", "Spotlight", "Show Emoji & Symbols", "SUPER + period",
        QStringLiteral("hl.dsp.global(\"lerp:emoji\")"));

    add("a11y.invert", "Accessibility", "Invert colours", "CTRL + ALT + SUPER + 8",
        assetSh(QStringLiteral("a11y-hypr.sh"), QStringLiteral("invert-toggle"), assetsDir, dataHome), false);
    add("a11y.zoom_toggle", "Accessibility", "Turn zoom on or off", "ALT + SUPER + 8",
        assetSh(QStringLiteral("a11y-hypr.sh"), QStringLiteral("zoom-toggle"), assetsDir, dataHome), false);
    add("a11y.zoom_in", "Accessibility", "Zoom in", "ALT + SUPER + equal",
        assetSh(QStringLiteral("a11y-hypr.sh"), QStringLiteral("zoom-step 0.5"), assetsDir, dataHome), false);
    add("a11y.zoom_out", "Accessibility", "Zoom out", "ALT + SUPER + minus",
        assetSh(QStringLiteral("a11y-hypr.sh"), QStringLiteral("zoom-step -0.5"), assetsDir, dataHome), false);

    return list;
}

QList<BuiltinShortcut> buildBuiltins()
{
    return buildBuiltins(
        qEnvironmentVariable("LERP_ASSETS_DIR"),
        LerpPosix::xdgDir("XDG_DATA_HOME", QStringLiteral(".local/share")));
}

ShortcutState loadState(const QString &jsonPath)
{
    ShortcutState st;
    const auto raw =
        LerpPosix::readFileBoundedNoFollow(jsonPath, kMaxShortcutsJsonBytes + 1, true);
    if (!raw.has_value() || raw->size() > kMaxShortcutsJsonBytes)
        return st;

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(*raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return st;
    const QJsonObject root = doc.object();

    const QJsonObject ovObj = root.value(QStringLiteral("overrides")).toObject();
    for (auto it = ovObj.constBegin(); it != ovObj.constEnd(); ++it) {
        if (!it.value().isObject())
            continue;
        const QJsonObject o = it.value().toObject();
        ShortcutOverride ov;
        if (o.contains(QStringLiteral("chord"))) {
            ov.hasChord = true;
            ov.chord = o.value(QStringLiteral("chord")).toString();
        }
        if (o.contains(QStringLiteral("enabled"))) {
            ov.hasEnabled = true;
            ov.enabled = o.value(QStringLiteral("enabled")).toBool(true);
        }
        st.overrides.insert(it.key(), ov);
    }

    for (const QJsonValue &v : root.value(QStringLiteral("custom")).toArray()) {
        if (!v.isObject())
            continue;
        const QJsonObject c = v.toObject();
        st.custom.append({
            c.value(QStringLiteral("id")).toString(),
            c.value(QStringLiteral("title")).toString(QStringLiteral("Custom Shortcut")),
            c.value(QStringLiteral("chord")).toString(),
            c.value(QStringLiteral("command")).toString(),
            c.value(QStringLiteral("enabled")).toBool(true),
        });
    }
    return st;
}

ShortcutState loadState()
{
    return loadState(stateJsonPath());
}

bool writeStateAndLua(const ShortcutState &state, const QList<BuiltinShortcut> &builtins)
{
    constexpr QFileDevice::Permissions kMode0600 =
        QFileDevice::ReadOwner | QFileDevice::WriteOwner;
    constexpr QFileDevice::Permissions kMode0644 =
        kMode0600 | QFileDevice::ReadGroup | QFileDevice::ReadOther;

    QJsonObject ovObj;
    for (auto it = state.overrides.constBegin(); it != state.overrides.constEnd(); ++it) {
        QJsonObject o;
        if (it->hasChord)
            o.insert(QStringLiteral("chord"), it->chord);
        if (it->hasEnabled)
            o.insert(QStringLiteral("enabled"), it->enabled);
        ovObj.insert(it.key(), o);
    }

    QJsonArray cuArr;
    for (const CustomShortcut &c : state.custom) {
        cuArr.append(QJsonObject{
            {QStringLiteral("id"), c.id},
            {QStringLiteral("title"), c.title},
            {QStringLiteral("chord"), c.chord},
            {QStringLiteral("command"), c.command},
            {QStringLiteral("enabled"), c.enabled},
        });
    }

    const QJsonObject root{
        {QStringLiteral("overrides"), ovObj},
        {QStringLiteral("custom"), cuArr},
    };
    const QString dir = lerpConfigDir();
    if (!LerpPosix::writeAtomicFile(dir + QStringLiteral("/shortcuts.json"),
                                    QJsonDocument(root).toJson(QJsonDocument::Indented),
                                    0700, kMode0600)) {
        return false;
    }

    QStringList lines = {
        QStringLiteral("-- Generated by Lerp Settings -> Keyboard -> Keyboard Shortcuts."),
        QStringLiteral("-- Do not edit by hand; changes here are managed via shortcuts.json."),
    };
    for (const BuiltinShortcut &b : builtins) {
        const auto it = state.overrides.constFind(b.id);
        if (it == state.overrides.constEnd())
            continue;
        const bool enabled = it->hasEnabled ? it->enabled : b.defaultEnabled;
        const QString chord = (it->hasChord ? it->chord : b.defaultChord).trimmed();
        if (chord != b.defaultChord || !enabled)
            lines.append(luaUnbind(b.defaultChord));
        if (enabled && !chord.isEmpty()) {
            lines.append(luaUnbind(chord));
            lines.append(luaBind(chord, b.lua));
        }
    }
    for (const CustomShortcut &c : state.custom) {
        const QString chord = c.chord.trimmed();
        const QString cmd = c.command.trimmed();
        if (c.enabled && !chord.isEmpty() && !cmd.isEmpty()) {
            lines.append(luaUnbind(chord));
            lines.append(luaBind(chord, luaExecCmd(cmd)));
        }
    }
    return LerpPosix::writeAtomicFile(dir + QStringLiteral("/shortcuts.lua"),
                                      (lines.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8(),
                                      0700, kMode0644);
}

void rebindLive(const QString &oldChord,
                const QString &newChord,
                const QString &luaAction,
                bool enabled)
{
    QStringList live;
    if (!oldChord.isEmpty())
        live.append(luaUnbind(oldChord));
    if (enabled && !newChord.isEmpty() && !luaAction.isEmpty()) {
        live.append(luaUnbind(newChord));
        live.append(luaBind(newChord, luaAction));
    }
    (void)LerpHypr::eval(live.join(QStringLiteral("; ")));
}

QVariantList buildList(const ShortcutState &state, const QList<BuiltinShortcut> &builtins)
{
    QVariantList arr;
    arr.reserve(builtins.size() + state.custom.size());

    for (const BuiltinShortcut &b : builtins) {
        const auto it = state.overrides.constFind(b.id);
        const bool hasOv = (it != state.overrides.constEnd());
        const bool enabled = (hasOv && it->hasEnabled) ? it->enabled : b.defaultEnabled;
        const QString chord = ((hasOv && it->hasChord) ? it->chord : b.defaultChord).trimmed();

        arr.append(QVariantMap{
            {QStringLiteral("id"), b.id},
            {QStringLiteral("category"), b.category},
            {QStringLiteral("title"), b.title},
            {QStringLiteral("action"), b.title},
            {QStringLiteral("defaultChord"), b.defaultChord},
            {QStringLiteral("chord"), chord},
            {QStringLiteral("enabled"), enabled},
            {QStringLiteral("modified"), (chord != b.defaultChord) || (enabled != b.defaultEnabled)},
            {QStringLiteral("custom"), false},
            {QStringLiteral("command"), QString()},
        });
    }

    for (const CustomShortcut &c : state.custom) {
        const QString cid = c.id.trimmed();
        if (cid.isEmpty())
            continue;
        QString title = c.title.trimmed();
        if (title.isEmpty())
            title = QStringLiteral("Custom Shortcut");
        const QString chord = c.chord.trimmed();

        arr.append(QVariantMap{
            {QStringLiteral("id"), cid},
            {QStringLiteral("category"), QStringLiteral("App Shortcuts")},
            {QStringLiteral("title"), title},
            {QStringLiteral("action"), title},
            {QStringLiteral("defaultChord"), chord},
            {QStringLiteral("chord"), chord},
            {QStringLiteral("enabled"), c.enabled},
            {QStringLiteral("modified"), false},
            {QStringLiteral("custom"), true},
            {QStringLiteral("command"), c.command.trimmed()},
        });
    }
    return arr;
}

QMap<QString, int> buildBuiltinIndex(const QList<BuiltinShortcut> &builtins)
{
    QMap<QString, int> idx;
    for (int i = 0; i < builtins.size(); ++i)
        idx.insert(builtins.at(i).id, i);
    return idx;
}

struct ShortcutsContext
{
    QString jsonPath;
    QString assetsDir;
    QString dataHome;
};

ShortcutsContext captureShortcutsContext()
{
    return {
        stateJsonPath(),
        qEnvironmentVariable("LERP_ASSETS_DIR"),
        LerpPosix::xdgDir("XDG_DATA_HOME", QStringLiteral(".local/share")),
    };
}

QVariantList buildShortcutsList(const ShortcutsContext &ctx)
{
    const QList<BuiltinShortcut> builtins = buildBuiltins(ctx.assetsDir, ctx.dataHome);
    const ShortcutState state = loadState(ctx.jsonPath);
    return buildList(state, builtins);
}

} // namespace

ShortcutsBridge::ShortcutsBridge(QObject *parent)
    : QObject(parent)
{
}

void ShortcutsBridge::cancelPending()
{
    m_async.cancelAll();
}

QVariantList ShortcutsBridge::list() const
{
    return buildShortcutsList(captureShortcutsContext());
}

void ShortcutsBridge::refreshList()
{
    const ShortcutsContext ctx = captureShortcutsContext();
    m_async.run(
        QStringLiteral("list"),
        [ctx]() { return buildShortcutsList(ctx); },
        [this](QVariantList shortcuts) { emit listReady(shortcuts); });
}

QVariantList ShortcutsBridge::setShortcut(const QString &id, const QString &chord, bool enabled)
{
    const QList<BuiltinShortcut> builtins = buildBuiltins();
    ShortcutState state = loadState();

    if (id.trimmed().isEmpty() || LerpDBus::hasControlChars(id)
        || LerpDBus::hasControlChars(chord)) {
        emit errorOccurred(QStringLiteral("Invalid shortcut id or key chord."));
        return buildList(state, builtins);
    }

    const QString newChord = chord.trimmed();
    const QMap<QString, int> builtinIdx = buildBuiltinIndex(builtins);
    const auto bit = builtinIdx.constFind(id);

    if (bit != builtinIdx.constEnd()) {
        const BuiltinShortcut &b = builtins.at(bit.value());
        const auto prevIt = state.overrides.constFind(id);
        const QString oldChord = (prevIt != state.overrides.constEnd() && prevIt->hasChord)
            ? prevIt->chord.trimmed()
            : b.defaultChord;
        if (newChord == b.defaultChord && enabled == b.defaultEnabled)
            state.overrides.remove(id);
        else
            state.overrides.insert(id, {true, newChord, true, enabled});
        if (!writeStateAndLua(state, builtins)) {
            emit errorOccurred(QStringLiteral("Failed to write shortcuts configuration."));
            return buildList(loadState(), builtins);
        }
        rebindLive(oldChord, newChord, b.lua, enabled);
        emit shortcutsChanged();
        return buildList(state, builtins);
    }

    for (CustomShortcut &c : state.custom) {
        if (c.id == id) {
            const QString oldChord = c.chord.trimmed();
            c.chord = newChord;
            c.enabled = enabled;
            if (!writeStateAndLua(state, builtins)) {
                emit errorOccurred(QStringLiteral("Failed to write shortcuts configuration."));
                return buildList(loadState(), builtins);
            }
            const QString trimmedCmd = c.command.trimmed();
            rebindLive(oldChord, newChord,
                       trimmedCmd.isEmpty() ? QString() : luaExecCmd(trimmedCmd),
                       enabled);
            emit shortcutsChanged();
            return buildList(state, builtins);
        }
    }

    emit errorOccurred(QStringLiteral("Unknown shortcut id."));
    return buildList(state, builtins);
}

QVariantList ShortcutsBridge::addCustom(const QString &title, const QString &chord,
                                        const QString &command)
{
    const QList<BuiltinShortcut> builtins = buildBuiltins();
    ShortcutState state = loadState();

    if (LerpDBus::hasControlChars(title) || LerpDBus::hasControlChars(chord)
        || LerpDBus::hasControlChars(command)) {
        emit errorOccurred(QStringLiteral("Shortcut fields must not contain control characters."));
        return buildList(state, builtins);
    }

    const QString trimmedTitle = title.trimmed();
    const QString trimmedChord = chord.trimmed();
    const QString trimmedCmd = command.trimmed();
    if (trimmedTitle.isEmpty() || trimmedCmd.isEmpty()) {
        emit errorOccurred(QStringLiteral("Shortcut title and command are required."));
        return buildList(state, builtins);
    }

    qint64 idNum = QDateTime::currentMSecsSinceEpoch();
    auto idExists = [&state](const QString &candidate) {
        for (const CustomShortcut &c : std::as_const(state.custom)) {
            if (c.id == candidate)
                return true;
        }
        return false;
    };
    QString newId = QStringLiteral("custom.%1").arg(idNum);
    while (idExists(newId))
        newId = QStringLiteral("custom.%1").arg(++idNum);

    state.custom.append({
        newId,
        trimmedTitle,
        trimmedChord,
        trimmedCmd,
        true,
    });
    if (!writeStateAndLua(state, builtins)) {
        emit errorOccurred(QStringLiteral("Failed to write shortcuts configuration."));
        return buildList(loadState(), builtins);
    }
    rebindLive(QString(), trimmedChord, luaExecCmd(trimmedCmd), true);
    emit shortcutsChanged();
    return buildList(state, builtins);
}

QVariantList ShortcutsBridge::removeCustom(const QString &id)
{
    const QList<BuiltinShortcut> builtins = buildBuiltins();
    ShortcutState state = loadState();

    if (id.trimmed().isEmpty() || LerpDBus::hasControlChars(id)) {
        emit errorOccurred(QStringLiteral("Invalid shortcut id."));
        return buildList(state, builtins);
    }

    QList<CustomShortcut> kept;
    kept.reserve(state.custom.size());
    QStringList removedChords;
    bool removed = false;
    for (const CustomShortcut &c : std::as_const(state.custom)) {
        if (c.id == id) {
            removed = true;
            const QString ch = c.chord.trimmed();
            if (!ch.isEmpty())
                removedChords.append(ch);
        } else {
            kept.append(c);
        }
    }

    if (!removed)
        return buildList(state, builtins);

    state.custom = std::move(kept);
    if (!writeStateAndLua(state, builtins)) {
        emit errorOccurred(QStringLiteral("Failed to write shortcuts configuration."));
        return buildList(loadState(), builtins);
    }
    if (!removedChords.isEmpty()) {
        QStringList live;
        live.reserve(removedChords.size());
        for (const QString &ch : std::as_const(removedChords))
            live.append(luaUnbind(ch));
        (void)LerpHypr::eval(live.join(QStringLiteral("; ")));
    }
    emit shortcutsChanged();
    return buildList(state, builtins);
}

QVariantList ShortcutsBridge::restoreDefaults()
{
    const QList<BuiltinShortcut> builtins = buildBuiltins();
    ShortcutState state = loadState();
    const QMap<QString, int> builtinIdx = buildBuiltinIndex(builtins);

    QStringList live;
    for (auto it = state.overrides.constBegin(); it != state.overrides.constEnd(); ++it) {
        const auto bit = builtinIdx.constFind(it.key());
        if (bit == builtinIdx.constEnd())
            continue;
        const BuiltinShortcut &b = builtins.at(bit.value());
        const QString oldChord = (it->hasChord ? it->chord : b.defaultChord).trimmed();
        if (!oldChord.isEmpty() && oldChord != b.defaultChord)
            live.append(luaUnbind(oldChord));
        live.append(luaUnbind(b.defaultChord));
        if (b.defaultEnabled)
            live.append(luaBind(b.defaultChord, b.lua));
    }

    state.overrides.clear();
    if (!writeStateAndLua(state, builtins)) {
        emit errorOccurred(QStringLiteral("Failed to write shortcuts configuration."));
        return buildList(loadState(), builtins);
    }
    (void)LerpHypr::eval(live.join(QStringLiteral("; ")));
    emit shortcutsChanged();
    return buildList(state, builtins);
}
