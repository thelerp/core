// Title-bar bridge: pushes the user's hidden and forced app-id lists and the
// traffic-light style into the window plugin. The plugin decides from the
// decoration protocol which windows get a compositor bar. The lists are also
// mirrored as comma-joined files under the config home, so startup helpers can
// load the plugin before the shell re-applies the same state.
import QtQuick
import Quickshell
import Quickshell.Hyprland
import Quickshell.Io
import LerpSystem

Scope {
    id: root

    readonly property var userHidden: Settings.titlebars ? (Settings.titlebars.hidden || []) : []
    readonly property var userForced: Settings.titlebars ? (Settings.titlebars.forced || []) : []
    readonly property int buttonStyle: Settings.appearance && Settings.appearance.trafficLights === "flat" ? 1 : 0
    readonly property bool darkMode: AppearanceService.darkMode
    readonly property string barColor: darkMode ? "rgba(1c1c1cff)" : "rgba(f5f5f5ff)"
    readonly property string hiddenPath: Paths.config("lerp/titlebars-hidden")
    readonly property string forcedPath: Paths.config("lerp/titlebars-forced")

    // Signature of the last push that fully succeeded. A failed push enables
    // the retry timer until all three socket calls succeed.
    property string appliedSig: ""
    property bool retryNeeded: false

    // Declared before the value handlers: an early Settings change can call
    // applySoon() while the object is still being built.
    Timer { id: coalescer; interval: 80; onTriggered: root.apply() }
    Timer { id: retryTimer; interval: 5000; repeat: true; running: root.retryNeeded; onTriggered: root.apply() }

    FileView { id: hiddenMirror; path: root.hiddenPath; printErrors: false; watchChanges: false }
    FileView { id: forcedMirror; path: root.forcedPath; printErrors: false; watchChanges: false }

    onUserHiddenChanged: root.applySoon()
    onUserForcedChanged: root.applySoon()
    onButtonStyleChanged: root.applySoon()
    onDarkModeChanged: root.applySoon()

    Connections {
        target: Settings
        function onGenerationChanged() { root.applySoon() }
    }

    Component.onCompleted: root.applySoon()

    function buttonsStyle() {
        return root.buttonStyle
    }

    function applySoon() {
        if (coalescer) coalescer.restart()
    }

    function apply() {
        if (!hiddenMirror || !forcedMirror) return

        var hidden = root.userHidden.join(",")
        var forced = root.userForced.join(",")
        var style = root.buttonsStyle()
        var color = root.barColor
        var sig = hidden + "\n" + forced + "\n" + style + "\n" + color
        if (sig === root.appliedSig) {
            root.retryNeeded = false
            return
        }

        hiddenMirror.setText(hidden)
        forcedMirror.setText(forced)

        var requests = [
            'eval hl.plugin.hyprdecor.hidden_for("' + luaEscape(hidden) + '")',
            'eval hl.plugin.hyprdecor.forced_for("' + luaEscape(forced) + '")',
            'eval hl.config({ plugin = { hyprdecor = { buttons_style = ' + style + ', bar_color = "' + color + '" } } })'
        ]
        for (var i = 0; i < requests.length; i++) {
            if (HyprlandRequest.request(Hyprland.requestSocketPath, requests[i]) !== "ok") {
                root.retryNeeded = true
                return
            }
        }
        root.appliedSig = sig
        root.retryNeeded = false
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
