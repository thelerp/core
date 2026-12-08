import QtQuick
import "plugins/ThemeTokens.js" as ThemeTokens

// Hosts the selected theme plugin. While it supplies valid tokens it owns the
// injected themeTarget properties; otherwise the startup snapshot is written back.
QtObject {
    id: root

    property QtObject themeTarget: null
    property var snapshot: ({})
    property bool themeActive: false
    property bool loadEnabled: false
    property string loadedUrl: ""

    // "" keeps the shell's own tokens even when theme plugins are enabled.
    // A stale selection falls back to the first enabled theme.
    property var descriptor: {
        Plugins.generation
        if (!Settings.ready)
            return null
        var requested = Plugins.themeSelection
        if (requested === "")
            return null
        var list = Plugins.themes || []
        for (var i = 0; i < list.length; i++) {
            if (list[i] && list[i].id === requested)
                return list[i]
        }
        return list.length > 0 ? list[0] : null
    }

    property PluginContext entryContext: PluginContext {
        pluginId: (root.descriptor && root.descriptor.id) || ""
        manifest: root.descriptor ? root.descriptor.manifest : null
        pluginDir: (root.descriptor && root.descriptor.dir) || ""
        _firstParty: root.descriptor ? root.descriptor.trusted === true : false
    }

    property Loader loader: Loader {
        id: loader
        active: root.descriptor !== null && root.loadEnabled
        source: root.descriptor
            ? Plugins.entryUrlWithRev(root.descriptor.id, root.descriptor.themeEntryUrl || "")
            : ""
        onLoaded: root.takeEntry()
        onStatusChanged: {
            if (loader.status === Loader.Error) {
                var pid = root.descriptor ? root.descriptor.id : "";
                console.log("[theme] " + (pid || "?") + " failed to load");
                if (pid !== "")
                    Plugins.reportLoadError(pid, String(source));
            }
        }
    }

    property Connections entrySignals: Connections {
        target: loader.item
        ignoreUnknownSignals: true
        function onPaletteChanged() {
            if (root.themeActive)
                root.apply()
        }
    }

    property Connections pluginSignals: Connections {
        target: Plugins
        function onGenerationChanged() { root.reload() }
    }

    function onThemeSettingsChanged() {
        if (!Settings.ready)
            return
        if (!root.themeActive)
            root.captureSnapshot()
        if (root.descriptor)
            root.reload()
    }

    property Connections settingsSignals: Connections {
        target: Settings
        ignoreUnknownSignals: true
        function onReadyChanged() { root.onThemeSettingsChanged() }
        function onAppearanceChanged() { root.onThemeSettingsChanged() }
        function onBarChanged() { root.onThemeSettingsChanged() }
        function onGlassChanged() { root.onThemeSettingsChanged() }
        function onTokensChanged() { root.onThemeSettingsChanged() }
    }

    function captureSnapshot() {
        if (!Settings.ready)
            return
        var bar = Settings.bar || {}
        var glass = Settings.glass || {}
        var tokens = Settings.tokens || {}
        var defaults = Settings.defaultTokens() || {}
        var snap = {
            accent: bar.accent || "#0a84ff",
            dark: bar.darkMode !== false,
            fontFamily: bar.fontFamily || "Inter",
            reduceMotion: bar.reduceMotion === true,
            reduceTransparency: glass.reduceTransparency === true
        }
        var objectTokens = ["space", "radius", "motion", "type"]
        for (var i = 0; i < objectTokens.length; i++) {
            var name = objectTokens[i]
            snap[name] = ThemeTokens.clone(tokens[name] || defaults[name])
        }
        root.snapshot = snap
    }

    // Keys missing from the snapshot are left alone; restore() can run before any capture.
    function writeSnapshot() {
        if (!root.themeTarget)
            return
        var snap = root.snapshot
        var keys = ["accent", "dark", "fontFamily", "space", "radius", "motion", "type",
            "reduceMotion", "reduceTransparency"]
        for (var i = 0; i < keys.length; i++) {
            var key = keys[i]
            if (snap[key] !== undefined)
                root.themeTarget[key] = ThemeTokens.clone(snap[key])
        }
    }

    function takeEntry() {
        root.loadedUrl = root.descriptor ? String(root.descriptor.themeEntryUrl || "") : ""
        var item = loader.item
        if (!item)
            return
        try {
            item.ctx = entryContext
        } catch (e) {
            console.log("[theme] " + (root.descriptor ? root.descriptor.id : "?") + " cannot take ctx:", e)
        }
        root.apply()
    }

    function apply() {
        if (!root.themeTarget || !root.descriptor || !loader.item || loader.status !== Loader.Ready)
            return false
        if (root.loadedUrl !== String(root.descriptor.themeEntryUrl || ""))
            return false
        var clean = ThemeTokens.normalize(loader.item.tokens)
        var names = ThemeTokens.names(clean)
        if (names.length === 0) {
            console.warn("[theme] " + (root.descriptor.id || "?") + " supplied no valid tokens; restoring")
            root.restore()
            return false
        }
        if (!root.themeActive)
            root.captureSnapshot()
        root.themeActive = true
        root.writeSnapshot()
        var merged = ThemeTokens.overlay(root.snapshot, clean)
        for (var i = 0; i < names.length; i++) {
            var key = names[i]
            root.themeTarget[key] = merged[key]
        }
        return true
    }

    function restore() {
        root.writeSnapshot()
        root.themeActive = false
    }

    // Unmount the entry first so a reload never keeps the stale one mounted.
    function reload() {
        root.loadEnabled = false
        root.loadedUrl = ""
        Qt.callLater(function () { root.loadEnabled = root.descriptor !== null })
    }

    onThemeTargetChanged: {
        if (root.themeTarget && root.descriptor && loader.status === Loader.Ready)
            root.apply()
    }

    onDescriptorChanged: {
        if (!root.descriptor) {
            root.loadEnabled = false
            if (root.themeActive)
                root.restore()
            return
        }
        root.reload()
    }

    Component.onCompleted: {
        if (Settings.ready)
            root.captureSnapshot()
        root.reload()
    }
}
