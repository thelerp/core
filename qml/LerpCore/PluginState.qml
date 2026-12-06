import QtQuick
import Quickshell
import Quickshell.Io

// Per-plugin runtime state file ($XDG_STATE_HOME/lerp/plugins/<id>/state.json).
// Separate from user-managed config.json so caches, history, and ephemeral UI
// state never dirty dotfiles. Nothing is read or created until first access.
QtObject {
    id: root

    property string pluginId: ""

    readonly property string stateHome: Paths.stateHome
    readonly property bool validPluginId: /^[a-z0-9]+(\.[a-z0-9-]+)+$/.test(String(root.pluginId || ""))
    readonly property string dir: !root.validPluginId ? "" : root.stateHome + "/lerp/plugins/" + root.pluginId
    readonly property string path: root.dir === "" ? "" : root.dir + "/state.json"

    readonly property var data: s.data
    readonly property int generation: s.generation
    readonly property bool active: s.active

    property QtObject state: QtObject {
        id: s
        property var data: ({})
        property var pending: ({})
        property bool pendingClear: false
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
        interval: 400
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

    function get(key, fallback) {
        root.activate();
        if (hasKey(s.data, key))
            return s.data[key];
        return fallback;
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
        s.pendingClear = false;
        s.generation++;
        if (s.saveTimer)
            s.saveTimer.restart();
    }

    function clear() {
        root.activate();
        s.data = ({});
        s.pending = ({});
        s.pendingClear = true;
        s.generation++;
        if (s.saveTimer)
            s.saveTimer.restart();
    }

    function isDirty() {
        return !!(s.saveTimer && s.saveTimer.running)
            || s.pendingClear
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
        s.pendingClear = false;
    }

    function applyLoaded() {
        var parsed = null;
        try {
            parsed = JSON.parse(fileView.text());
        } catch (error) {
            parsed = null;
        }
        if (parsed && typeof parsed === "object" && !Array.isArray(parsed) && !s.pendingClear)
            s.data = merge(parsed, s.pending);
        s.generation++;
    }

    function applyFailure() {
        if (s.active)
            s.generation++;
    }
}
