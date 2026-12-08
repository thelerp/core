import QtQuick
import Quickshell
import Quickshell.Io
import Quickshell.Hyprland

Scope {
    id: root

    property var monData: []
    property var glassClients: []
    property var wallpaperMap: ({})
    property bool _wallpaperProbed: false
    property string boldFontFamily: "Open Runde Semibold"

    property var bar: null
    property var dock: null
    property var desktop: null

    property bool gaming: GamingService.gaming
    property bool windowCapture: false
    property string glassVideo: WallpaperService.glassVideo || ""

    property bool captureQuiet: false
    readonly property bool wantQuiet: PrivacyService.recording || PrivacyService.privacy.share.length > 0
    property bool churn: false
    readonly property bool captureHold: churn || !windowCapture || gaming
    readonly property bool glassHold: (churn && Quickshell.env("LERP_CHURNPAUSE") === "1") || storm || preClose || gaming
    property bool captureCut: false
    property bool storm: false
    readonly property bool barHold: preClose || gaming || (churn && Quickshell.env("LERP_CHURNPAUSE") === "1")
    readonly property bool previewHold: !windowCapture || storm || preClose || gaming
    property var closingWins: ({})
    property bool preClose: false
    property var preCloseQueue: []

    property string lastActive: ""
    property string geoLast: ""
    property int startupTries: 0
    property int kickPass: 0
    property bool kickActive: false
    property int tlTick: 0
    property var tlState: ({ ready: {}, map: {}, last: 0, next: 0 })

    onWantQuietChanged: if (wantQuiet) { quietReleaseTimer.stop(); captureQuiet = true; } else quietReleaseTimer.restart()
    onCaptureHoldChanged: if (captureHold) captureCutTimer.restart(); else { captureCutTimer.stop(); captureCut = false; }

    Component.onCompleted: {
        if (wantQuiet) captureQuiet = true;
        refreshWallpaper();
        refreshHyprland();
        Qt.callLater(geometrySnapshot);
        if (startupTries < 20 && (!Hyprland.toplevels || Hyprland.toplevels.values.length === 0))
            startupTimer.restart();
    }

    function refreshHyprland() {
        try { Hyprland.refreshMonitors(); } catch (e) {}
        try { Hyprland.refreshToplevels(); } catch (e) {}
    }

    function closeQuietly(fn) {
        preClose = true;
        preCloseReleaseTimer.stop();
        var q = preCloseQueue.slice(); q.push(fn); preCloseQueue = q;
        preCloseExecTimer.restart();
    }

    function geometrySnapshot() {
        var tls = Hyprland.toplevels ? Hyprland.toplevels.values : [];
        var mons = Hyprland.monitors ? Hyprland.monitors.values : [];
        var clients = [], monList = [], mParts = [], cParts = [];
        for (var i = 0; i < tls.length; i++) {
            var c = tls[i] && tls[i].lastIpcObject;
            if (c && c.address !== undefined) clients.push(c);
        }
        for (var j = 0; j < mons.length; j++) {
            var m = mons[j] && mons[j].lastIpcObject;
            if (m && m.name !== undefined) monList.push(m);
        }
        if (monList.length === 0 || (tls.length > 0 && clients.length === 0)) return;
        for (var k = 0; k < monList.length; k++) {
            var mn = monList[k];
            mParts.push([mn.name, mn.x, mn.y, mn.width, mn.height, mn.scale,
                (mn.activeWorkspace && mn.activeWorkspace.id) || 0,
                (mn.specialWorkspace && mn.specialWorkspace.id) || 0].join(","));
        }
        for (var l = 0; l < clients.length; l++) {
            var cl = clients[l];
            cParts.push([cl.address, cl.at ? cl.at[0] + "," + cl.at[1] : "",
                cl.size ? cl.size[0] + "," + cl.size[1] : "",
                (cl.workspace && cl.workspace.id) || 0, cl.monitor,
                cl.floating ? 1 : 0, cl.fullscreen, cl.mapped ? 1 : 0, cl.hidden ? 1 : 0].join(":"));
        }
        var fp = mParts.join(";") + "|" + cParts.join(";");
        if (fp === geoLast) return;
        geoLast = fp;
        monData = monList; glassClients = clients;
        tlSeed();
    }

    function tlPrune() {
        var tls = Hyprland.toplevels ? Hyprland.toplevels.values : [];
        var live = {}, st = tlState;
        for (var i = 0; i < tls.length; i++) {
            if (tls[i] && tls[i].address !== undefined) live[String(tls[i].address)] = true;
        }
        for (var rk in st.ready) if (!live[rk]) delete st.ready[rk];
        for (var mk in st.map) if (!live[mk]) delete st.map[mk];
    }

    function tlSeed() {
        var st = tlState, tls = Hyprland.toplevels ? Hyprland.toplevels.values : [], now = Date.now();
        if (!st.map) st.map = {};
        for (var i = 0; i < tls.length; i++) {
            var tl = tls[i];
            if (!tl || tl.address === undefined) continue;
            var a = String(tl.address);
            st.map[a] = tl.wayland;
            if (st.ready[a] === undefined) st.last = st.ready[a] = Math.max(now + 100, st.last + 70);
        }
    }

    function armTlTimer() {
        if (tlState.next <= 0) return;
        tlTimer.interval = Math.max(10, tlState.next - Date.now()) + 15;
        tlTimer.restart();
    }

    function tlFor(addr) {
        if (!addr) return null;
        var a = String(addr).replace(/^0x/, ""), st = tlState;
        if (!st.map) st.map = {};
        var wl = st.map[a];
        if (wl === undefined) {
            var tls = Hyprland.toplevels ? Hyprland.toplevels.values : [];
            for (var i = 0; i < tls.length; i++) {
                if (tls[i] && String(tls[i].address) === a) { wl = tls[i].wayland; st.map[a] = wl; break; }
            }
            if (wl === undefined) return null;
        }
        var now = Date.now();
        if (st.ready[a] === undefined) st.last = st.ready[a] = Math.max(now + 100, st.last + 70);
        if (st.ready[a] > now) {
            if (st.next === 0 || st.ready[a] < st.next) { st.next = st.ready[a]; Qt.callLater(armTlTimer); }
            else if (!tlTimer.running) Qt.callLater(armTlTimer);
            return null;
        }
        return wl;
    }

    function kickGeo() {
        geoLast = ""; eventDebounceTimer.restart();
        kickPass = 0; kickActive = true; kickTimer.restart();
    }

    function syncWallpaperFromService() {
        var wp = WallpaperService.wallpaperPath || (Settings.bar && Settings.bar.wallpaperPath) || "";
        if (wp !== "") {
            if (root.wallpaperMap["wallpaper.default"] !== wp)
                root.wallpaperMap = { "wallpaper.default": wp };
            return true;
        }
        return false;
    }

    function refreshWallpaper() {
        if (syncWallpaperFromService()) return;
        if (!root._wallpaperProbed && !wallpaperProc.running) {
            root._wallpaperProbed = true;
            wallpaperProc.running = true;
        }
    }

    Timer { id: quietReleaseTimer; interval: 1500; onTriggered: root.captureQuiet = false }
    Timer { id: captureCutTimer; interval: 500; onTriggered: root.captureCut = true }
    Timer { id: churnTimer; interval: 350; onTriggered: root.churn = false }
    Timer { id: closingWinsTimer; interval: 3000; onTriggered: root.closingWins = ({}) }
    Timer { id: preCloseReleaseTimer; interval: 250; onTriggered: if (root.preCloseQueue.length === 0) root.preClose = false }
    Timer { id: tlTimer; onTriggered: { root.tlState.next = 0; root.tlTick++; } }
    Timer { id: eventDebounceTimer; interval: 120; onTriggered: { root.tlPrune(); root.tlSeed(); root.tlTick++; root.geometrySnapshot(); } }
    Timer {
        id: preCloseExecTimer; interval: 150
        onTriggered: {
            var q = root.preCloseQueue; root.preCloseQueue = [];
            for (var i = 0; i < q.length; i++) { try { q[i](); } catch (err) { console.log("[shell] close:", err); } }
            preCloseReleaseTimer.restart();
        }
    }
    Timer {
        id: startupTimer; interval: 500; repeat: true
        running: root.startupTries < 20 && (!Hyprland.toplevels || Hyprland.toplevels.values.length === 0)
        onTriggered: { root.startupTries++; root.refreshHyprland(); root.geometrySnapshot(); }
    }
    Timer {
        id: kickTimer; interval: 120; repeat: true; running: root.kickActive
        onTriggered: {
            root.kickPass++; root.refreshHyprland(); root.geometrySnapshot();
            if (root.kickPass >= 6) { root.kickActive = false; stop(); }
        }
    }

    Instantiator {
        model: Hyprland.monitors
        delegate: Connections { required property var modelData; target: modelData; function onLastIpcObjectChanged() { root.geometrySnapshot(); } }
    }
    Instantiator {
        model: Hyprland.toplevels
        delegate: Connections { required property var modelData; target: modelData; function onLastIpcObjectChanged() { root.geometrySnapshot(); } }
    }

    Connections {
        target: Hyprland
        function onRawEvent(event) {
            var name = event.name;
            if (name === "openwindow" || name === "closewindow") { root.churn = true; churnTimer.restart(); }
            if (name === "closewindow") {
                var cw = Object.assign({}, root.closingWins);
                cw[String(event.data).replace(/^0x/, "")] = true;
                root.closingWins = cw;
                closingWinsTimer.restart();
            }
            if (["windowtitle", "windowtitlev2", "activewindow", "screencast", "screencastv2"].indexOf(name) !== -1) return;
            if ([
                "workspace", "workspacev2", "focusedmon", "focusedmonv2", "activespecial", "activespecialv2",
                "moveworkspace", "moveworkspacev2", "movewindow", "movewindowv2", "fullscreen", "changefloatingmode",
                "openwindow", "closewindow"
            ].indexOf(name) !== -1) {
                root.refreshHyprland();
            }
            if (name === "activewindowv2") {
                if (event.data === root.lastActive) return;
                root.lastActive = event.data;
            }
            eventDebounceTimer.restart();
        }
    }

    Connections {
        target: WallpaperService
        function onWallpaperPathChanged() { root.syncWallpaperFromService(); }
        function onWallpaperApplied() { root.syncWallpaperFromService(); }
    }

    Connections {
        target: Settings
        function onBarChanged() { root.syncWallpaperFromService(); }
    }

    Process {
        id: wallpaperProc
        command: ["sh", "-c",
            'p=$(swww query 2>/dev/null | awk \'index($0,"image:"){s=substr($0,index($0,"image:")+6);gsub(/^[ \\t\\r]+|[ \\t\\r]+$/,"",s);if(s!=""){print s;exit}}\'); ' +
            '[ -n "$p" ] || p=$(awww query 2>/dev/null | awk \'index($0,"image:"){s=substr($0,index($0,"image:")+6);gsub(/^[ \\t\\r]+|[ \\t\\r]+$/,"",s);if(s!=""){print s;exit}}\'); ' +
            '[ -n "$p" ] || p=$(hyprctl hyprpaper listactive 2>/dev/null | awk \'index($0,"= "){s=substr($0,index($0,"= ")+2);gsub(/^[ \\t\\r]+|[ \\t\\r]+$/,"",s);if(s!=""){print s;exit}}\'); ' +
            'hp="${XDG_CONFIG_HOME:-$HOME/.config}/hypr/hyprpaper.conf"; ' +
            '[ -n "$p" ] || [ ! -r "$hp" ] || p=$(awk \'/^[ \\t]*(path|wallpaper)[ \\t]*=/{s=$0;sub(/^[ \\t]*(path|wallpaper)[ \\t]*=/,"",s);gsub(/^[ \\t\\r]+|[ \\t\\r]+$/,"",s);c=index(s,",");if(c>0&&index(substr(s,1,c-1),"/")==0){s=substr(s,c+1);gsub(/^[ \\t\\r]+|[ \\t\\r]+$/,"",s)}if(s!=""){print s;exit}}\' "$hp"); ' +
            '[ -n "$p" ] && printf "wallpaper.default\\t%s\\n" "$p"; exit 0'
        ]
        stdout: StdioCollector {
            onStreamFinished: {
                var m = {}, lines = this.text.split("\n");
                for (var i = 0; i < lines.length; i++) {
                    var tab = lines[i].indexOf("\t");
                    if (tab <= 0) continue;
                    var k = lines[i].slice(0, tab).trim(), v = lines[i].slice(tab + 1).trim();
                    if (k && v && m[k] === undefined) m[k] = v;
                }
                if (JSON.stringify(m) !== JSON.stringify(root.wallpaperMap)) root.wallpaperMap = m;
            }
        }
    }
}
