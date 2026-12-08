pragma Singleton
import QtQml
import QtQuick
import Quickshell
import Quickshell.Hyprland
import Quickshell.Io
import LerpSystem
import "lib/I18n.js" as I18n

Scope {
    id: root

    readonly property string nightFailureText: "Night Shift could not start (hyprsunset is missing or failed)."
    readonly property string awakeFailureText: "Keep Awake could not start (systemd-inhibit is missing or failed)."

    property string fileQuery: ""
    property string fileSearchFor: ""
    property bool fileSearchPending: false
    property var fileHits: []
    property var fileCache: ({})

    property var recentHits: []
    property bool recentLoading: false

    readonly property string recentScript: Paths.asset("recent-files.sh")
    readonly property string openPathScript: Paths.asset("open-path.sh")

    property bool dnd: false
    property string nightError: ""

    readonly property int nightTemp: Settings.system && Settings.system.nightTemp !== undefined
        ? Number(Settings.system.nightTemp) : 4000
    readonly property bool nightOn: Settings.system ? Settings.system.nightOn === true : false

    property string awakeError: ""

    readonly property bool keepAwake: Settings.power ? Settings.power.keepAwake === true : false

    // The temperature the running process was started with. Slider changes go
    // through the live IPC request, so they never change the process command.
    property int nightProcessTemp: 4000

    function cacheRemember(q, hits) {
        var keyName = String(q);
        var next = {};
        for (var key in root.fileCache) {
            if (key !== keyName)
                next[key] = root.fileCache[key];
        }
        next[keyName] = hits;
        var keys = Object.keys(next);
        for (var i = 0; i < keys.length - 32; i++)
            delete next[keys[i]];
        root.fileCache = next;
    }

    function updateFileSearch(q) {
        root.fileQuery = q;

        if (q.length > 0 && root.fileCache[q] !== undefined) {
            var cached = root.fileCache[q];
            root.cacheRemember(q, cached);
            root.fileHits = cached;
            root.fileSearchPending = false;
            searchTimer.stop();
            return;
        }

        root.fileHits = [];
        root.fileSearchPending = true;
        searchTimer.restart();
    }

    function startSearch() {
        if (root.fileQuery.length === 0 || searchProcess.running)
            return;
        var flags = "--hidden --no-ignore --type f --type d --max-results 60 "
            + "--exclude .cache --exclude .git --exclude node_modules --exclude Trash";
        var script = "finder=$(command -v fd || command -v fdfind); "
            + "if [ -n \"$finder\" ]; then "
            + "timeout 3 \"$finder\" " + flags + " -- \"$1\" \"$HOME\" 2>/dev/null; "
            + "else "
            + "timeout 4 find \"$HOME\" \\( -type f -o -type d \\) -iname \"*$1*\" "
            + "-not -path '*/.cache/*' -not -path '*/.local/share/Trash/*' "
            + "-not -path '*/.git/*' -not -path '*/node_modules/*' "
            + "-print 2>/dev/null | head -n 60; "
            + "fi";
        root.fileSearchFor = root.fileQuery;
        root.fileSearchPending = true;
        searchProcess.command = ["sh", "-c", script, "sh", String(root.fileQuery)];
        searchProcess.running = true;
    }

    function applySearchOutput(text) {
        var hits = String(text).trim().split("\n").filter(function (line) {
            return line.length > 0;
        });
        if (root.fileSearchFor === root.fileQuery) {
            root.cacheRemember(root.fileSearchFor, hits);
            root.fileHits = hits;
            root.fileSearchPending = false;
        } else {
            searchTimer.restart();
        }
    }

    function loadRecents() {
        if (recentProcess.running)
            return;
        root.recentLoading = true;
        recentProcess.running = true;
    }

    function applyRecentOutput(text) {
        var lines = String(text).split("\n");
        var hits = [];
        for (var i = 0; i < lines.length; i++) {
            var fields = lines[i].split("\t");
            var path = fields.slice(2).join("\t");
            if (path !== "")
                hits.push({ t: Number(fields[0]) || 0, kind: fields[1], path: path });
        }
        root.recentHits = hits;
        root.recentLoading = false;
    }

    function openPath(p) {
        Quickshell.execDetached(["bash", root.openPathScript, String(p)]);
    }

    function relTime(t) {
        var d = Math.max(0, Math.round(Date.now() / 1000 - t));
        if (d < 90)
            return I18n.tr("Just now");
        if (d < 3600)
            return Math.round(d / 60) + " " + I18n.tr("min ago");
        if (d < 86400) {
            var hours = Math.round(d / 3600);
            return hours + " " + I18n.tr(hours === 1 ? "hour ago" : "hours ago");
        }
        if (d < 172800)
            return I18n.tr("Yesterday");
        if (d < 2592000)
            return Math.round(d / 86400) + " " + I18n.tr("days ago");
        return Qt.formatDate(new Date(t * 1000), "d MMM yyyy");
    }

    function toggleDnd() {
        root.dnd = !root.dnd;
    }

    function setNightOn(on) {
        Settings.set("system", "nightOn", on === true);
    }

    function toggleNight() {
        root.nightError = "";
        root.setNightOn(!root.nightOn);
    }

    function setKeepAwake(on) {
        var wanted = on === true;
        root.awakeError = "";
        if (root.keepAwake === wanted)
            return;
        Settings.set("power", "keepAwake", wanted);
    }

    function toggleKeepAwake() {
        root.setKeepAwake(!root.keepAwake);
    }

    function syncNightProcess() {
        if (root.nightOn && !nightProcess.running) {
            root.nightProcessTemp = root.nightTemp;
            nightProcess.running = true;
        } else if (!root.nightOn && nightProcess.running) {
            nightProcess.running = false;
        }
    }

    onNightOnChanged: root.syncNightProcess()
    onNightTempChanged: if (root.nightOn && nightProcess.running) temperatureTimer.restart();
    Component.onCompleted: root.syncNightProcess()

    Process {
        id: searchProcess
        command: ["sh", "-c", "", "sh", ""]

        stdout: StdioCollector {
            onStreamFinished: root.applySearchOutput(text)
        }
        stderr: StdioCollector {}

        onExited: if (root.fileSearchFor !== root.fileQuery) searchTimer.restart();
    }

    Timer {
        id: searchTimer
        interval: 260
        onTriggered: root.startSearch()
    }

    Process {
        id: recentProcess
        command: ["bash", root.recentScript, "40"]

        stdout: StdioCollector {
            onStreamFinished: root.applyRecentOutput(text)
        }
        stderr: StdioCollector {}

        onExited: root.recentLoading = false
    }

    Process {
        id: nightProcess
        command: ["hyprsunset", "-t", String(root.nightProcessTemp)]
        onExited: nightGuard.restart()
    }

    function hyprsunsetSocketPath() {
        var sock = String(Hyprland.requestSocketPath || "");
        if (sock === "") return "";
        return sock.replace(/[^/]+$/, ".hyprsunset.sock");
    }

    Timer {
        id: temperatureTimer
        interval: 40
        onTriggered: {
            if (root.nightOn && nightProcess.running)
                HyprlandRequest.requestAsync(root.hyprsunsetSocketPath(), "temperature " + root.nightTemp);
        }
    }

    Timer {
        id: nightGuard
        interval: 250
        onTriggered: {
            if (root.nightOn && !nightProcess.running) {
                root.nightError = root.nightFailureText;
                root.setNightOn(false);
                NotificationService.post("Night Shift", root.nightFailureText);
            }
        }
    }

    SystemInhibitor {
        id: inhibitor
        active: root.keepAwake

        onErrorChanged: {
            if (inhibitor.error === "" || !root.keepAwake)
                return;
            root.setKeepAwake(false);
            root.awakeError = root.awakeFailureText;
            NotificationService.post("Keep Awake", root.awakeFailureText);
        }
    }
}
