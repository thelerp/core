pragma Singleton

import QtQuick
import Quickshell
import Quickshell.Io
import LerpSystem

Scope {
    id: root

    property real brightness: 0.5
    // "bl" = laptop backlight, "ddc" = external monitor (ddcutil), "none"
    property string brightMode: "bl"
    property real brightPending: -1
    property bool brightKnown: false
    property bool kbdBusy: false
    property var quietOsd: null

    readonly property string brightScript: Paths.asset("brightness.sh")

    signal osdRequested(string kind, real value)

    function osdQuiet(kind, ms) {
        if (typeof root.quietOsd === "function") root.quietOsd(kind, ms);
    }

    function applyNativeBrightness() {
        if (!Brightness.available) return false;
        brightMode = "bl";
        brightKnown = true;
        brightness = Brightness.value;
        return true;
    }

    function refreshBrightness() {
        if (applyNativeBrightness()) {
            Brightness.refresh();
            return;
        }
        // DDC reads take ~1s and contend with writes, so read once and skip while writing.
        if (brightMode === "ddc" && brightKnown) return;
        if (brightProc.running || brightSet.running || brightApply.running || brightPending >= 0) return;
        if (!brightKnown) brightProc.running = true;
    }

    function setBrightness(v) {
        osdQuiet("brightness", 1800);
        brightness = Math.max(0.01, Math.min(1, v));
        brightApply.restart();
    }

    function hwBrightness(d) {
        var next = Math.max(0.01, Math.min(1, Math.round((brightness + d) * 100) / 100));
        var changed = next !== brightness;
        brightness = next;
        brightApply.restart();
        if (!changed) osdRequested("brightness", brightness);
    }

    function applyBrightnessViaScript(v) {
        if (brightSet.running) root.brightPending = v / 100;
        else {
            brightSet.pct = v;
            brightSet.running = true;
        }
    }

    function hwKeyboard(d) {
        if (kbdBusy) return;
        kbdBusy = true;
        kbdProc.dir = d > 0 ? "+" : "-";
        kbdProc.running = true;
    }

    onBrightnessChanged: osdRequested("brightness", brightness)

    Connections {
        target: Brightness
        function onChanged() { root.applyNativeBrightness(); }
        function onSetBrightnessFailed(percent, error) { root.applyBrightnessViaScript(percent); }
    }

    Process {
        id: brightProc
        command: ["sh", root.brightScript, "get"]
        stdout: StdioCollector {
            onStreamFinished: {
                var f = text.trim().split(" ");
                if (f.length < 2) return;
                root.brightMode = f[0];
                root.brightKnown = true;
                var p = parseInt(f[1]);
                if (!isNaN(p) && f[0] !== "none") root.brightness = p / 100;
            }
        }
    }

    Process {
        id: brightSet
        property int pct: 50
        command: ["sh", root.brightScript, "set", String(pct)]
        onRunningChanged: {
            if (running || root.brightPending < 0) return;
            pct = Math.round(root.brightPending * 100);
            root.brightPending = -1;
            running = true;
        }
        onExited: if (root.brightMode === "bl") Brightness.refresh()
    }

    Timer {
        id: brightApply
        interval: 40
        onTriggered: {
            var v = Math.max(1, Math.round(root.brightness * 100));
            if (root.brightMode === "bl" && Brightness.available) {
                Brightness.setBrightness(v);
                return;
            }
            root.applyBrightnessViaScript(v);
        }
    }

    Process {
        id: kbdProc
        property string dir: "+"
        command: ["sh", "-c",
            "b=\"brightnessctl\"; d=\"*kbd_backlight*\"; "
            + "$b -q -d \"$d\" set \"10%$1\" 2>/dev/null || exit 1; "
            + "$b -m -d \"$d\" info 2>/dev/null | awk -F, '{gsub(/%/,\"\",$4); print $4}'",
            "sh", kbdProc.dir]
        stdout: StdioCollector {
            onStreamFinished: {
                var n = Number(text.trim());
                if (isFinite(n)) root.osdRequested("keyboard", Math.max(0, Math.min(1, n / 100)));
            }
        }
        onExited: root.kbdBusy = false
    }

    Component.onCompleted: {
        if (!applyNativeBrightness()) brightProc.running = true;
    }
}
