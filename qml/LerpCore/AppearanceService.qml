pragma Singleton

import QtQuick
import Quickshell
import LerpFiles
import LerpSystem

Scope {
    id: root

    readonly property string appearanceMode: (Settings.bar && Settings.bar.appearanceMode) ? String(Settings.bar.appearanceMode) : "dark"
    readonly property bool darkMode: !(Settings.bar && Settings.bar.darkMode === false)
    readonly property string iconStyle: (Settings.appearance && Settings.appearance.iconStyle) ? String(Settings.appearance.iconStyle) : "default"

    property bool _syncedOnce: false
    property bool _lastSyncedDark: true
    property string _lastSyncedIconStyle: ""

    onDarkModeChanged: {
        if (_syncedOnce && darkMode !== _lastSyncedDark)
            syncDesktopTheme(darkMode);
    }

    onIconStyleChanged: {
        if (_syncedOnce && iconStyle !== _lastSyncedIconStyle)
            syncDesktopTheme(darkMode);
    }

    function autoIsDark() {
        var h = new Date().getHours();
        return h < 7 || h >= 19;
    }

    function setAppearance(mode) {
        if (["light", "dark", "auto"].indexOf(mode) < 0) return;
        var dark = mode === "auto" ? autoIsDark() : mode === "dark";
        Settings.patch("bar", { darkMode: dark, appearanceMode: mode });
        syncDesktopTheme(dark);
    }

    function syncDesktopTheme(isDark, skipClearSync) {
        _lastSyncedDark = isDark;
        _lastSyncedIconStyle = iconStyle;
        var iconTheme = typeof IconCache.setThemeForStyle === "function"
            ? IconCache.setThemeForStyle(iconStyle, isDark)
            : IconCache.setThemeForDark(isDark);
        if (iconTheme === "hicolor") iconTheme = "";
        ThemeSync.syncDesktopTheme(isDark, "", iconTheme, "");
        if (!skipClearSync && (iconStyle === "clear" || iconStyle === "tinted") && typeof IconCache.ensureClearThemes === "function")
            IconCache.ensureClearThemes();
    }

    Connections {
        target: IconCache
        function onClearThemesSynced() {
            root.syncDesktopTheme(root.darkMode, true);
            if (typeof IconCache.refresh === "function")
                IconCache.refresh();
        }
    }

    function syncPortalScheme() {
        var scheme = PortalSettings.colorScheme;
        if (scheme === 2 && root.darkMode && root.appearanceMode !== "dark") {
            Settings.patch("bar", { darkMode: false });
            root.syncDesktopTheme(false);
            return true;
        }
        if (scheme === 1 && !root.darkMode && root.appearanceMode !== "light") {
            Settings.patch("bar", { darkMode: true });
            root.syncDesktopTheme(true);
            return true;
        }
        return false;
    }

    function syncInitial() {
        if (_syncedOnce || !Settings.ready) return;
        _syncedOnce = true;
        if (appearanceMode === "auto") {
            var autoDark = autoIsDark();
            if (autoDark !== darkMode) {
                setAppearance("auto");
                return;
            }
        }
        if (!syncPortalScheme()) syncDesktopTheme(darkMode);
    }

    Timer {
        interval: 60000
        repeat: true
        triggeredOnStart: true
        running: root.appearanceMode === "auto"
        onTriggered: {
            if (!Settings.ready) return;
            var d = root.autoIsDark();
            if (d !== root.darkMode) root.setAppearance("auto");
        }
    }

    Connections {
        target: PortalSettings
        function onColorSchemeChanged() { root.syncPortalScheme(); }
    }

    Connections {
        target: Settings
        function onReadyChanged() { root.syncInitial(); }
    }

    Component.onCompleted: root.syncInitial()
}
