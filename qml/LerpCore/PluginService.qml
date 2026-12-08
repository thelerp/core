import QtQuick

// The service contribution host: one hidden loader per enabled service entry.
// The item is registered before start() so a host can see it while it
// initialises, and stop() runs before it leaves the map.
Item {
    id: host
    visible: false

    readonly property int count: repeater.count

    function itemAt(index) {
        return repeater.itemAt(index);
    }

    function list() {
        var result = [];
        for (var i = 0; i < host.count; i++) {
            var entry = host.itemAt(i);
            if (!entry)
                continue;
            var it = entry.serviceItem();
            result.push({
                id: entry.descriptor.id,
                running: it ? (it.running !== undefined ? it.running === true : true) : false,
                status: entry.statusText()
            });
        }
        return result;
    }

    Repeater {
        id: repeater
        model: Plugins.services
        delegate: Item {
            id: entry
            required property var modelData
            readonly property var descriptor: entry.modelData
            readonly property int pluginRev: Plugins.revisionFor(entry.descriptor.id)
            property bool _respawning: false
            property var mountedItem: null
            property bool loadFailed: false
            property bool startFailed: false

            function teardownMounted() {
                var item = entry.mountedItem;
                entry.mountedItem = null;
                if (!item)
                    return;
                if (typeof item.stop === "function") {
                    try {
                        item.stop();
                    } catch (error) {
                        console.log("[service] " + entry.descriptor.id + " stop() failed:", error);
                    }
                }
                if (entry.descriptor)
                    Plugins.unregisterService(entry.descriptor.id, item);
            }

            onPluginRevChanged: {
                if (entry.pluginRev <= 0)
                    return;
                entry.teardownMounted();
                entry._respawning = true;
                Qt.callLater(function () { if (entry) entry._respawning = false; });
            }

            function serviceItem() {
                return entry.mountedItem;
            }

            function statusText() {
                var it = loader.item;
                if (!it) {
                    if (entry.loadFailed)
                        return "error: failed to load";
                    return "loading";
                }
                if (entry.startFailed)
                    return "error: start() failed";
                if (typeof it.status === "function") {
                    try {
                        return String(it.status());
                    } catch (error) {
                        return "error";
                    }
                }
                if (it.running !== undefined)
                    return it.running === true ? "running" : "stopped";
                return "mounted";
            }

            PluginContext {
                id: ctx
                pluginId: entry.descriptor.id
                manifest: entry.descriptor.manifest
                pluginDir: entry.descriptor.dir
                _firstParty: entry.descriptor.trusted === true
                live: true
                surface: ({
                    kind: "service",
                    location: "background",
                    orientation: "horizontal",
                    thickness: 0,
                    screen: "",
                    instanceId: ""
                })
            }

            Loader {
                id: loader
                active: !entry._respawning
                source: Plugins.entryUrlWithRev(entry.descriptor.id, entry.descriptor.serviceEntryUrl)
                onLoaded: {
                    entry.mountedItem = item;
                    entry.loadFailed = false;
                    entry.startFailed = false;
                    try {
                        item.ctx = ctx;
                    } catch (error) {
                        console.log("[service] " + entry.descriptor.id + " cannot take ctx:", error);
                    }
                    Plugins.registerService(entry.descriptor.id, item);
                    if (typeof item.start === "function") {
                        try {
                            item.start("");
                        } catch (error) {
                            entry.startFailed = true;
                            console.log("[service] " + entry.descriptor.id + " start() failed:", error);
                            Plugins.recordPluginError(entry.descriptor.id, "start(): " + error, false);
                        }
                    }
                }
                onStatusChanged: {
                    if (status === Loader.Error) {
                        entry.loadFailed = true;
                        console.log("[service] " + entry.descriptor.id + " failed to load");
                        Plugins.reportLoadError(entry.descriptor.id, entry.descriptor.serviceEntryUrl);
                    }
                }
            }

            Component.onDestruction: entry.teardownMounted()
        }
    }
}
