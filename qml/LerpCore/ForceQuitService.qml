pragma Singleton
// Tracks running GUI applications and hung-window alerts for ForceQuitDialog.
import QtQuick
import Quickshell
import Quickshell.Io
import Quickshell.Hyprland
import LerpSystem

Scope {
    id: root

    property bool open: false
    property string mode: "manager"   // "manager" | "alert"
    property var apps: []
    property var hungPids: ({})
    property var alertTarget: ({ appClass: "", title: "", pid: 0, address: "" })
    property var signaledPids: ({})
    property int pendingScanId: 0

    function openManager() {
        mode = "manager";
        open = true;
        refresh();
    }

    function toggleManager() {
        if (open && mode === "manager") close();
        else openManager();
    }

    function openAlert(appClass, title, pid, address) {
        var p = parseInt(pid, 10) || 0;
        if (p > 0) {
            var next = Object.assign({}, hungPids);
            next[p] = true;
            hungPids = next;
        }
        alertTarget = {
            appClass: String(appClass || "Application"),
            title: String(title || appClass || "Application"),
            pid: p,
            address: String(address || "")
        };
        mode = "alert";
        open = true;
    }

    function clearHung(pid, address) {
        var p = parseInt(pid, 10) || 0;
        if (p > 0 && hungPids[p]) {
            var next = Object.assign({}, hungPids);
            delete next[p];
            hungPids = next;
        }
        if (open && mode === "alert") {
            if ((p > 0 && alertTarget.pid === p) || (address && alertTarget.address === String(address)))
                close();
        }
    }

    function close() {
        open = false;
    }

    function refresh() {
        var sock = Hyprland.requestSocketPath || "";
        if (sock !== "" && typeof HyprlandRequest !== "undefined" && typeof HyprlandRequest.requestAsync === "function") {
            if (pendingScanId > 0)
                return;
            pendingScanId = HyprlandRequest.requestAsync(sock, "j/clients");
            return;
        }
        if (!scanProc.running) {
            scanProc.buf = "";
            scanProc.running = true;
        }
    }

    function forceQuitPid(pid, hard) {
        var p = parseInt(pid, 10) || 0;
        if (p <= 1) return;
        var force = !!hard || !!signaledPids[p];
        var next = Object.assign({}, signaledPids);
        next[p] = true;
        signaledPids = next;
        Quickshell.execDetached(["kill", force ? "-KILL" : "-TERM", String(p)]);
        if (mode === "alert" && alertTarget.pid === p)
            close();
        else
            refreshSoon.restart();
    }

    function parseClients(raw) {
        var list = [];
        try { list = JSON.parse(raw || "[]"); } catch (e) { return; }
        if (!Array.isArray(list)) return;

        var byPid = {};
        var pids = [];
        var out = [];
        for (var i = 0; i < list.length; i++) {
            var c = list[i];
            if (!c || !(c.pid > 1)) continue;
            var key = String(c.pid);
            if (!byPid[key]) {
                var appClass = String(c["class"] || c.initialClass || c.cls || "Application");
                byPid[key] = {
                    pid: c.pid,
                    appClass: appClass,
                    title: String(c.title || appClass),
                    windowCount: 1,
                    rssMb: parseInt(c.rssMb, 10) || 0,
                    hung: !!hungPids[c.pid]
                };
                pids.push(c.pid);
                out.push(byPid[key]);
            } else {
                byPid[key].windowCount += 1;
            }
        }
        if (pids.length > 0 && typeof ProcessInfo !== "undefined" && typeof ProcessInfo.rssKiB === "function") {
            var rssMap = ProcessInfo.rssKiB(pids);
            for (var j = 0; j < out.length; j++) {
                var kib = rssMap[String(out[j].pid)];
                if (kib !== undefined)
                    out[j].rssMb = Math.floor(Number(kib) / 1024);
            }
        }
        out.sort(function (a, b) {
            if (a.hung !== b.hung) return a.hung ? -1 : 1;
            return a.appClass.toLowerCase().localeCompare(b.appClass.toLowerCase());
        });
        apps = out;
    }

    Connections {
        target: HyprlandRequest
        ignoreUnknownSignals: true
        function onFinished(requestId, reply, ok) {
            if (requestId !== root.pendingScanId)
                return;
            root.pendingScanId = 0;
            if (ok)
                root.parseClients(reply);
        }
    }

    Process {
        id: scanProc
        property string buf: ""
        command: ["hyprctl", "clients", "-j"]
        stdout: SplitParser { splitMarker: ""; onRead: data => scanProc.buf += data }
        onExited: {
            root.parseClients(scanProc.buf);
            scanProc.buf = "";
        }
    }

    Timer {
        id: pollTimer
        interval: 2500
        repeat: true
        running: root.open && root.mode === "manager"
        onTriggered: root.refresh()
    }

    Timer {
        id: refreshSoon
        interval: 300
        running: false
        onTriggered: root.refresh()
    }

    Connections {
        target: Hyprland
        function onRawEvent(event) {
            if (event.name === "windowunresponsive") {
                var p = String(event.data || "").split(",");
                root.openAlert(p[2] || "Application", p[3] || p[2] || "Application", p[1] || 0, p[0] || "");
            } else if (event.name === "windowresponsive") {
                var r = String(event.data || "").split(",");
                root.clearHung(r[1] || 0, r[0] || "");
            }
        }
    }

    IpcHandler {
        target: "forcequit"
        function open(): void { root.openManager(); }
        function toggle(): void { root.toggleManager(); }
        function close(): void { root.close(); }
        function alert(appClass: string, title: string, pid: int): void {
            root.openAlert(appClass, title, pid, "");
        }
    }
}
