pragma Singleton

import QtQuick
import Quickshell
import Quickshell.Hyprland
import LerpSystem

Scope {
    id: root

    readonly property var barCfg: Settings.bar || ({})
    readonly property int kbRepeatRate: barCfg.kbRepeatRate !== undefined ? Number(barCfg.kbRepeatRate) : 35
    readonly property int kbRepeatDelay: barCfg.kbRepeatDelay !== undefined ? Number(barCfg.kbRepeatDelay) : 250
    readonly property real mouseSens: barCfg.mouseSens !== undefined ? Number(barCfg.mouseSens) : 0
    readonly property bool mouseNatural: barCfg.mouseNatural === true
    readonly property bool tpNatural: barCfg.tpNatural !== false
    readonly property bool tpTap: barCfg.tpTap !== false
    readonly property bool tpDwt: barCfg.tpDwt !== false
    readonly property real tpScroll: barCfg.tpScroll !== undefined ? Number(barCfg.tpScroll) : 0.7
    readonly property bool tpClickfinger: barCfg.tpClickfinger !== false
    readonly property bool tpTapAndDrag: barCfg.tpTapAndDrag !== false
    readonly property int tpDragLock: barCfg.tpDragLock !== undefined ? Math.max(0, Math.min(2, Math.round(Number(barCfg.tpDragLock)))) : 0
    readonly property bool tpThreeFingerDrag: barCfg.tpThreeFingerDrag === true
    readonly property bool tpDisableOnMouse: barCfg.tpDisableOnMouse === true
    readonly property int tpSwipeDistance: barCfg.tpSwipeDistance !== undefined ? Math.max(250, Math.min(1100, Math.round(Number(barCfg.tpSwipeDistance)))) : 700
    readonly property bool tpSwipeInvert: barCfg.tpSwipeInvert === true
    readonly property string tpThreeFingerTap: barCfg.tpThreeFingerTap ? String(barCfg.tpThreeFingerTap) : "middle"
    readonly property bool tpGestureSpaces: barCfg.tpGestureSpaces !== false
    readonly property bool tpGestureMissionControl: barCfg.tpGestureMissionControl !== false
    readonly property bool tpGestureAppExpose: barCfg.tpGestureAppExpose !== false
    readonly property bool tpGestureSwitcher: barCfg.tpGestureSwitcher !== false
    readonly property bool tpGestureVolume: barCfg.tpGestureVolume !== false
    readonly property bool tpGestureAppsGrid: barCfg.tpGestureAppsGrid !== false
    readonly property bool tpGestureShowDesktop: barCfg.tpGestureShowDesktop !== false
    readonly property bool tpGestureNotifications: barCfg.tpGestureNotifications !== false
    readonly property bool centerNewWindows: barCfg.centerNewWindows !== false

    readonly property string inputSig: [
        kbRepeatRate, kbRepeatDelay, mouseSens, mouseNatural,
        tpNatural, tpTap, tpDwt, tpScroll, tpClickfinger, tpTapAndDrag, tpDragLock,
        tpThreeFingerDrag, tpDisableOnMouse, tpSwipeDistance, tpSwipeInvert, tpThreeFingerTap,
        tpGestureSpaces, tpGestureMissionControl, tpGestureAppExpose, tpGestureSwitcher,
        tpGestureVolume, tpGestureAppsGrid, tpGestureShowDesktop, tpGestureNotifications
    ].join("|")

    // general:floating_placement exists only in the hyprlerp fork.
    readonly property bool windowPlacementSupported: Quickshell.env("LERP_COMPOSITOR") === "hyprlerp"
    property string windowPlacementApplied: ""

    function applyInput() {
        function b(v) { return v ? "true" : "false"; }
        var tp = "natural_scroll = " + b(tpNatural)
            + ", tap_to_click = " + b(tpTap)
            + ", tap_and_drag = " + b(tpTapAndDrag)
            + ", drag_lock = " + tpDragLock
            + ", drag_3fg = " + (tpThreeFingerDrag ? 1 : 0)
            + ", clickfinger_behavior = " + b(tpClickfinger)
            + ", disable_while_typing = " + b(tpDwt)
            + ", scroll_factor = " + tpScroll.toFixed(2);
        var forkOpt = "if hl.get_config and hl.get_config('input.touchpad.disable_on_external_mouse') ~= nil then hl.config({ input = { touchpad = { disable_on_external_mouse = " + b(tpDisableOnMouse) + " } } }) end; ";

        var tapMode = (tpThreeFingerTap === "spotlight" || tpThreeFingerTap === "off") ? tpThreeFingerTap : "middle";
        var gesturesCall = "if _G.lerp_apply_gestures then _G.lerp_apply_gestures({"
            + " three_finger_drag = " + b(tpThreeFingerDrag)
            + ", three_finger_tap = \"" + tapMode + "\""
            + ", spaces = " + b(tpGestureSpaces)
            + ", mission_control = " + b(tpGestureMissionControl)
            + ", app_expose = " + b(tpGestureAppExpose)
            + ", switcher = " + b(tpGestureSwitcher)
            + ", volume = " + b(tpGestureVolume)
            + ", apps_grid = " + b(tpGestureAppsGrid)
            + ", show_desktop = " + b(tpGestureShowDesktop)
            + ", notifications = " + b(tpGestureNotifications)
            + " }) end";

        HyprlandRequest.request(Hyprland.requestSocketPath,
            "eval hl.config({ input = { repeat_rate = " + Math.round(kbRepeatRate)
            + ", repeat_delay = " + Math.round(kbRepeatDelay)
            + ", sensitivity = " + mouseSens.toFixed(2)
            + ", natural_scroll = " + b(mouseNatural)
            + ", touchpad = { " + tp + " } }"
            + ", gestures = { workspace_swipe_distance = " + tpSwipeDistance
            + ", workspace_swipe_invert = " + b(tpSwipeInvert) + " } }); "
            + forkOpt + gesturesCall);
    }

    function applyWindowPlacement(center) {
        if (!windowPlacementSupported) return;
        var mode = (center === undefined ? centerNewWindows : center) ? "center" : "smart";
        if (mode === windowPlacementApplied) return;
        windowPlacementApplied = mode;
        HyprlandRequest.request(Hyprland.requestSocketPath,
            "eval hl.config({ general = { floating_placement = \"" + mode + "\" } })");
    }

    function syncAll() {
        if (!Settings.ready) return;
        inputApplyT.restart();
        applyWindowPlacement(centerNewWindows);
    }

    onInputSigChanged: if (Settings.ready) inputApplyT.restart()
    onCenterNewWindowsChanged: if (Settings.ready) applyWindowPlacement(centerNewWindows)

    Timer {
        id: inputApplyT
        interval: 150
        onTriggered: root.applyInput()
    }

    Connections {
        target: Settings
        function onReadyChanged() { root.syncAll(); }
    }

    Component.onCompleted: root.syncAll()
}
