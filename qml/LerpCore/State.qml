pragma Singleton
// Live, read/write view of the C++ StateStore ($XDG_STATE_HOME/lerp/state.json).
import QtQuick
import SettingsCore

QtObject {
    id: root

    readonly property bool ready: StateStore.ready
    readonly property int generation: StateStore.generation
    readonly property string path: StateStore.path
    readonly property var appUsage: Settings.toJs(StateStore.appUsage)

    function get(key) { return Settings.toJs(StateStore.get(key)); }
    function set(key, value) { return StateStore.set(key, value); }
    function patch(obj) { return StateStore.patch(obj); }
    function remove(key) { return StateStore.remove(key); }
    function reload() { return StateStore.reload(); }
    function flush() { StateStore.flush(); }
}
