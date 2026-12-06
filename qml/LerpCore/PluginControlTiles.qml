import QtQuick

// Mounts each enabled control-tile entry once; shells read list() and invoke toggle() or setValue().
Item {
    id: host
    visible: false

    readonly property int count: repeater.count

    function itemAt(index) {
        return repeater.itemAt(index);
    }

    function entries() {
        var result = [];
        for (var i = 0; i < host.count; i++)
            result.push(host.itemAt(i));
        return result;
    }

    function findEntry(pluginId) {
        var wantedPlugin = String(pluginId || "");
        var loaded = host.entries();
        for (var i = 0; i < loaded.length; i++) {
            var entry = loaded[i];
            if (entry && entry.descriptor && String(entry.descriptor.id) === wantedPlugin)
                return entry;
        }
        return null;
    }

    function strField(obj, key, fallback) {
        if (!Object.prototype.hasOwnProperty.call(obj, key) || obj[key] == null)
            return fallback;
        return String(obj[key]);
    }

    function tileDataOf(entry) {
        var own = Object.prototype.hasOwnProperty;
        var d = entry.descriptor;
        var pluginId = d ? String(d.id || "") : "";
        var cfg = d && d.manifest && d.manifest.controlTile && typeof d.manifest.controlTile === "object"
            ? d.manifest.controlTile : ({});
        var defaultTitle = (typeof cfg.title === "string" && cfg.title !== "")
            ? cfg.title : (d && d.name ? String(d.name) : pluginId);
        var defaultSize = (cfg.size === "1x1" || cfg.size === "2x1" || cfg.size === "2x2")
            ? cfg.size : "1x1";
        var data = ({});
        if (entry.item && typeof entry.item.tile === "function") {
            try {
                var raw = entry.item.tile();
                if (raw && typeof raw === "object" && !Array.isArray(raw))
                    data = raw;
            } catch (error) {
                console.log("[control-tiles] " + pluginId + " tile() failed:", error);
            }
        }
        var rawValue = own.call(data, "value") ? Number(data.value) : 0;
        var size = (own.call(data, "size") && typeof data.size === "string" && data.size !== "") ? data.size : defaultSize;
        var kind = (own.call(data, "kind") && typeof data.kind === "string" && data.kind !== "") ? data.kind : "toggle";
        return {
            pluginId: pluginId,
            title: strField(data, "title", defaultTitle),
            subtitle: strField(data, "subtitle", ""),
            icon: strField(data, "icon", ""),
            active: own.call(data, "active") && data.active === true,
            size: size,
            kind: kind,
            value: isFinite(rawValue) ? rawValue : 0
        };
    }

    function list() {
        var result = [];
        var loaded = host.entries();
        for (var i = 0; i < loaded.length; i++) {
            var entry = loaded[i];
            if (!entry || !entry.descriptor)
                continue;
            result.push(host.tileDataOf(entry));
        }
        return result;
    }

    function toggle(pluginId) {
        var wantedPlugin = String(pluginId || "");
        var entry = host.findEntry(wantedPlugin);
        if (!entry) {
            console.log("[control-tiles] no tile " + wantedPlugin);
            return false;
        }
        if (!entry.item || typeof entry.item.toggle !== "function") {
            console.log("[control-tiles] " + wantedPlugin + " has no toggle function");
            return false;
        }
        try {
            entry.item.toggle();
            return true;
        } catch (error) {
            console.log("[control-tiles] " + wantedPlugin + " toggle() failed:", error);
            return false;
        }
    }

    function setValue(pluginId, value) {
        var wantedPlugin = String(pluginId || "");
        var entry = host.findEntry(wantedPlugin);
        if (!entry) {
            console.log("[control-tiles] no tile " + wantedPlugin);
            return false;
        }
        if (!entry.item || typeof entry.item.setValue !== "function") {
            console.log("[control-tiles] " + wantedPlugin + " has no setValue function");
            return false;
        }
        try {
            entry.item.setValue(value);
            return true;
        } catch (error) {
            console.log("[control-tiles] " + wantedPlugin + " setValue() failed:", error);
            return false;
        }
    }

    Repeater {
        id: repeater
        model: Plugins.controlTiles
        delegate: Item {
            id: entry
            required property var modelData
            readonly property var descriptor: entry.modelData
            readonly property var item: loader.item

            PluginContext {
                id: ctx
                pluginId: (entry.descriptor && entry.descriptor.id) || ""
                manifest: entry.descriptor ? entry.descriptor.manifest : null
                pluginDir: (entry.descriptor && entry.descriptor.dir) || ""
                _firstParty: entry.descriptor ? entry.descriptor.trusted === true : false
            }

            Loader {
                id: loader
                active: true
                source: entry.descriptor
                    ? Plugins.entryUrlWithRev(entry.descriptor.id, entry.descriptor.controlTileEntryUrl || "")
                    : ""
                onLoaded: {
                    var loadedItem = entry.item;
                    if (!loadedItem)
                        return;
                    try {
                        loadedItem.ctx = ctx;
                    } catch (error) {
                        console.log("[control-tiles] " + (entry.descriptor ? entry.descriptor.id : "?") + " cannot take ctx:", error);
                    }
                }
                onStatusChanged: {
                    if (status === Loader.Error && entry.descriptor)
                        Plugins.reportLoadError(entry.descriptor.id, String(source));
                }
            }
        }
    }
}
