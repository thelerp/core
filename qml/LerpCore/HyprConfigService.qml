pragma Singleton

import QtQuick
import Quickshell
import Quickshell.Hyprland
import LerpSystem

Scope {
    id: root

    readonly property var inputCfg: Settings.input || ({})
    readonly property var systemCfg: Settings.system || ({})
    readonly property string kbLayout: inputCfg.kbLayout !== undefined ? String(inputCfg.kbLayout).trim() : ""
    readonly property string kbOptions: inputCfg.kbOptions !== undefined ? String(inputCfg.kbOptions).trim() : ""
    readonly property int kbRepeatRate: inputCfg.kbRepeatRate !== undefined ? Number(inputCfg.kbRepeatRate) : 35
    readonly property int kbRepeatDelay: inputCfg.kbRepeatDelay !== undefined ? Number(inputCfg.kbRepeatDelay) : 250
    readonly property real mouseSens: inputCfg.mouseSens !== undefined ? Number(inputCfg.mouseSens) : 0
    readonly property bool mouseNatural: inputCfg.mouseNatural === true
    readonly property bool tpNatural: inputCfg.tpNatural !== false
    readonly property bool tpTap: inputCfg.tpTap !== false
    readonly property bool tpDwt: inputCfg.tpDwt !== false
    readonly property real tpScroll: inputCfg.tpScroll !== undefined ? Number(inputCfg.tpScroll) : 0.7
    readonly property bool tpClickfinger: inputCfg.tpClickfinger !== false
    readonly property bool tpTapAndDrag: inputCfg.tpTapAndDrag !== false
    readonly property int tpDragLock: inputCfg.tpDragLock !== undefined ? Math.max(0, Math.min(2, Math.round(Number(inputCfg.tpDragLock)))) : 0
    readonly property bool tpThreeFingerDrag: inputCfg.tpThreeFingerDrag === true
    readonly property bool tpDisableOnMouse: inputCfg.tpDisableOnMouse === true
    readonly property int tpSwipeDistance: inputCfg.tpSwipeDistance !== undefined ? Math.max(250, Math.min(1100, Math.round(Number(inputCfg.tpSwipeDistance)))) : 700
    readonly property bool tpSwipeInvert: inputCfg.tpSwipeInvert === true
    readonly property string tpThreeFingerTap: inputCfg.tpThreeFingerTap ? String(inputCfg.tpThreeFingerTap) : "middle"
    readonly property bool tpGestureSpaces: inputCfg.tpGestureSpaces !== false
    readonly property bool tpGestureMissionControl: inputCfg.tpGestureMissionControl !== false
    readonly property bool tpGestureAppExpose: inputCfg.tpGestureAppExpose !== false
    readonly property bool tpGestureSwitcher: inputCfg.tpGestureSwitcher !== false
    readonly property bool tpGestureVolume: inputCfg.tpGestureVolume !== false
    readonly property bool tpGestureAppsGrid: inputCfg.tpGestureAppsGrid !== false
    readonly property bool tpGestureShowDesktop: inputCfg.tpGestureShowDesktop !== false
    readonly property bool tpGestureNotifications: inputCfg.tpGestureNotifications !== false
    readonly property bool centerNewWindows: systemCfg.centerNewWindows !== false

    readonly property string inputSig: [
        kbLayout, kbOptions, kbRepeatRate, kbRepeatDelay, mouseSens, mouseNatural,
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

        var kbExtra = "";
        if (kbLayout !== "" && /^[a-zA-Z0-9_,+-]+$/.test(kbLayout))
            kbExtra += ', kb_layout = "' + kbLayout + '"';
        if (inputCfg.kbOptions !== undefined && /^[a-zA-Z0-9_,:+-]*$/.test(kbOptions))
            kbExtra += ', kb_options = "' + kbOptions + '"';

        HyprlandRequest.requestAsync(Hyprland.requestSocketPath,
            "eval hl.config({ input = { repeat_rate = " + Math.round(kbRepeatRate)
            + ", repeat_delay = " + Math.round(kbRepeatDelay)
            + kbExtra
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
        HyprlandRequest.requestAsync(Hyprland.requestSocketPath,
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
