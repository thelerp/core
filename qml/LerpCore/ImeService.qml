pragma Singleton
import QtQuick
import Quickshell
import Quickshell.Hyprland
import LerpSystem

Scope {
    id: s
    property bool enabled: true
    readonly property bool available: s.enabled && ImeBridge.available
    readonly property string name: s.enabled ? String(ImeBridge.currentIm || "") : ""
    readonly property string shortLabel: {
        var n = String(name || "").toLowerCase();
        if (n === "" || n === "keyboard-us" || n === "keyboard") return "EN";
        if (n.indexOf("pinyin") >= 0) return "拼";
        if (n.indexOf("mozc") >= 0 || n.indexOf("japanese") >= 0) return "あ";
        if (n.indexOf("hangul") >= 0 || n.indexOf("korean") >= 0) return "한";
        if (n.indexOf("viet") >= 0) return "VI";
        return n.replace(/^keyboard-/, "").slice(0, 2).toUpperCase();
    }

    function ensureStarted() {
        if (!s.enabled) return;
        ImeBridge.start();
    }

    function refresh() {
        if (!s.enabled) return;
        ImeBridge.refresh();
    }

    function toggle() {
        if (!s.available) return;
        ImeBridge.toggle();
    }

    Timer { id: refreshTimer; interval: 250; onTriggered: s.refresh() }

    Connections {
        target: Hyprland
        ignoreUnknownSignals: true
        function onRawEvent(event) {
            if (!event || !s.enabled) return;
            var ev = String(event.name || "");
            if (ev === "configreloaded" || (s.available && (ev === "activewindow" || ev === "activewindowv2" || ev === "activelayout")))
                refreshTimer.restart();
        }
    }

    onEnabledChanged: if (s.enabled) s.ensureStarted()
    Component.onCompleted: if (s.enabled) s.ensureStarted()
}
