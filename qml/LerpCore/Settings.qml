pragma Singleton
// Live, read/write view of the C++ SettingsStore. The store owns the file,
// defaults, validation, saving and per-monitor overlays.
import QtQuick
import SettingsCore

QtObject {
    id: root

    readonly property bool ready: SettingsStore.ready
    readonly property int generation: SettingsStore.generation

    // Qt 6 wraps QVariantList inside QVariantMap as a sequence where Array.isArray() is false.
    function toJs(value) {
        if (value === undefined || value === null || typeof value !== "object")
            return value;
        if (Array.isArray(value)
                || (typeof value.length === "number" && typeof value[Symbol.iterator] === "function")) {
            var arr = new Array(value.length);
            for (var i = 0; i < value.length; ++i)
                arr[i] = toJs(value[i]);
            return arr;
        }
        var out = {};
        var keys = Object.keys(value);
        for (var j = 0; j < keys.length; ++j) {
            var k = keys[j];
            out[k] = toJs(value[k]);
        }
        return out;
    }

    readonly property var appearance: root.toJs(SettingsStore.appearance)
    readonly property var glass: root.toJs(SettingsStore.glass)
    readonly property var bar: root.toJs(SettingsStore.bar)
    readonly property var dock: root.toJs(SettingsStore.dock)
    readonly property var widgets: root.toJs(SettingsStore.widgets)
    readonly property var tokens: root.toJs(SettingsStore.tokens)
    readonly property var plugins: root.toJs(SettingsStore.plugins)
    readonly property var titlebars: root.toJs(SettingsStore.titlebars)
    readonly property var input: root.toJs(SettingsStore.input)
    readonly property var power: root.toJs(SettingsStore.power)
    readonly property var notifications: root.toJs(SettingsStore.notifications)
    readonly property var spotlight: root.toJs(SettingsStore.spotlight)
    readonly property var system: root.toJs(SettingsStore.system)
    readonly property var locked: root.toJs(SettingsStore.locked)

    function resolveGlassMode(g, profile) {
        if (!g || g.enabled === false || g.blurEnabled === false) return "none";
        if (g.reduceTransparency === true || profile === "lite" || g.style === "frost") return "frost";
        return "liquid";
    }

    function glassMode() {
        var bar = SettingsStore.bar;
        var profile = bar && bar.profile !== undefined ? bar.profile : "full";
        return resolveGlassMode(SettingsStore.glass, profile);
    }

    function glassBlurOn() { return glassMode() !== "none" && SettingsStore.glass.blurEnabled !== false; }

    function get(section, key) { return root.toJs(SettingsStore.get(section, key)); }
    function set(section, key, value) { return SettingsStore.set(section, key, value); }
    function patch(section, obj) { return SettingsStore.patch(section, obj); }
    function patchBatch(sectionPatches) { return SettingsStore.patchBatch(sectionPatches); }
    function reset(section) { return SettingsStore.reset(section); }
    function reload() { return SettingsStore.reload(); }
    function flush() { SettingsStore.flush(); }

    function forScreen(section, screenName) { return root.toJs(SettingsStore.forScreen(section, screenName)); }
    function setForScreen(section, screenName, key, value) { return SettingsStore.setForScreen(section, screenName, key, value); }

    function isModified(section, key) { return SettingsStore.isModified(section, key); }
    function modifiedKeys(section) { return root.toJs(SettingsStore.modifiedKeys(section)); }
    function modifiedSummary() { return root.toJs(SettingsStore.modifiedSummary()); }

    function isLocked(section, key) { return SettingsStore.isLocked(section, key); }
    function lockedKeys() { return root.toJs(SettingsStore.lockedKeys()); }

    function defaults(section) { return root.toJs(SettingsStore.defaults(section)); }
    function defaultsBar() { return root.toJs(SettingsStore.defaults("bar")); }
    function defaultsDock() { return root.toJs(SettingsStore.defaults("dock")); }
    function defaultGlass() { return root.toJs(SettingsStore.defaults("glass")); }
    function defaultsWidgets() { return root.toJs(SettingsStore.defaults("widgets")); }
    function defaultsTitlebars() { return root.toJs(SettingsStore.defaults("titlebars")); }
    function defaultsPlugins() { return root.toJs(SettingsStore.defaults("plugins")); }
    function defaultTokens() { return root.toJs(SettingsStore.defaults("tokens")); }
    function defaultsInput() { return root.toJs(SettingsStore.defaults("input")); }
    function defaultsPower() { return root.toJs(SettingsStore.defaults("power")); }
    function defaultsNotifications() { return root.toJs(SettingsStore.defaults("notifications")); }
    function defaultsSpotlight() { return root.toJs(SettingsStore.defaults("spotlight")); }
    function defaultsSystem() { return root.toJs(SettingsStore.defaults("system")); }
}
