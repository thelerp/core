pragma Singleton
// The plugin registry. Scanner rows become descriptors; duplicates, trust and
// enabled state are resolved, and each contribution kind is published as a list
// for its host to bind to.
import QtQuick
import Quickshell
import LerpPlugins
import "plugins/Manifest.js" as Manifest
import "plugins/Placement.js" as Placement
import "plugins/Registry.js" as Registry

Scope {
    id: root

    readonly property string configHome: Paths.configHome
    readonly property string userDir: root.configHome + "/lerp/plugins"
    readonly property string builtinDir: Paths.fromFileUrl(Qt.resolvedUrl("plugins/builtin"))
    // Published registry: discovery order, duplicate winners only.
    property var plugins: []
    property var panelMap: ({})
    property var overlayMap: ({})
    property var menuMap: ({})
    property var serviceMap: ({})

    property PluginSettingsRegistry settingsRegistry: PluginSettingsRegistry {}
    property PluginStateRegistry stateRegistry: PluginStateRegistry {}
    property var commandHost: null
    property var searchHost: null
    property var controlTileHost: null

    signal osdRequested(string icon, string label, real value)

    property bool scanning: false
    property int generation: 0
    property int sharedGeneration: 0
    property string lastError: ""
    property string sessionMode: "user"
    readonly property bool safeMode: Quickshell.env("LERP_PLUGINS_SAFE_MODE") === "1"
    property var revisions: ({})
    property var _reportedErrors: ({})
    property var _errorHistory: ({})
    property var _errorMessages: ({})
    property var _unhealthy: ({})
    property var _sharedData: ({})

    property var pendingRaw: []
    property bool rescanRequested: false
    property var collectCache: ({})

    readonly property var placements: {
        Settings.generation; var st = Settings.plugins;
        return st && Array.isArray(st.placements) ? st.placements : [];
    }
    readonly property string themeSelection: {
        Settings.generation; var st = Settings.plugins;
        return st && typeof st.theme === "string" ? st.theme : "";
    }

    readonly property var entryKinds: [
        { kind: "bar-widget", entryKey: "barWidget", field: "entryUrl" },
        { kind: "settings-page", entryKey: "settingsPage", field: "settingsEntryUrl" },
        { kind: "command", entryKey: "command", field: "commandEntryUrl" },
        { kind: "panel", entryKey: "panel", field: "panelEntryUrl" },
        { kind: "dock-item", entryKey: "dockItem", field: "dockEntryUrl" },
        { kind: "desktop-widget", entryKey: "desktopWidget", field: "desktopEntryUrl" },
        { kind: "overlay", entryKey: "overlay", field: "overlayEntryUrl" },
        { kind: "menu", entryKey: "menu", field: "menuEntryUrl" },
        { kind: "service", entryKey: "service", field: "serviceEntryUrl" },
        { kind: "ipc", entryKey: "ipc", field: "ipcEntryUrl" },
        { kind: "theme", entryKey: "theme", field: "themeEntryUrl" },
        { kind: "control-tile", entryKey: "controlTile", field: "controlTileEntryUrl" },
        { kind: "search-provider", entryKey: "searchProvider", field: "searchProviderEntryUrl" }
    ]

    // Each list holds the valid, enabled plugins that declare the kind and an entry for it.
    readonly property var barWidgets: { root.generation; return root.collect("bar-widget"); }
    readonly property var settingsPages: { root.generation; return root.collect("settings-page"); }
    readonly property var commands: { root.generation; return root.collect("command"); }
    readonly property var panels: { root.generation; return root.collect("panel"); }
    readonly property var dockItems: { root.generation; return root.collect("dock-item"); }
    readonly property var desktopWidgets: { root.generation; return root.collect("desktop-widget"); }
    readonly property var overlays: { root.generation; return root.collect("overlay"); }
    readonly property var menus: { root.generation; return root.collect("menu"); }
    readonly property var services: { root.generation; return root.collect("service"); }
    readonly property var ipcPlugins: { root.generation; return root.collect("ipc"); }
    readonly property var themes: { root.generation; return root.collect("theme"); }
    readonly property var controlTiles: { root.generation; return root.collect("control-tile"); }
    readonly property var searchProviders: { root.generation; return root.collect("search-provider"); }

    readonly property var barWidgetPlacements: {
        root.generation;
        var defaults = ({});
        var defaultIndices = ({});
        var widgets = root.barWidgets;
        for (var i = 0; i < widgets.length; i++) {
            defaults[widgets[i].id] = root.defaultBarSection(widgets[i]);
            defaultIndices[widgets[i].id] = root.defaultBarIndex(widgets[i]);
        }
        return Placement.resolve(root.placements, widgets, defaults, defaultIndices);
    }

    function reload() {
        if (root.scanning) {
            root.rescanRequested = true;
            return;
        }
        root.pendingRaw = [];
        root.lastError = "";
        root.scanning = true;
        PluginScanner.scan(root.userDir, root.builtinDir);
    }

    function onEntry(json) {
        var row = json;
        if (typeof row === "string") {
            try {
                row = JSON.parse(row);
            } catch (e) {
                root.lastError = "scan: " + e;
                return;
            }
        }
        if (!row || typeof row !== "object" || Array.isArray(row) || typeof row.dir !== "string" || row.dir === "")
            return;
        try {
            root.pendingRaw.push(root.makeDescriptor(row));
        } catch (e) {
            var fallback = {
                id: row.dir, name: row.dir, version: "", dir: row.dir, builtin: row.builtin === true,
                required: false, trusted: false, manifest: ({}), error: "descriptor: " + e,
                warnings: [], enabled: false, desktopWidget: ({})
            };
            root.populateEntryUrls(fallback, row.dir, null);
            root.pendingRaw.push(fallback);
        }
    }

    function finishScan() {
        var resolved = Registry.resolveDuplicates(root.pendingRaw);
        for (var i = 0; i < resolved.duplicates.length; i++)
            console.warn("[plugins] " + resolved.duplicates[i].warning);
        var st = root.settingsState();
        root.plugins = Registry.resolveTrust(resolved.plugins, st.trustedClones);
        root.pendingRaw = [];
        root.generation++;
        root.scanning = false;
        Qt.callLater(function () { root.releaseRemovedStores(root.plugins); });
        if (root.rescanRequested) {
            root.rescanRequested = false;
            root.reload();
        }
    }

    function isObject(value) {
        return value !== null && typeof value === "object" && !Array.isArray(value);
    }

    function makeDescriptor(raw) {
        var manifest = isObject(raw.manifest) ? raw.manifest : ({});
        var id = typeof manifest.id === "string" && manifest.id !== "" ? manifest.id : raw.dir;
        var d = {
            id: id,
            name: typeof manifest.name === "string" && manifest.name !== "" ? manifest.name : id,
            version: typeof manifest.version === "string" && manifest.version !== "" ? manifest.version : "",
            dir: raw.dir,
            builtin: raw.builtin === true,
            required: manifest.required === true,
            trusted: raw.builtin === true,
            manifest: manifest,
            error: "",
            warnings: [],
            enabled: false
        };

        if (typeof raw.error === "string" && raw.error !== "") {
            d.error = "manifest: " + raw.error;
        } else {
            var check = Manifest.validate(raw.manifest, raw.dir, d.builtin);
            if (check.ok !== true)
                d.error = Array.isArray(check.errors) && check.errors.length > 0 ? check.errors.join("; ") : "manifest: invalid";
            if (Array.isArray(check.warnings))
                d.warnings = check.warnings.slice();
        }

        var ep = isObject(manifest.entryPoints) ? manifest.entryPoints : ({});
        root.populateEntryUrls(d, d.dir, ep);
        var dw = isObject(manifest.desktopWidget) ? manifest.desktopWidget : null;
        if (dw) {
            var desktopMeta = ({});
            if (typeof dw.x === "number") desktopMeta.x = dw.x;
            if (typeof dw.y === "number") desktopMeta.y = dw.y;
            if (typeof dw.width === "number") desktopMeta.width = dw.width;
            if (typeof dw.height === "number") desktopMeta.height = dw.height;
            if (typeof dw.resizable === "boolean") desktopMeta.resizable = dw.resizable;
            if (typeof dw.draggable === "boolean") desktopMeta.draggable = dw.draggable;
            if (typeof dw.minWidth === "number") desktopMeta.minWidth = dw.minWidth;
            if (typeof dw.minHeight === "number") desktopMeta.minHeight = dw.minHeight;
            if (Array.isArray(dw.sizes)) desktopMeta.sizes = dw.sizes.slice();
            d.desktopWidget = desktopMeta;
        } else {
            d.desktopWidget = ({});
        }
        if (root.safeMode && !d.builtin) {
            d.enabled = false;
            d.warnings.push("disabled by safe mode (LERP_PLUGINS_SAFE_MODE=1)");
        } else {
            d.enabled = Registry.isEnabled(d, root.settingsState());
        }
        return d;
    }

    function reportLoadError(pluginId, detail) {
        root.recordPluginError(pluginId, detail, true);
    }

    function recordPluginError(pluginId, detail, isLoadError) {
        var pid = String(pluginId || "");
        if (pid === "")
            return;
        var msg = String(detail || "plugin error");
        var now = Date.now();
        var windowMs = 60000;

        var msgs = Array.isArray(root._errorMessages[pid]) ? root._errorMessages[pid].slice() : [];
        msgs.push(msg);
        if (msgs.length > 10)
            msgs = msgs.slice(msgs.length - 10);
        root._errorMessages = root.mapWith(root._errorMessages, pid, msgs);

        var hist = Array.isArray(root._errorHistory[pid]) ? root._errorHistory[pid] : [];
        var recent = [];
        for (var i = 0; i < hist.length; i++) {
            if (now - hist[i] <= windowMs)
                recent.push(hist[i]);
        }
        recent.push(now);
        root._errorHistory = root.mapWith(root._errorHistory, pid, recent);

        var d = root.byId(pid);
        var tripped = !!(d && !d.builtin && recent.length >= 5);
        if (tripped && !root._unhealthy[pid]) {
            root._unhealthy = root.mapWith(root._unhealthy, pid, true);
            if (d) {
                d.error = "unhealthy: " + msg;
                root.generation++;
            }
            console.warn("[plugins] " + pid + " marked unhealthy after " + recent.length + " errors in 60s");
            if (typeof NotificationService !== "undefined" && NotificationService.post) {
                NotificationService.post("Plugin paused", pid + " had repeated errors and was paused.", "Lerp");
            }
            return;
        }

        if (isLoadError && d && !d.error) {
            d.error = "load: " + msg;
            root.generation++;
        }
        if (!root._reportedErrors[pid]) {
            root._reportedErrors[pid] = true;
            console.warn("[plugins] " + pid + (isLoadError ? " load error: " : " error: ") + msg);
            if (isLoadError && d && !d.builtin && typeof NotificationService !== "undefined" && NotificationService.post) {
                NotificationService.post("Plugin failed to load", pid + ": " + msg, "Lerp");
            }
        }
    }

    function isUnhealthy(id) {
        var pid = String(id || "");
        return pid !== "" && root._unhealthy[pid] === true;
    }

    function errorsFor(id) {
        var pid = String(id || "");
        var msgs = root._errorMessages[pid];
        return Array.isArray(msgs) ? msgs.slice() : [];
    }

    function revisionFor(id) {
        var pid = String(id || "");
        var rev = root.revisions[pid];
        return typeof rev === "number" && rev > 0 ? rev : 0;
    }

    function entryUrlWithRev(id, url) {
        var base = String(url || "");
        if (base === "")
            return "";
        var rev = root.revisionFor(id);
        if (rev <= 0)
            return base;
        return base + (base.indexOf("?") >= 0 ? "&" : "?") + "rev=" + rev;
    }

    function reloadPlugin(id) {
        var pid = String(id || "");
        if (pid === "")
            return false;
        var d = root.byId(pid);
        if (!d)
            return false;
        var nextRev = root.revisionFor(pid) + 1;
        root.revisions = root.mapWith(root.revisions, pid, nextRev);
        if (root._unhealthy[pid])
            root._unhealthy = root.mapWithout(root._unhealthy, pid);
        if (root._errorHistory[pid])
            root._errorHistory = root.mapWithout(root._errorHistory, pid);
        if (root._reportedErrors[pid])
            delete root._reportedErrors[pid];
        if (typeof d.error === "string" && (d.error.indexOf("load: ") === 0 || d.error.indexOf("unhealthy: ") === 0))
            d.error = "";
        root.generation++;
        return true;
    }

    function pluginStatus(id) {
        var pid = String(id || "");
        var d = root.byId(pid);
        if (!d)
            return null;
        return {
            id: d.id,
            name: d.name || d.id,
            version: d.version || "",
            builtin: d.builtin === true,
            enabled: root.isEnabled(d) === true,
            unhealthy: root.isUnhealthy(d.id),
            revision: root.revisionFor(d.id),
            error: d.error || "",
            errors: root.errorsFor(d.id),
            warnings: Array.isArray(d.warnings) ? d.warnings : [],
            kinds: Array.isArray(d.manifest && d.manifest.kinds) ? d.manifest.kinds : []
        };
    }

    function stateFor(id) {
        return stateRegistry.get(id);
    }

    function getShared(id, key, fallback) {
        var pid = String(id || "");
        var k = String(key || "");
        var bag = root._sharedData[pid];
        if (bag && Object.prototype.hasOwnProperty.call(bag, k))
            return bag[k];
        return fallback;
    }

    function setShared(id, key, value) {
        var pid = String(id || "");
        var k = String(key || "");
        if (pid === "" || k === "")
            return false;
        var bag = Object.assign({}, root._sharedData[pid] || {});
        bag[k] = value;
        root._sharedData = root.mapWith(root._sharedData, pid, bag);
        root.sharedGeneration++;
        return true;
    }

    function clearShared(id) {
        var pid = String(id || "");
        if (pid === "" || !root._sharedData[pid])
            return;
        root._sharedData = root.mapWithout(root._sharedData, pid);
        root.sharedGeneration++;
    }

    function entryUrlFor(dir, entryPath) {
        var parts = (dir + "/" + entryPath).split("/");
        for (var i = 0; i < parts.length; i++)
            parts[i] = encodeURIComponent(parts[i]);
        return "file://" + parts.join("/");
    }

    function settingsState() {
        var st = Settings.plugins;
        return isObject(st) ? st : ({});
    }

    function isEnabled(descriptor) {
        if (root.safeMode && descriptor && !descriptor.builtin)
            return false;
        return Registry.isEnabled(descriptor, root.settingsState());
    }

    function setEnabled(id, on) {
        var pid = String(id || "");
        if (pid === "")
            return;
        var descriptor = root.byId(pid);
        if (descriptor && descriptor.required === true && on !== true)
            return;
        if (!descriptor)
            descriptor = { id: pid, builtin: false, required: false, error: "", manifest: ({}) };
        var next = Registry.setEnabledState(root.settingsState(), descriptor, on === true);
        Settings.patch("plugins", { enabled: next.enabled, disabled: next.disabled });
        root.refreshEnabled();
        root.generation++;
    }

    function refreshEnabled() {
        var state = root.settingsState();
        var changed = false;
        for (var i = 0; i < root.plugins.length; i++) {
            var d = root.plugins[i];
            if (!d)
                continue;
            var on = (root.safeMode && !d.builtin) ? false : Registry.isEnabled(d, state);
            if (d.enabled !== on) {
                d.enabled = on;
                changed = true;
            }
        }
        if (changed)
            root.generation++;
    }

    function byId(id) {
        var pid = String(id || "");
        for (var i = 0; i < root.plugins.length; i++) {
            var d = root.plugins[i];
            if (d && d.id === pid)
                return d;
        }
        return null;
    }

    function settingsFor(id, defaults) {
        return settingsRegistry.get(id, defaults);
    }

    function setSetting(id, key, value) {
        var d = root.byId(id);
        if (!d || d.error)
            return false;
        var settings = d.manifest.settings;
        var defaults = settings && settings.defaults ? settings.defaults : ({});
        var store = root.settingsFor(id, defaults);
        if (!store)
            return false;
        return store.set(key, value) !== false;
    }

    function releaseRemovedStores(list) {
        var live = Object.create(null);
        for (var i = 0; i < list.length; i++) {
            if (list[i] && list[i].id)
                live[String(list[i].id)] = true;
        }
        var registries = [root.settingsRegistry, root.stateRegistry];
        for (var r = 0; r < registries.length; r++) {
            var registry = registries[r];
            if (!registry)
                continue;
            if (registry._retired) {
                var liveIds = Object.keys(live);
                for (var k = 0; k < liveIds.length; k++) {
                    if (Object.prototype.hasOwnProperty.call(registry._retired, liveIds[k]))
                        delete registry._retired[liveIds[k]];
                }
            }
            var stores = registry.stores;
            var ids = Object.keys(stores);
            for (var j = 0; j < ids.length; j++) {
                if (!Object.prototype.hasOwnProperty.call(live, ids[j]))
                    registry.release(ids[j]);
            }
        }
    }

    function sameDescriptors(a, b) {
        if (a.length !== b.length)
            return false;
        for (var i = 0; i < a.length; i++) {
            if (a[i] !== b[i])
                return false;
        }
        return true;
    }

    function entrySpecFor(prop, value) {
        var list = root.entryKinds;
        for (var i = 0; i < list.length; i++) {
            if (list[i][prop] === value)
                return list[i];
        }
        return null;
    }

    function populateEntryUrls(d, dir, ep) {
        var list = root.entryKinds;
        for (var i = 0; i < list.length; i++) {
            var spec = list[i];
            var rel = ep ? ep[spec.entryKey] : "";
            d[spec.field] = rel ? root.entryUrlFor(dir, rel) : "";
        }
    }

    function entryUrlForDescriptor(d, entryKey) {
        if (!d)
            return "";
        var spec = root.entrySpecFor("entryKey", entryKey);
        return spec ? (d[spec.field] || "") : "";
    }

    function requestOsd(icon, label, value) {
        var ic = icon === undefined || icon === null ? "" : String(icon);
        var lbl = label === undefined || label === null ? "" : String(label);
        var num = Number(value);
        if (!isFinite(num))
            num = -1;
        root.osdRequested(ic, lbl, num);
    }

    function allowsSessionMode(descriptor) {
        var mode = String(root.sessionMode || "user");
        var modes = descriptor && descriptor.manifest && Array.isArray(descriptor.manifest.sessionModes)
            ? descriptor.manifest.sessionModes
            : null;
        if (!modes || modes.length === 0)
            return mode === "user";
        return modes.indexOf(mode) >= 0;
    }

    function collect(kind, entryKey) {
        var resolvedKey = entryKey;
        if (!resolvedKey) {
            var spec = root.entrySpecFor("kind", kind);
            resolvedKey = spec ? spec.entryKey : "";
        }
        var result = [];
        for (var i = 0; i < root.plugins.length; i++) {
            var d = root.plugins[i];
            if (!d || d.error !== "" || d.enabled !== true || root.isUnhealthy(d.id))
                continue;
            if (!root.allowsSessionMode(d))
                continue;
            var kinds = Array.isArray(d.manifest.kinds) ? d.manifest.kinds : [];
            if (kinds.indexOf(kind) < 0)
                continue;
            if (root.entryUrlForDescriptor(d, resolvedKey) === "")
                continue;
            result.push(d);
        }
        var key = kind + "/" + resolvedKey;
        var cached = root.collectCache[key];
        if (cached && root.sameDescriptors(cached, result))
            return cached;
        root.collectCache[key] = result;
        return result;
    }

    function defaultBarSection(descriptor) {
        var barWidget = descriptor.manifest.barWidget;
        return Placement.normalizeSection(barWidget ? barWidget.defaultSection : undefined, "right");
    }

    function defaultBarIndex(descriptor) {
        var barWidget = descriptor.manifest.barWidget;
        return Placement.normalizeIndex(barWidget ? barWidget.defaultIndex : 0);
    }

    function placementFor(id) {
        var pid = String(id || "");
        var d = root.byId(pid);
        if (d)
            return Placement.effectiveFor(root.placements, pid, root.defaultBarSection(d), root.defaultBarIndex(d));
        return Placement.placementFor(root.placements, pid);
    }

    function barWidgetsFor(section) {
        return Placement.forSection(root.barWidgetPlacements, section);
    }

    function setBarPlacement(id, section, index) {
        var result = Placement.setPlacement(root.placements, id, section, index);
        if (!result || result.ok !== true)
            return false;
        Settings.patch("plugins", { placements: result.placements });
        root.generation++;
        return true;
    }

    function selectTheme(id) {
        var pid = String(id || "");
        if (pid !== "" && !root.themes.some(theme => theme.id === pid)) {
            console.warn("[plugins] theme is not an enabled theme plugin: " + pid);
            return false;
        }
        Settings.patch("plugins", { theme: pid });
        root.generation++;
        return true;
    }

    function themesReport() {
        var requested = root.themeSelection;
        var list = root.themes;
        var selected = "";
        if (requested !== "") {
            if (list.some(theme => theme.id === requested))
                selected = requested;
            else if (list.length > 0)
                selected = String(list[0].id || "");
        }
        var rows = list.map(theme => ({
            id: theme.id,
            name: theme.name,
            version: theme.version,
            builtin: theme.builtin === true,
            selected: theme.id === selected
        }));
        return JSON.stringify({
            selected: selected,
            requested: requested,
            fellBack: selected !== requested,
            themes: rows
        });
    }

    function mapWith(map, id, item) {
        var next = Object.assign({}, map);
        next[id] = item;
        return next;
    }

    function mapWithout(map, id) {
        var next = Object.assign({}, map);
        delete next[id];
        return next;
    }

    function registerSurface(mapName, id, item) {
        if (!id || !item)
            return;
        root[mapName] = root.mapWith(root[mapName], id, item);
    }

    function unregisterSurface(mapName, id, item, requireItem) {
        var pid = String(id || "");
        if (!pid || (requireItem && !item))
            return;
        var current = root[mapName][pid];
        if (!current || (item && current !== item))
            return;
        root[mapName] = root.mapWithout(root[mapName], pid);
    }

    function registerPanel(id, item) { root.registerSurface("panelMap", id, item); }
    function unregisterPanel(id, item) { root.unregisterSurface("panelMap", id, item, false); }
    function panelFor(id) { return root.panelMap[id] || null; }

    function registerOverlay(id, item) { root.registerSurface("overlayMap", id, item); }
    function unregisterOverlay(id, item) { root.unregisterSurface("overlayMap", id, item, false); }
    function overlayFor(id) { return root.overlayMap[id] || null; }

    function registerMenu(id, item) { root.registerSurface("menuMap", id, item); }
    function unregisterMenu(id, item) { root.unregisterSurface("menuMap", id, item, false); }
    function menuFor(id) { return root.menuMap[id] || null; }

    function registerService(id, item) { root.registerSurface("serviceMap", id, item); }
    function unregisterService(id, item) { root.unregisterSurface("serviceMap", id, item, true); }
    function serviceFor(id) { return root.serviceMap[id]; }

    // Shared by the panel, overlay and menu hosts.
    function surfaceCall(host, entry, method, arg) {
        var name = String(method || "");
        if (!host || !host.descriptor || !entry || name === ""
            || name.charAt(0) === "_"
            || /Changed$/.test(name)
            || name === "destroy" || name === "deleteLater"
            || name === "dumpObjectTree" || name === "dumpObjectInfo"
            || name === "toString" || name === "valueOf"
            || name === "constructor" || name === "__proto__"
            || typeof entry[name] !== "function")
            return { found: false };
        try {
            var value = arg === undefined || arg === null
                ? entry[name]()
                : entry[name](String(arg));
            if (value === undefined || value === null)
                return { found: true, value: null };
            return { found: true, value: String(value) };
        } catch (e) {
            console.log("[plugins] surface call " + name + " failed:", e);
            return { found: true, error: "error" };
        }
    }

    function surfaceOpen(host, entry, payload) {
        if (!host)
            return;
        if (host.opening)
            return;
        host.opening = true;
        try {
            if (entry && typeof entry.open === "function")
                entry.open(payload || "");
            if (host.focusOnOpen === true && entry && typeof entry.forceActiveFocus === "function")
                entry.forceActiveFocus();
        } catch (e) {
            console.log("[plugins] open hook failed:", e);
        }
        host.opening = false;
    }

    function surfaceClose(host, entry) {
        if (!host)
            return;
        if (host.closing) return;
        host.closing = true;
        try {
            host.closeNotified = true;
            if (entry && typeof entry.close === "function")
                entry.close();
        } catch (e) {
            console.log("[plugins] close hook failed:", e);
        }
        host.closing = false;
    }

    Connections {
        target: PluginScanner
        function onEntry(json) { root.onEntry(json); }
        function onFinished() { root.finishScan(); }
        function onChanged() { root.reload(); }
    }

    Connections {
        target: Settings
        function onGenerationChanged() { root.refreshEnabled(); }
        function onReadyChanged() { root.refreshEnabled(); }
    }

    onPluginsChanged: root.releaseRemovedStores(root.plugins)
    onLastErrorChanged: if (root.lastError !== "") console.warn("[plugins] " + root.lastError)
    onScanningChanged: console.log("[plugins] scanning " + (root.scanning ? "started" : "finished"))

    Component.onCompleted: {
        PluginScanner.watch(root.userDir, root.builtinDir);
        root.reload();
    }
}
