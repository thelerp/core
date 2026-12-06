import QtQuick
import Quickshell
import Quickshell.Io

// One plugin's settings file. Nothing is read, watched or created until the
// first get or set. Edits stay in memory as pending values over the last file
// contents, so an external change never drops a value that is about to be saved.
QtObject {
    id: root

    property string pluginId: ""
    property var defaults: ({})

    readonly property string configHome: Paths.configHome
    readonly property bool validPluginId: /^[a-z0-9]+(\.[a-z0-9-]+)+$/.test(String(root.pluginId || ""))
    readonly property string dir: !root.validPluginId ? "" : root.configHome + "/lerp/plugins/" + root.pluginId
    readonly property string path: root.dir === "" ? "" : root.dir + "/config.json"

    readonly property var data: s.data
    readonly property int generation: s.generation
    readonly property bool active: s.active

    property QtObject state: QtObject {
        id: s
        property var data: ({})
        property var pending: ({})
        property bool pendingReset: false
        property int generation: 0
        property bool active: false
        property var saveTimer: null
    }

    readonly property FileView store: FileView {
        id: fileView
        path: s.active ? root.path : ""
        watchChanges: s.active
        printErrors: false
        onLoaded: root.applyLoaded()
        onLoadFailed: root.applyFailure()
        onFileChanged: if (s.active) fileView.reload()
    }

    property Timer saveTimer: Timer {
        id: debounce
        interval: 300
        onTriggered: root.save()
    }

    Component.onCompleted: s.saveTimer = debounce
    Component.onDestruction: root.flush()

    function activate() {
        if (s.active || !root.validPluginId || root.path === "")
            return;
        s.active = true;
        Quickshell.execDetached(["mkdir", "-m", "700", "-p", root.dir]);
        fileView.reload();
    }

    function hasKey(object, key) {
        return !!object && Object.prototype.hasOwnProperty.call(object, key);
    }

    function get(key) {
        root.activate();
        if (hasKey(s.data, key))
            return s.data[key];
        if (hasKey(root.defaults, key))
            return root.defaults[key];
    }

    function set(key, value) {
        if (typeof key !== "string" || key === "")
            return false;
        var update = {};
        update[key] = value;
        root.patch(update);
        return true;
    }

    function merge(base, extra) {
        return Object.assign({}, base, extra);
    }

    function patch(object) {
        if (!object || typeof object !== "object" || Array.isArray(object))
            return;
        root.activate();
        s.data = merge(s.data, object);
        s.pending = merge(s.pending, object);
        s.generation++;
        if (s.saveTimer)
            s.saveTimer.restart();
    }

    function reset() {
        root.activate();
        s.data = ({});
        s.pending = ({});
        s.pendingReset = true;
        s.generation++;
        if (s.saveTimer)
            s.saveTimer.restart();
    }

    function isDirty() {
        return !!(s.saveTimer && s.saveTimer.running)
            || s.pendingReset
            || Object.keys(s.pending).length > 0;
    }

    function flush() {
        if (root.isDirty())
            root.save();
    }

    function save() {
        if (s.saveTimer && s.saveTimer.running)
            s.saveTimer.stop();
        root.activate();
        if (!s.active)
            return;
        fileView.setText(JSON.stringify(s.data, null, 2));
        s.pending = ({});
        s.pendingReset = false;
    }

    function applyLoaded() {
        var parsed = null;
        try {
            parsed = JSON.parse(fileView.text());
        } catch (error) {
            parsed = null;
        }
        if (parsed && typeof parsed === "object" && !Array.isArray(parsed) && !s.pendingReset)
            s.data = merge(parsed, s.pending);
        s.generation++;
    }

    function applyFailure() {
        if (s.active)
            s.generation++;
    }
}
