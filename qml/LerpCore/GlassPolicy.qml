pragma Singleton
// Shell-wide glass policy and compositor material sync; read-only wrt Settings.
import QtQuick
import Quickshell.Hyprland
import LerpSystem

QtObject {
    id: root

    readonly property var defaults: Settings.defaultGlass() || {}
    readonly property var cfg: (Settings.glass && typeof Settings.glass === "object")
                               ? Settings.glass : defaults

    readonly property string mode: Settings.glassMode()
    readonly property bool solid: mode === "none"
    readonly property bool blurOn: mode !== "none" && cfg.blurEnabled !== false

    function setting(key, fallback) {
        if (cfg[key] !== undefined)
            return cfg[key]
        return defaults[key] !== undefined ? defaults[key] : fallback
    }

    readonly property real opacity: setting("opacity")
    readonly property real liquid: mode === "liquid" ? setting("liquid") : 0
    readonly property real rim: setting("rim")
    readonly property real grain: setting("grain")
    readonly property real blur: setting("blur")

    readonly property real glassBlurPx: Math.min(100, Math.max(0, 1.4 * blur))
    readonly property real glassBlurAmount: blurOn ? Math.min(1, glassBlurPx / 64) : 0

    property bool shaderReady: false
    property url shaderUrl: ""
    property bool gaming: false
    property bool nativeLiquidSupported: false
    property int _detectGen: 0
    property int _detectReqId: 0
    property int _detectAttempts: 0
    property int _blurMaskReqId: 0
    property int _blurMaskAttempts: 0
    property bool _blurDirty: false
    property bool _liquidDirty: false
    readonly property var _probeCache: ({ blurMask: -1 })

    function _scheduleRetry(timer, attempt) {
        timer.interval = Math.min(4000, 500 * Math.pow(2, attempt))
        timer.restart()
    }

    property Timer _detectRetryTimer: Timer {
        repeat: false
        onTriggered: root.detectNativeLiquid()
    }

    property Timer _blurMaskRetryTimer: Timer {
        repeat: false
        onTriggered: root.probeBlurMask()
    }

    function probeBlurMask() {
        if (!nativeLiquidSupported)
            return
        if (_blurMaskReqId > 0)
            HyprlandRequest.cancel(_blurMaskReqId)
        _blurMaskReqId = HyprlandRequest.requestAsync(
            Hyprland.requestSocketPath,
            "lerp-liquid-stats")
    }

    function resolveBlurMask() {
        if (!nativeLiquidSupported)
            return false
        if (_probeCache.blurMask < 0 && _blurMaskReqId === 0
                && !_blurMaskRetryTimer.running && _blurMaskAttempts < 4)
            probeBlurMask()
        return _probeCache.blurMask === 1
    }

    readonly property bool nativeLiquid: mode === "liquid" && nativeLiquidSupported && !gaming
    readonly property bool nativeMaterial: nativeLiquidSupported && blurOn
    // Fall back to solid panels when native compositor liquid is unavailable.
    readonly property bool panelSolid: solid || (mode === "liquid" && (!nativeLiquidSupported || gaming))
    readonly property bool enabled: !solid && shaderReady && !gaming
    readonly property bool liveWindows: !solid && mode === "liquid" && cfg.liveWindows !== false

    readonly property real paneFloor: 0.24
    readonly property color shapeColor: Qt.rgba(128 / 255, 128 / 255, 128 / 255, 61 / 255)
    readonly property string shapeColorHypr: "rgba(8080803d)"
    function paneColor(dark, tint) {
        if (nativeMaterial)
            return shapeColor
        if (dark)
            return Qt.rgba(0.10, 0.10, 0.11, Math.max(paneFloor, tint))
        return Qt.rgba(1, 1, 1, Math.max(paneFloor, tint * 0.55))
    }

    readonly property real windowBlur: setting("windowBlur", 40)
    readonly property real hyprBlurAmount: nativeLiquidSupported ? windowBlur : blur
    readonly property int hyprBlurPasses: hyprBlurAmount <= 0 ? 1 : (hyprBlurAmount < 20 ? 2 : 3)
    readonly property int hyprBlurSize: hyprBlurAmount <= 0 ? 1
        : Math.max(1, Math.round(hyprBlurAmount / (hyprBlurPasses === 2 ? 2.5 : 5)))

    function applyHyprBlur() {
        Hyprland.dispatch("function() hl.config({ decoration = { blur = { size = "
            + hyprBlurSize + ", passes = " + hyprBlurPasses + " } } }) end")
    }

    // Optical profile constants (bezel_width, dispersion, splay) are owned by hyprland.lua
    // so applyNativeLiquid never clobbers compositor config tuning.
    readonly property real nativeThickness: Math.min(64, 24 * 1.6 * liquid)
    readonly property real nativeSaturation: nativeLiquid ? 1.25 : 1.0
    readonly property real nativeTint: opacity

    readonly property string tintColor: typeof cfg.tintColor === "string" ? cfg.tintColor : "auto"
    // Graphite (#17171a) and white (#f7f7f9) track dark/light mode like "auto".
    readonly property bool neutralTint: /^#(17171a|f7f7f9)$/i.test(tintColor)
    readonly property string nativeTintColor: (/^#[0-9a-fA-F]{6}$/.test(tintColor) && !neutralTint)
        ? "rgba(" + tintColor.slice(1).toLowerCase() + "ff)"
        : (nativeDark ? "rgba(17171aff)" : "rgba(f7f7f9ff)")
    readonly property real nativeBlurPx: glassBlurPx
    readonly property real nativeGrain: 0.2 * grain
    readonly property bool nativeDark: Settings.bar.darkMode === true

    function detectNativeLiquid() {
        _probeCache.blurMask = -1
        if (_detectReqId > 0)
            HyprlandRequest.cancel(_detectReqId)
        if (_blurMaskReqId > 0) {
            HyprlandRequest.cancel(_blurMaskReqId)
            _blurMaskReqId = 0
        }
        _detectReqId = HyprlandRequest.requestAsync(
            Hyprland.requestSocketPath,
            "getoption decoration:lerp_liquid:enabled")
    }

    function applyNativeLiquid() {
        if (!nativeLiquidSupported)
            return
        Hyprland.dispatch("function() hl.config({ decoration = { lerp_liquid = {"
            + "enabled = " + (nativeMaterial ? "true" : "false")
            + ", strength = " + (nativeLiquid ? "1" : "0")
            + ", rim = " + Math.max(0, Math.min(2, rim))
            + ", thickness = " + nativeThickness
            + ", blur = " + nativeBlurPx
            + ", tint = " + nativeTint
            + ', tint_color = "' + nativeTintColor + '"'
            + ', shape_color = "' + shapeColorHypr + '"'
            + ", saturation = " + nativeSaturation
            + ", grain = " + nativeGrain
            + ", dark = " + (nativeDark ? "true" : "false")
            + " } } }) end")
    }

    function scheduleBlur() {
        root._blurDirty = true
        syncTimer.restart()
    }

    function scheduleLiquid() {
        root._liquidDirty = true
        syncTimer.restart()
    }

    function flushCompositor() {
        var doBlur = root._blurDirty
        var doLiquid = root._liquidDirty
        root._blurDirty = false
        root._liquidDirty = false
        if (doBlur)
            root.applyHyprBlur()
        if (doLiquid)
            root.applyNativeLiquid()
    }

    property Timer syncTimer: Timer {
        id: syncTimer
        interval: 16
        onTriggered: root.flushCompositor()
    }

    onNativeLiquidChanged: root.scheduleLiquid()
    onHyprBlurSizeChanged: root.scheduleBlur()
    onHyprBlurPassesChanged: root.scheduleBlur()
    onNativeMaterialChanged: root.scheduleLiquid()
    onNativeBlurPxChanged: root.scheduleLiquid()
    onLiquidChanged: root.scheduleLiquid()
    onOpacityChanged: root.scheduleLiquid()
    onNativeDarkChanged: root.scheduleLiquid()
    onNativeTintColorChanged: root.scheduleLiquid()
    onNativeSaturationChanged: root.scheduleLiquid()
    onRimChanged: root.scheduleLiquid()
    onGrainChanged: root.scheduleLiquid()
    onBlurChanged: root.scheduleLiquid()

    function syncCompositor() {
        root._detectAttempts = 0
        root._blurMaskAttempts = 0
        root._detectRetryTimer.stop()
        root._blurMaskRetryTimer.stop()
        root.detectNativeLiquid()
        root.scheduleBlur()
        root.scheduleLiquid()
    }

    property Connections hyprlandReplies: Connections {
        target: HyprlandRequest
        function onFinished(requestId, reply, ok) {
            if (requestId === root._detectReqId) {
                root._detectReqId = 0
                if (!ok) {
                    if (root._detectAttempts < 6)
                        root._scheduleRetry(root._detectRetryTimer, root._detectAttempts++)
                    return
                }
                root._detectAttempts = 0
                root._detectRetryTimer.stop()
                root.nativeLiquidSupported = String(reply).indexOf("bool:") >= 0
                root._detectGen++
                if (root.nativeLiquidSupported) {
                    root._blurMaskAttempts = 0
                    root.probeBlurMask()
                    root.scheduleBlur()
                    root.scheduleLiquid()
                }
                return
            }
            if (requestId === root._blurMaskReqId) {
                root._blurMaskReqId = 0
                if (!ok) {
                    if (root._blurMaskAttempts < 4)
                        root._scheduleRetry(root._blurMaskRetryTimer, root._blurMaskAttempts++)
                    return
                }
                root._blurMaskAttempts = 0
                root._blurMaskRetryTimer.stop()
                root._probeCache.blurMask = (String(reply).indexOf("blur_mask=1") >= 0) ? 1 : 0
                root._detectGen++
            }
        }
    }

    property Connections settingsReload: Connections {
        target: Settings
        function onGlassChanged() { root.scheduleLiquid() }
        function onBarChanged() { root.scheduleLiquid() }
    }

    Component.onCompleted: root.syncCompositor()

    property Connections hyprlandReload: Connections {
        target: Hyprland
        function onRawEvent(event) {
            if (event.name === "configreloaded")
                root.syncCompositor()
        }
    }
}
