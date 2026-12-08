// Title-bar bridge: pushes the user's hidden and forced app-id lists and the
// traffic-light style into hyprlerp. The compositor decides from the
// decoration protocol which windows get a title bar. The lists are also
// mirrored as comma-joined files under the state home for startup helpers.
import QtQuick
import Quickshell
import Quickshell.Hyprland
import LerpFiles
import LerpSystem

Scope {
    id: root

    readonly property var userHidden: Settings.titlebars ? (Settings.titlebars.hidden || []) : []
    readonly property var userForced: Settings.titlebars ? (Settings.titlebars.forced || []) : []
    readonly property int buttonStyle: Settings.appearance && Settings.appearance.trafficLights === "flat" ? 1 : 0
    readonly property bool darkMode: AppearanceService.darkMode
    readonly property string barColor: darkMode ? "rgba(1c1c1cff)" : "rgba(f5f5f5ff)"
    readonly property string hiddenPath: Paths.state("lerp/titlebars-hidden")
    readonly property string forcedPath: Paths.state("lerp/titlebars-forced")

    // Signature of the last push that fully succeeded. A failed push enables
    // the retry timer until all three socket calls succeed.
    property string appliedSig: ""
    property bool retryNeeded: false
    property var _pendingBatch: null

    // Declared before the value handlers: an early Settings change can call
    // applySoon() while the object is still being built.
    Timer { id: coalescer; interval: 80; onTriggered: root.apply() }
    Timer { id: retryTimer; interval: 5000; repeat: true; running: root.retryNeeded; onTriggered: root.apply() }

    onUserHiddenChanged: root.applySoon()
    onUserForcedChanged: root.applySoon()
    onButtonStyleChanged: root.applySoon()
    onDarkModeChanged: root.applySoon()

    Connections {
        target: HyprlandRequest
        function onFinished(requestId, reply, ok) {
            var batch = root._pendingBatch
            if (!batch || !batch.ids[requestId])
                return
            delete batch.ids[requestId]
            batch.remaining -= 1
            if (!ok || reply !== "ok")
                batch.failed = true
            if (batch.remaining > 0)
                return
            root._pendingBatch = null
            if (batch.failed) {
                root.retryNeeded = true
            } else {
                root.appliedSig = batch.sig
                root.retryNeeded = false
            }
        }
    }

    Component.onCompleted: root.applySoon()

    function buttonsStyle() {
        return root.buttonStyle
    }

    function applySoon() {
        if (coalescer) coalescer.restart()
    }

    function _cancelPending() {
        var batch = root._pendingBatch
        if (!batch)
            return
        for (var id in batch.ids)
            HyprlandRequest.cancel(Number(id))
        root._pendingBatch = null
    }

    function apply() {
        var hidden = root.userHidden.join(",")
        var forced = root.userForced.join(",")
        var style = root.buttonsStyle()
        var color = root.barColor
        var sig = hidden + "\n" + forced + "\n" + style + "\n" + color
        if (sig === root.appliedSig) {
            root.retryNeeded = false
            return
        }

        AtomicFile.write(root.hiddenPath, hidden)
        AtomicFile.write(root.forcedPath, forced)

        root._cancelPending()
        var requests = [
            'eval hl.lerp.decor.hidden_for("' + luaEscape(hidden) + '")',
            'eval hl.lerp.decor.forced_for("' + luaEscape(forced) + '")',
            'eval hl.config({ decoration = { lerp_titlebars = { buttons_style = ' + style + ', bar_color = "' + color + '" } } })'
        ]
        var batch = { sig: sig, remaining: requests.length, failed: false, ids: {} }
        root._pendingBatch = batch
        for (var i = 0; i < requests.length; i++) {
            var reqId = HyprlandRequest.requestAsync(Hyprland.requestSocketPath, requests[i])
            batch.ids[reqId] = true
        }
    }

    // The lists sit inside a Lua string literal, so backslashes, quotes and
    // line breaks in an app id must be escaped for the compositor's parser.
    function luaEscape(text) {
        return String(text)
            .replace(/\\/g, "\\\\")
            .replace(/"/g, '\\"')
            .replace(/\n/g, "\\n")
            .replace(/\r/g, "\\r")
    }
}
