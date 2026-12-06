import QtQuick

// Mounts each enabled search-provider entry once; launchers query() and activate() through this host.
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

    function providerMeta(entry) {
        var d = entry ? entry.descriptor : null;
        var sp = d && d.manifest && d.manifest.searchProvider && typeof d.manifest.searchProvider === "object"
            ? d.manifest.searchProvider
            : ({});
        var prefix = typeof sp.prefix === "string" ? sp.prefix : "";
        var minChars = typeof sp.minChars === "number" && isFinite(sp.minChars) && sp.minChars >= 0
            ? Math.floor(sp.minChars)
            : 0;
        var priority = typeof sp.priority === "number" && isFinite(sp.priority) ? sp.priority : 0;
        return {
            pluginId: d ? String(d.id || "") : "",
            prefix: prefix,
            minChars: minChars,
            priority: priority
        };
    }

    function list() {
        var result = [];
        var loaded = host.entries();
        for (var i = 0; i < loaded.length; i++) {
            var entry = loaded[i];
            if (!entry || !entry.descriptor)
                continue;
            result.push(host.providerMeta(entry));
        }
        return result;
    }

    function query(text) {
        var raw = text == null ? "" : String(text);
        var staged = [];
        var own = Object.prototype.hasOwnProperty;
        var loaded = host.entries();
        for (var i = 0; i < loaded.length; i++) {
            var entry = loaded[i];
            if (!entry || !entry.item || typeof entry.item.query !== "function")
                continue;
            var meta = host.providerMeta(entry);
            var effectiveText = raw;
            if (meta.prefix !== "") {
                if (raw.indexOf(meta.prefix) !== 0)
                    continue;
                effectiveText = raw.slice(meta.prefix.length).trim();
            } else {
                effectiveText = raw.trim();
            }
            if (effectiveText.length < meta.minChars)
                continue;
            var rows = [];
            try {
                var out = entry.item.query(effectiveText);
                rows = Array.isArray(out) ? out : [];
            } catch (error) {
                console.log("[search] " + meta.pluginId + " query() failed:", error);
                continue;
            }
            for (var j = 0; j < rows.length; j++) {
                var row = rows[j];
                if (!row || typeof row !== "object" || !row.id)
                    continue;
                var id = String(row.id);
                var rawScore = own.call(row, "score") ? Number(row.score) : 0;
                var score = isFinite(rawScore) ? rawScore : 0;
                staged.push({
                    rank: score + meta.priority,
                    order: staged.length,
                    item: {
                        id: id,
                        pluginId: meta.pluginId,
                        title: own.call(row, "title") ? String(row.title) : id,
                        subtitle: own.call(row, "subtitle") ? String(row.subtitle) : "",
                        icon: own.call(row, "icon") ? String(row.icon) : "",
                        score: score,
                        kind: own.call(row, "kind") ? String(row.kind) : "plugin"
                    }
                });
            }
        }
        staged.sort(function (a, b) {
            if (b.rank !== a.rank)
                return b.rank - a.rank;
            return a.order - b.order;
        });
        var result = [];
        for (var k = 0; k < staged.length; k++)
            result.push(staged[k].item);
        return result;
    }

    function activate(pluginId, itemId, action) {
        var wantedPlugin = String(pluginId || "");
        var wantedItem = String(itemId || "");
        var wantedAction = action === undefined || action === null ? "" : String(action);
        var loaded = host.entries();
        for (var i = 0; i < loaded.length; i++) {
            var entry = loaded[i];
            if (!entry || !entry.descriptor || String(entry.descriptor.id) !== wantedPlugin)
                continue;
            if (!entry.item || typeof entry.item.activate !== "function") {
                console.log("[search] " + wantedPlugin + "/" + wantedItem + " has no activate function");
                return false;
            }
            try {
                entry.item.activate(wantedItem, wantedAction);
                return true;
            } catch (error) {
                console.log("[search] " + wantedPlugin + "/" + wantedItem + " activate failed:", error);
                return false;
            }
        }
        console.log("[search] no provider " + wantedPlugin);
        return false;
    }

    Repeater {
        id: repeater
        model: Plugins.searchProviders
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
                    ? Plugins.entryUrlWithRev(entry.descriptor.id, entry.descriptor.searchProviderEntryUrl || "")
                    : ""
                onLoaded: {
                    var loadedItem = entry.item;
                    if (!loadedItem)
                        return;
                    try {
                        loadedItem.ctx = ctx;
                    } catch (error) {
                        console.log("[search] " + (entry.descriptor ? entry.descriptor.id : "?") + " cannot take ctx:", error);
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
