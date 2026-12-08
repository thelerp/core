import QtQuick
import Quickshell.Io

// IPC adapter for Settings, AppearanceService, and the Settings window.
Item {
    id: root

    visible: false
    property var dock: null

    // Accessors are read from these names only, never from an arbitrary IPC-supplied name.
    readonly property var sectionRoster: [
        "appearance", "bar", "dock", "glass", "widgets", "tokens", "plugins", "titlebars",
        "input", "power", "notifications", "spotlight", "system"
    ]

    function _hasSection(name) {
        return sectionRoster.indexOf(name) >= 0;
    }

    function _defaultValue(name) {
        return _hasSection(name) ? Settings.defaults(name) : undefined;
    }

    function _decode(text) {
        try {
            return { ok: true, value: JSON.parse(text) };
        } catch (error) {
            console.warn("SettingsIpc: rejected malformed JSON: " + error);
            return { ok: false, value: undefined };
        }
    }

    IpcHandler {
        target: "config"

        function get(section: string, key: string): string {
            var value = Settings.get(section, key);
            return value === undefined ? "" : String(value);
        }

        function getJson(section: string, key: string): string {
            var value = Settings.get(section, key);
            return value === undefined ? "null" : JSON.stringify(value);
        }

        function getSection(section: string): string {
            var value = root._hasSection(section) ? Settings[section] : undefined;
            return value == null ? "{}" : JSON.stringify(value);
        }

        function setJson(section: string, key: string, value: string): bool {
            var decoded = root._decode(value);
            return decoded.ok ? Settings.set(section, key, decoded.value) : false;
        }

        function setForScreenJson(section: string, screen: string, key: string, value: string): bool {
            var decoded = root._decode(value);
            return decoded.ok ? Settings.setForScreen(section, screen, key, decoded.value) : false;
        }

        function patch(section: string, values: string): bool {
            var decoded = root._decode(values);
            if (!decoded.ok) return false;
            var payload = decoded.value;
            if (payload === null || Array.isArray(payload) || typeof payload !== "object")
                return false;
            return Settings.patch(section, payload);
        }

        function patchBatch(patches: string): bool {
            var decoded = root._decode(patches);
            if (!decoded.ok) return false;
            var payload = decoded.value;
            if (payload === null || Array.isArray(payload) || typeof payload !== "object")
                return false;
            return Settings.patchBatch(payload);
        }

        function set(section: string, key: string, value: string): bool {
            var current = Settings.get(section, key);
            if (typeof current === "boolean")
                return Settings.set(section, key, value === "true" || value === "1");
            if (typeof current === "number")
                return Settings.set(section, key, Number(value));
            return Settings.set(section, key, value);
        }

        function reset(section: string): bool {
            return Settings.reset(section);
        }

        function flush(): void {
            Settings.flush();
        }

        function sections(): string {
            return root.sectionRoster.join(",");
        }

        function list(section: string): string {
            var defaults = root._defaultValue(section);
            return defaults === undefined ? "{}" : JSON.stringify(defaults);
        }

        function schema(): string {
            var result = {};
            for (var i = 0; i < root.sectionRoster.length; i++) {
                var name = root.sectionRoster[i];
                result[name] = Object.keys(root._defaultValue(name)).sort();
            }
            return JSON.stringify(result);
        }
    }

    IpcHandler {
        target: "settings"

        function open(): void {
            if (root.dock) root.dock.openPrefs("general");
            else Surfaces.openSettings("general");
        }

        function toggle(): void {
            if (root.dock) root.dock.togglePrefs();
            else Surfaces.toggleSettings();
        }

        function pane(id: string): void {
            if (root.dock) root.dock.openPrefs(id);
            else Surfaces.openSettings(id);
        }
    }

    IpcHandler {
        target: "appearance"

        function set(mode: string): void {
            AppearanceService.setAppearance(mode);
        }

        function get(): string {
            return AppearanceService.appearanceMode;
        }
    }
}
