import QtQuick

// Mounts each enabled command entry once; the launcher reads list() and run().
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

    function commandsOf(entry) {
        if (!entry || !entry.item || typeof entry.item.commands !== "function")
            return [];
        try {
            var rows = entry.item.commands();
            return Array.isArray(rows) ? rows : [];
        } catch (error) {
            console.log("[commands] " + (entry.descriptor ? entry.descriptor.id : "?") + " commands() failed:", error);
            return [];
        }
    }

    function list() {
        var result = [];
        var own = Object.prototype.hasOwnProperty;
        var loaded = entries();
        for (var i = 0; i < loaded.length; i++) {
            var entry = loaded[i];
            if (!entry)
                continue;
            var pluginId = entry.descriptor ? String(entry.descriptor.id) : "";
            var rows = commandsOf(entry);
            for (var j = 0; j < rows.length; j++) {
                var command = rows[j];
                if (!command || !command.id)
                    continue;
                var id = String(command.id);
                result.push({
                    id: id,
                    pluginId: pluginId,
                    title: own.call(command, "title") ? String(command.title) : id,
                    subtitle: own.call(command, "subtitle") ? String(command.subtitle) : "",
                    icon: own.call(command, "icon") ? String(command.icon) : ""
                });
            }
        }
        return result;
    }

    function run(pluginId, commandId) {
        var wantedPlugin = String(pluginId);
        var wantedCommand = String(commandId);
        var loaded = entries();
        for (var i = 0; i < loaded.length; i++) {
            var entry = loaded[i];
            if (!entry || !entry.descriptor || String(entry.descriptor.id) !== wantedPlugin)
                continue;
            var rows = commandsOf(entry);
            for (var j = 0; j < rows.length; j++) {
                var command = rows[j];
                if (!command || !command.id || String(command.id) !== wantedCommand)
                    continue;
                if (typeof command.run !== "function") {
                    console.log("[commands] " + wantedPlugin + "/" + wantedCommand + " has no run function");
                    return;
                }
                try {
                    command.run();
                } catch (error) {
                    console.log("[commands] " + wantedPlugin + "/" + wantedCommand + " run failed:", error);
                }
                return;
            }
        }
        console.log("[commands] no command " + wantedPlugin + "/" + wantedCommand);
    }

    Repeater {
        id: repeater
        model: Plugins.commands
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
                    ? Plugins.entryUrlWithRev(entry.descriptor.id, entry.descriptor.commandEntryUrl || "")
                    : ""
                onLoaded: {
                    if (!item)
                        return;
                    try {
                        item.ctx = ctx;
                    } catch (error) {
                        console.log("[commands] " + (entry.descriptor ? entry.descriptor.id : "?") + " cannot take ctx:", error);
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
