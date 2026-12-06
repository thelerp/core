import QtQuick

// Keeps every enabled ipc entry mounted for the shell's lifetime. Entries declare
// their own IpcHandler targets; this file only supplies the context.
Item {
    id: host
    visible: false

    Repeater {
        model: Plugins.ipcPlugins
        delegate: Item {
            id: entry
            required property var modelData
            readonly property var descriptor: entry.modelData
            readonly property string pluginId: (entry.descriptor && entry.descriptor.id) || ""
            readonly property int pluginRev: Plugins.revisionFor(entry.pluginId)
            property bool _respawning: false
            visible: false

            onPluginRevChanged: {
                if (entry.pluginRev <= 0)
                    return;
                entry._respawning = true;
                Qt.callLater(function () { entry._respawning = false; });
            }

            PluginContext {
                id: ctx
                pluginId: entry.pluginId
                manifest: entry.descriptor ? entry.descriptor.manifest : null
                pluginDir: (entry.descriptor && entry.descriptor.dir) || ""
                _firstParty: entry.descriptor ? entry.descriptor.trusted === true : false
                live: true
                surface: ({
                    kind: "ipc",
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
                source: entry.descriptor
                    ? Plugins.entryUrlWithRev(entry.pluginId, entry.descriptor.ipcEntryUrl || "")
                    : ""
                onLoaded: {
                    if (!item)
                        return;
                    try {
                        item.ctx = ctx;
                    } catch (error) {
                        console.log("[ipc] " + (entry.descriptor ? entry.descriptor.id : "?") + " cannot take ctx:", error);
                    }
                }
                onStatusChanged: {
                    if (status === Loader.Error) {
                        var pid = entry.pluginId;
                        console.log("[ipc] " + (pid || "?") + " failed to load");
                        if (pid !== "")
                            Plugins.reportLoadError(pid, String(source));
                    }
                }
            }
        }
    }
}
