pragma Singleton
import QtQuick
import Quickshell

QtObject {
    readonly property string home: Quickshell.env("HOME") || ""
    readonly property string configHome: Quickshell.env("XDG_CONFIG_HOME") || (home + "/.config")
    readonly property string dataHome: Quickshell.env("XDG_DATA_HOME") || (home + "/.local/share")
    readonly property string stateHome: Quickshell.env("XDG_STATE_HOME") || (home + "/.local/state")
    readonly property string cacheHome: Quickshell.env("XDG_CACHE_HOME") || (home + "/.cache")
    readonly property string xdgRuntimeDir: Quickshell.env("XDG_RUNTIME_DIR") || ""
    readonly property string runtimeHome: xdgRuntimeDir || (cacheHome + "/lerp/runtime")
    readonly property string binHome: Quickshell.env("XDG_BIN_HOME") || (home + "/.local/bin")

    function config(relative) { return configHome + "/" + relative }
    function data(relative) { return dataHome + "/" + relative }
    function state(relative) { return stateHome + "/" + relative }
    function cache(relative) { return cacheHome + "/" + relative }
    function runtime(relative) { return runtimeHome + "/" + relative }
    function bin(name) { return binHome + "/" + name }
    function assetUrl(name) { return Qt.resolvedUrl("assets/" + name); }
    function asset(name) { return fromFileUrl(assetUrl(name)); }
    function fromFileUrl(u) { return decodeURIComponent(String(u || "").replace(/^file:\/\//, "")); }
    function fileUrl(path) { if (!path) return ""; var s = String(path); if (s.indexOf("file://") === 0) return s; return "file://" + encodeURI(s).replace(/#/g, "%23").replace(/\?/g, "%3F"); }
}
