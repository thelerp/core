pragma Singleton

import QtQuick
import Quickshell
import Quickshell.Hyprland
import LerpSystem

Scope {
    id: root

    readonly property string defaultClassRegex: "^(steam_app_\\d+|gamescope|org\\.vinegarhq\\.sober|sober|robloxplayer.*|minecraft.*|com\\.mojang.*|lutris|heroic|.*\\.exe|osu!?|cs2|dota2|hl2_linux|factorio|terraria.*|stardew.*)$"
    readonly property bool gamingMode: (Settings.system || ({})).gamingMode === true
    readonly property bool gamingAuto: (Settings.system || ({})).gamingAuto !== false
    property bool gamingAutoActive: false
    readonly property bool gaming: gamingMode || gamingAutoActive
    readonly property string gamingClassRegex: (Settings.system && Settings.system.gamingClassRegex) ? String(Settings.system.gamingClassRegex) : defaultClassRegex
    readonly property string gamingScript: Paths.config("hypr-lerp/scripts/lerp-gaming.sh")
    property bool gamingApplied: false
    property int _probeReqId: 0

    readonly property var gameClassRe: {
        try {
            return new RegExp(gamingClassRegex, "i");
        } catch (e) {
            console.warn("[gaming] invalid gamingClassRegex; using the default:", e);
            return new RegExp(defaultClassRegex, "i");
        }
    }

    function setGamingMode(on) {
        Settings.patch("system", { gamingMode: !!on });
    }

    function toggle() {
        setGamingMode(!gamingMode);
    }

    function probeGamingWindow() {
        if (root._probeReqId > 0)
            HyprlandRequest.cancel(root._probeReqId);
        root._probeReqId = HyprlandRequest.requestAsync(Hyprland.requestSocketPath, "j/activewindow");
    }

    Connections {
        target: HyprlandRequest
        function onFinished(requestId, reply, ok) {
            if (requestId !== root._probeReqId) return;
            root._probeReqId = 0;
            var w = {};
            if (ok) {
                try {
                    w = JSON.parse(reply || "{}");
                } catch (e) {
                    w = {};
                }
            }
            var cls = w["class"] || w.initialClass || "";
            root.gamingAutoActive = root.gamingAuto && (w.fullscreen > 0 || w.fullscreen === true) && root.gameClassRe.test(cls);
        }
    }

    onGamingChanged: gamingApply.restart()

    onGamingAutoChanged: {
        if (!gamingAuto) gamingAutoActive = false;
        else gameProbeDelay.restart();
    }

    Timer {
        id: gamingApply
        interval: 150
        onTriggered: {
            if (!Settings.ready || root.gaming === root.gamingApplied) return;
            root.gamingApplied = root.gaming;
            Quickshell.execDetached([root.gamingScript, root.gaming ? "on" : "off"]);
            AppHelpers.playSound("tink", 0.6);
        }
    }

    // A crash while Game Mode was on leaves Hyprland without blur/animations; restore at start.
    Timer {
        interval: 1500
        running: true
        onTriggered: {
            if (!root.gaming) Quickshell.execDetached([root.gamingScript, "off"]);
            else gamingApply.restart();
        }
    }

    Timer {
        id: gameProbeDelay
        interval: 250
        onTriggered: root.probeGamingWindow()
    }

    Connections {
        target: Hyprland
        function onRawEvent(event) {
            var n = event.name;
            if (n === "fullscreen" || n === "activewindowv2" || n === "closewindow" || n === "workspacev2")
                gameProbeDelay.restart();
        }
    }

    Connections {
        target: Settings
        function onReadyChanged() {
            if (Settings.ready && root.gaming) gamingApply.restart();
        }
    }
}
