import QtQuick
import Quickshell
import Quickshell.Io
import "plugins/Manifest.js" as Manifest

// Plugin management IPC.
Item {
    id: control

    required property var commandHost
    required property var serviceHost
    required property var themeHost
    property var searchHost: null
    property var controlTileHost: null

    function activeSearchHost() {
        return control.searchHost || Plugins.searchHost;
    }

    function activeControlTileHost() {
        return control.controlTileHost || Plugins.controlTileHost;
    }

    function pluginRow(d) {
        return {
            id: d.id,
            name: d.name || d.id || "",
            version: d.version || "",
            builtin: d.builtin === true,
            enabled: Plugins.isEnabled(d) === true,
            error: d.error || ""
        };
    }

    function hostRows(host) {
        var rows = host ? host.list() : [];
        return JSON.stringify(rows || []);
    }

    IpcHandler {
        target: "plugins"

        function list(): string {
            var rows = [];
            var plugins = Plugins.plugins || [];
            for (var i = 0; i < plugins.length; i++) {
                var d = plugins[i];
                if (!d) continue;
                var row = control.pluginRow(d);
                row.dir = d.dir || "";
                row.kinds = Array.isArray(d.manifest && d.manifest.kinds) ? d.manifest.kinds : [];
                row.warnings = Array.isArray(d.warnings) ? d.warnings : [];
                rows.push(row);
            }
            return JSON.stringify(rows);
        }

        function settingsList(): string {
            var rows = [];
            var plugins = Plugins.plugins || [];
            for (var i = 0; i < plugins.length; i++) {
                var d = plugins[i];
                if (!d) continue;
                var manifest = (!d.error && Plugins.isObject(d.manifest)) ? d.manifest : ({});
                var row = control.pluginRow(d);
                row.required = d.required === true;
                row.manifest = {
                    capabilities: Array.isArray(manifest.capabilities) ? manifest.capabilities : [],
                    settings: Plugins.isObject(manifest.settings) ? manifest.settings : ({})
                };
                rows.push(row);
            }
            return JSON.stringify(rows);
        }

        function reload(): void {
            Plugins.reload();
        }

        function reloadPlugin(id: string): bool {
            return id ? Plugins.reloadPlugin(id) === true : false;
        }

        function status(id: string): string {
            var info = id ? Plugins.pluginStatus(id) : null;
            return JSON.stringify(info || ({ error: "not found" }));
        }

        function errors(id: string): string {
            return JSON.stringify(id ? Plugins.errorsFor(id) : []);
        }

        function enable(id: string): void {
            if (id) Plugins.setEnabled(id, true);
        }

        function disable(id: string): void {
            if (id) Plugins.setEnabled(id, false);
        }

        function widgets(): string {
            var rows = [];
            var items = Plugins.barWidgets || [];
            for (var i = 0; i < items.length; i++) {
                if (!items[i]) continue;
                rows.push({ id: items[i].id, url: items[i].entryUrl || "" });
            }
            return JSON.stringify(rows);
        }

        function placements(): string {
            var rows = [];
            var resolved = Plugins.barWidgetPlacements || [];
            for (var i = 0; i < resolved.length; i++) {
                var entry = resolved[i];
                if (!entry) continue;
                rows.push({
                    id: entry.id,
                    name: entry.descriptor ? entry.descriptor.name : entry.id,
                    section: entry.section,
                    index: entry.index
                });
            }
            return JSON.stringify(rows);
        }

        function place(id: string, section: string, index: int): string {
            var ok = Plugins.setBarPlacement(id, section, index) === true;
            var at = Plugins.placementFor(id);
            return JSON.stringify({
                ok: ok,
                id: id,
                section: at ? at.section : null,
                index: at ? at.index : 0
            });
        }

        function panels(): string {
            var rows = [];
            var items = Plugins.panels || [];
            for (var i = 0; i < items.length; i++) {
                var d = items[i];
                if (!d) continue;
                rows.push({
                    id: d.id,
                    hasPanel: Plugins.panelFor(d.id) != null,
                    url: d.panelEntryUrl || ""
                });
            }
            return JSON.stringify(rows);
        }

        function openpanel(id: string): void {
            var panel = Plugins.panelFor(id);
            if (panel) panel.open("");
        }

        function closepanel(id: string): void {
            var panel = Plugins.panelFor(id);
            if (panel) panel.closePanel();
        }

        function commands(): string {
            return control.hostRows(control.commandHost);
        }

        function run(plugin: string, command: string): void {
            if (control.commandHost) control.commandHost.run(plugin, String(command));
        }

        function searchProviders(): string {
            return control.hostRows(control.activeSearchHost());
        }

        function search(query: string): string {
            var host = control.activeSearchHost();
            var rows = host && typeof host.query === "function" ? host.query(query) : [];
            return JSON.stringify(rows || []);
        }

        function activateSearch(pluginId: string, itemId: string): void {
            var host = control.activeSearchHost();
            if (host && typeof host.activate === "function")
                host.activate(pluginId, String(itemId), "");
        }

        function controlTiles(): string {
            return control.hostRows(control.activeControlTileHost());
        }

        function toggleControlTile(pluginId: string): void {
            var host = control.activeControlTileHost();
            if (host && typeof host.toggle === "function")
                host.toggle(pluginId);
        }

        function openoverlay(id: string): void {
            var overlay = Plugins.overlayFor(id);
            if (overlay) overlay.open("");
        }

        function closeoverlay(id: string): void {
            var overlay = Plugins.overlayFor(id);
            if (overlay) overlay.close();
        }

        function menus(): string {
            var rows = [];
            var items = Plugins.menus || [];
            for (var i = 0; i < items.length; i++) {
                var d = items[i];
                if (!d) continue;
                var live = Plugins.menuFor(d.id);
                rows.push({
                    id: d.id,
                    open: live ? live.isOpen === true : false,
                    url: d.menuEntryUrl || ""
                });
            }
            return JSON.stringify(rows);
        }

        function openmenu(id: string, payload: string): void {
            var menu = Plugins.menuFor(id);
            if (menu) menu.open(payload === undefined ? "" : payload);
        }

        function closemenu(id: string): void {
            var menu = Plugins.menuFor(id);
            if (menu) menu.close();
        }

        function call(id: string, method: string, arg: string): string {
            var hosts = [Plugins.panelFor(id), Plugins.overlayFor(id), Plugins.menuFor(id)];
            for (var i = 0; i < hosts.length; i++) {
                var host = hosts[i];
                if (!host || typeof host.call !== "function") continue;
                var result = host.call(method, arg);
                if (!result || result.found !== true) continue;
                if (result.error) return "error";
                if (result.value == null) return "ok";
                return String(result.value);
            }
            return "unknown";
        }

        function services(): string {
            return control.hostRows(control.serviceHost);
        }

        function themes(): string { return Plugins.themesReport() }

        function theme(id: string): void {
            if (Plugins.selectTheme(id) && control.themeHost) control.themeHost.reload();
        }

        function themeoff(): void {
            Plugins.selectTheme("");
            if (control.themeHost) control.themeHost.restore();
        }

        function set(id: string, key: string, value: string): bool {
            var descriptor = Plugins.byId(id);
            if (!descriptor || (typeof descriptor.error === "string" && descriptor.error !== "")) return false;
            var coerced = Manifest.coerceSetting(descriptor.manifest, key, value);
            if (coerced === undefined) return false;
            return Plugins.setSetting(id, key, coerced) === true;
        }
    }
}
