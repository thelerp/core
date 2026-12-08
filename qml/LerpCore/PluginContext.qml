import QtQuick
import Quickshell
import Quickshell.Io

// Per-plugin context (`ctx`): settings, runtime state, cross-surface store, i18n, and surfaces.
// QML plugins run in-process as trusted native extensions (protected by safe-mode crash recovery
// and error circuit breakers, not OS sandboxing); only first-party entries receive `host`.
QtObject {
    id: ctx

    property string pluginId: ""
    property var manifest: null
    property string pluginDir: ""
    property var host: null
    property bool live: true
    property var surface: ({
        kind: "",
        location: "",
        orientation: "horizontal",
        thickness: 0,
        screen: "",
        instanceId: ""
    })
    property bool _firstParty: false
    property bool _notifyWarned: false
    property string _heldPluginId: ""
    property bool _destroyed: false
    property var _settings: null
    property var _state: null
    property var _anchorItem: null
    property var _anchorScreen: null
    property bool _trActive: false
    property var _trEn: ({})
    property var _trLang: ({})
    property int trGeneration: 0

    readonly property bool firstParty: _firstParty
    readonly property int sharedGeneration: (typeof Plugins !== "undefined" && typeof Plugins.sharedGeneration === "number")
        ? Plugins.sharedGeneration : 0
    readonly property string localeCode: {
        var envFn = (typeof Quickshell !== "undefined" && typeof Quickshell.env === "function") ? Quickshell.env : null;
        var raw = envFn ? String(envFn("LC_MESSAGES") || envFn("LANG") || "en") : "en";
        var code = raw.split(".")[0].split("@")[0].split("_")[0].toLowerCase();
        return code || "en";
    }
    // Declarative API-surface hints gating ctx.system/ctx.notify, not a security boundary.
    readonly property var capabilities: {
        var declared = ctx.manifest && Array.isArray(ctx.manifest.capabilities) ? ctx.manifest.capabilities : [];
        return Object.freeze(declared.slice());
    }
    readonly property var settingDefaults: {
        var value = ctx.manifest && ctx.manifest.settings ? ctx.manifest.settings.defaults : null;
        return value && typeof value === "object" && !Array.isArray(value) ? value : ({});
    }
    readonly property var settings: ctx._settings
    readonly property var state: ctx._state
    readonly property var theme: {
        var bar = Settings.generation >= 0 ? Settings.bar : null;
        var glass = Settings.glass;
        return {
            dark: bar ? bar.darkMode !== false : true,
            accent: bar && typeof bar.accent === "string" && bar.accent !== "" ? bar.accent : "#0A84FF",
            fontFamily: bar && typeof bar.fontFamily === "string" && bar.fontFamily !== "" ? bar.fontFamily : "Inter",
            reduceMotion: !!(bar && bar.reduceMotion === true),
            highContrast: !!(bar && bar.highContrast === true),
            reduceTransparency: !!(glass && glass.reduceTransparency === true)
        };
    }
    readonly property var system: {
        return {
            audio: ctx.can("audio") ? {
                volume: Number(AudioService.volume || 0),
                muted: AudioService.muted === true
            } : null,
            network: ctx.can("network") ? {
                wifiOn: NetworkService.wifiOn === true,
                connected: NetworkService.ethernetUp === true || NetworkService.activeWifi !== null || String(NetworkService.wifiSsid || "") !== "",
                ssid: String(NetworkService.wifiSsid || "")
            } : null,
            bluetooth: ctx.can("bluetooth") ? {
                powered: BluetoothService.on === true
            } : null,
            capture: ctx.can("capture") ? {
                recording: PrivacyService.recording === true,
                recSecs: Number(PrivacyService.recSecs || 0)
            } : null
        };
    }

    function _refreshSettings() {
        if (ctx._destroyed || ctx.pluginId === "") {
            ctx._settings = null;
            ctx._state = null;
            return;
        }
        ctx._settings = Plugins.settingsFor(ctx.pluginId, ctx.settingDefaults);
        ctx._state = (typeof Plugins.stateFor === "function") ? Plugins.stateFor(ctx.pluginId) : null;
    }

    function _syncHold() {
        var nextId = ctx._destroyed ? "" : String(ctx.pluginId || "");
        if (ctx._heldPluginId === nextId)
            return;
        var prevId = ctx._heldPluginId;
        ctx._heldPluginId = nextId;
        var registry = Plugins.settingsRegistry;
        if (nextId !== "" && registry && typeof registry.acquire === "function")
            registry.acquire(nextId, ctx.settingDefaults);
        if (prevId !== "" && registry && typeof registry.releaseHolder === "function")
            registry.releaseHolder(prevId);
        var stateReg = Plugins.stateRegistry;
        if (nextId !== "" && stateReg && typeof stateReg.acquire === "function")
            stateReg.acquire(nextId);
        if (prevId !== "" && stateReg && typeof stateReg.releaseHolder === "function")
            stateReg.releaseHolder(prevId);
    }

    property Connections _registrySignals: Connections {
        target: Plugins.settingsRegistry || null
        ignoreUnknownSignals: true
        function onRevisionChanged() { ctx._refreshSettings(); }
    }

    property Connections _stateRegistrySignals: Connections {
        target: Plugins.stateRegistry || null
        ignoreUnknownSignals: true
        function onRevisionChanged() { ctx._refreshSettings(); }
    }

    readonly property FileView _trEnFile: FileView {
        path: ctx._trActive && ctx.pluginDir !== "" ? (ctx.pluginDir + "/translations/en.json") : ""
        printErrors: false
        onLoaded: {
            try {
                var parsed = JSON.parse(text());
                if (parsed && typeof parsed === "object" && !Array.isArray(parsed))
                    ctx._trEn = parsed;
            } catch (e) {}
            ctx.trGeneration++;
        }
    }

    readonly property FileView _trLangFile: FileView {
        path: ctx._trActive && ctx.pluginDir !== "" && ctx.localeCode !== "en"
            ? (ctx.pluginDir + "/translations/" + ctx.localeCode + ".json") : ""
        printErrors: false
        onLoaded: {
            try {
                var parsed = JSON.parse(text());
                if (parsed && typeof parsed === "object" && !Array.isArray(parsed))
                    ctx._trLang = parsed;
            } catch (e) {}
            ctx.trGeneration++;
        }
    }

    onPluginIdChanged: {
        ctx._syncHold();
        ctx._refreshSettings();
    }
    onSettingDefaultsChanged: ctx._refreshSettings()
    Component.onCompleted: {
        ctx._syncHold();
        ctx._refreshSettings();
    }
    Component.onDestruction: {
        ctx._destroyed = true;
        ctx._syncHold();
        ctx._settings = null;
        ctx._state = null;
    }

    function can(name) {
        return ctx.capabilities.indexOf(name) >= 0;
    }

    function log(message) {
        console.log("[plugin " + ctx.pluginId + "]", message);
    }

    function notify(title, body) {
        if (!ctx.can("notifications")) {
            if (!ctx._notifyWarned) {
                ctx._notifyWarned = true;
                console.warn("[plugin " + ctx.pluginId + "] notify() needs the notifications capability");
            }
            return;
        }
        NotificationService.post(ctx.textOf(title), ctx.textOf(body), "Lerp");
    }

    function osd(icon, label, value) {
        Plugins.requestOsd(ctx.textOf(icon), ctx.textOf(label), value === undefined ? -1 : Number(value));
    }

    function textOf(value) {
        return value === undefined || value === null ? "" : String(value);
    }

    function getSetting(key) {
        return ctx.settings ? ctx.settings.get(key) : undefined;
    }

    function setSetting(key, value) {
        return ctx.settings ? ctx.settings.set(key, value) : false;
    }

    function resetSettings() {
        if (ctx.settings)
            ctx.settings.reset();
    }

    function getState(key, fallback) {
        return ctx.state ? ctx.state.get(key, fallback) : fallback;
    }

    function setState(key, value) {
        return ctx.state ? ctx.state.set(key, value) : false;
    }

    function clearState() {
        if (ctx.state)
            ctx.state.clear();
    }

    function getShared(key, fallback) {
        return Plugins.getShared(ctx.pluginId, key, fallback);
    }

    function setShared(key, value) {
        return Plugins.setShared(ctx.pluginId, key, value);
    }

    function clearShared() {
        Plugins.clearShared(ctx.pluginId);
    }

    function _trLookup(table, key) {
        if (!table || typeof table !== "object")
            return undefined;
        if (Object.prototype.hasOwnProperty.call(table, key) && typeof table[key] === "string")
            return table[key];
        var parts = String(key).split(".");
        var cur = table;
        for (var i = 0; i < parts.length; i++) {
            if (!cur || typeof cur !== "object" || !Object.prototype.hasOwnProperty.call(cur, parts[i]))
                return undefined;
            cur = cur[parts[i]];
        }
        return typeof cur === "string" ? cur : undefined;
    }

    function tr(key, vars) {
        var k = String(key || "");
        if (k === "")
            return "";
        if (!ctx._trActive && ctx.pluginDir !== "")
            ctx._trActive = true;
        var out = ctx._trLookup(ctx._trLang, k);
        if (out === undefined)
            out = ctx._trLookup(ctx._trEn, k);
        if (out === undefined)
            out = k;
        if (vars && typeof vars === "object") {
            for (var name in vars) {
                if (Object.prototype.hasOwnProperty.call(vars, name))
                    out = out.split("{" + name + "}").join(String(vars[name]));
            }
        }
        return out;
    }

    function reportError(detail) {
        if (ctx.pluginId !== "")
            Plugins.recordPluginError(ctx.pluginId, detail, false);
    }

    function openCalendar() {
        if (ctx.firstParty && ctx.host && typeof ctx.host.openCalendar === "function")
            ctx.host.openCalendar();
    }

    function openNotifications() {
        if (ctx.firstParty && ctx.host && typeof ctx.host.openNotifications === "function")
            ctx.host.openNotifications();
    }

    function _computeAnchor() {
        if (!ctx._anchorItem || typeof ctx._anchorItem.mapToItem !== "function")
            return null;
        try {
            var pt = ctx._anchorItem.mapToItem(null, ctx._anchorItem.width / 2, ctx._anchorItem.height);
            return {
                x: Number(pt.x),
                y: Number(pt.y),
                width: Number(ctx._anchorItem.width || 0),
                height: Number(ctx._anchorItem.height || 0),
                screen: ctx._anchorScreen || null
            };
        } catch (e) {
            return null;
        }
    }

    function openPanel(payload) {
        var panel = Plugins.panelFor(ctx.pluginId);
        if (panel && typeof panel.open === "function")
            panel.open(payload === undefined ? "" : payload, ctx._computeAnchor());
    }

    function togglePanel(payload) {
        var panel = Plugins.panelFor(ctx.pluginId);
        if (!panel) return;
        if (typeof panel.toggle === "function")
            panel.toggle(payload === undefined ? "" : payload, ctx._computeAnchor());
        else if (panel.visible && typeof panel.closePanel === "function")
            panel.closePanel();
        else if (typeof panel.open === "function")
            panel.open(payload === undefined ? "" : payload, ctx._computeAnchor());
    }

    function closePanel() {
        var panel = Plugins.panelFor(ctx.pluginId);
        if (panel && typeof panel.closePanel === "function")
            panel.closePanel();
    }

    function openOverlay(payload) {
        var overlay = Plugins.overlayFor(ctx.pluginId);
        if (overlay && typeof overlay.open === "function")
            overlay.open(payload === undefined ? "" : payload);
    }

    function closeOverlay() {
        var overlay = Plugins.overlayFor(ctx.pluginId);
        if (overlay && typeof overlay.close === "function")
            overlay.close();
    }

    function openMenu(payload) {
        var menu = Plugins.menuFor(ctx.pluginId);
        if (menu && typeof menu.open === "function")
            menu.open(payload === undefined ? "" : payload);
    }

    function closeMenu() {
        var menu = Plugins.menuFor(ctx.pluginId);
        if (menu && typeof menu.close === "function")
            menu.close();
    }
}
