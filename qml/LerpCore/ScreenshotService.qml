pragma Singleton

import QtQuick
import Quickshell
import Quickshell.Io
import LerpFiles
import "lib/I18n.js" as I18n

Scope {
    id: root

    property bool shotOpen: false
    property bool shotBusy: false
    property int shotId: 0
    property string shotError: ""
    property bool shotErrorVisible: false
    property var activeWin: null
    readonly property int shotErrorMs: 7000
    readonly property string shotTmp: Paths.runtime("lerp-screenshots")

    readonly property string shotFinishScript: [
        "d=\"$1\"; sv=\"$2\"; cl=\"$3\"; nt=\"$4\"; tmp=\"$5\"; g=\"$6\"",
        "if ! command -v grim >/dev/null 2>&1; then echo 'grim is not installed' >&2; exit 127; fi",
        "tmpd=$(dirname -- \"$tmp\"); mkdir -p \"$tmpd\" && chmod 700 \"$tmpd\"",
        "if [ \"$g\" = '@' ]; then :; elif [ -n \"$g\" ]; then grim -l 1 -g \"$g\" \"$tmp\" || { echo 'grim could not capture that region' >&2; exit 1; }; else grim -l 1 \"$tmp\" || { echo 'grim could not capture the screen' >&2; exit 1; }; fi",
        "[ -s \"$tmp\" ] || { echo 'grim wrote no image' >&2; exit 1; }",
        "f=\"$tmp\"",
        "if [ \"$sv\" = 1 ]; then",
        "  { [ -z \"$d\" ] || [ \"$d\" = \"$HOME\" ]; } && d=\"$HOME/Desktop\"",
        "  case \"$d\" in '~') d=\"$HOME\";; '~/'*) d=\"$HOME/${d#'~/'}\";; esac",
        "  n=\"$d/Screenshot-$(date +%F_%H-%M-%S).png\"",
        "  mkdir -p \"$d\" && mv -f \"$tmp\" \"$n\" && f=\"$n\"",
        "fi",
        "[ \"$cl\" = 1 ] && wl-copy --type image/png < \"$f\"",
        "if [ \"$nt\" = 1 ]; then if [ \"$f\" = \"$tmp\" ]; then notify-send -a Lerp 'Screenshot copied' 'Copied to the clipboard'; else notify-send -a Lerp 'Screenshot saved' \"$f\"; fi; fi",
        "[ \"$f\" = \"$tmp\" ] && rm -f \"$tmp\"",
        "true"
    ].join("\n")

    readonly property string shotSlurpScript: [
        "d=\"$1\"; id=\"$2\"",
        "mkdir -p \"$d\" && chmod 700 \"$d\"",
        "command -v grim >/dev/null 2>&1 || { echo 'grim is not installed' >&2; exit 127; }",
        "command -v slurp >/dev/null 2>&1 || exit 2",
        "hp=\"\"",
        "if [ \"${LERP_SHOT_FREEZE:-1}\" = 1 ] && command -v hyprpicker >/dev/null 2>&1; then",
        "  hyprpicker -r -z -d -q </dev/null >/dev/null 2>&1 &",
        "  hp=$!",
        "  trap '[ -n \"$hp\" ] && kill \"$hp\" 2>/dev/null || true' EXIT INT TERM",
        "  sleep 0.08",
        "fi",
        "geom=$(slurp -d -b '#00000066' -c '#ffffffcc' -s '#00000000' -w 2 </dev/null 2>&1)",
        "rc=$?",
        "if [ \"$rc\" -ne 0 ]; then",
        "  case \"$geom\" in ''|*cancelled*) exit 3 ;; esac",
        "  printf '%s\\n' \"$geom\" >&2",
        "  exit 1",
        "fi",
        "[ -n \"$geom\" ] || exit 3",
        "sleep 0.03",
        "out=\"$d/lerp-screenshot-out-$id.png\"",
        "grim -l 1 -g \"$geom\" \"$out\" </dev/null || { echo 'grim could not capture that region' >&2; exit 1; }",
        "printf '%s\\n' \"$out\""
    ].join("\n")

    function shotFinish(geom, tmpPath) {
        AppHelpers.playSound("shutter", 0.8);
        var tmp = tmpPath || (shotTmp + "/lerp-screenshot-out-" + Date.now() + ".png");
        var sys = Settings.system || ({});
        var dir = sys.screenshotDir ? String(sys.screenshotDir).trim() : "";
        if (dir === "") {
            var desktop = XdgDirs.desktopDir;
            var home = Quickshell.env("HOME") || "";
            dir = (!desktop || desktop === home) ? (home + "/Desktop") : desktop;
        }
        var clip = sys.screenshotClipboard !== false;
        var save = sys.screenshotSave !== false || !clip;
        var notify = sys.screenshotNotify !== false;
        shotError = "";
        shotErrorVisible = false;
        shotFinishProc.command = [
            "sh", "-c", shotFinishScript, "sh",
            dir, save ? "1" : "0", clip ? "1" : "0", notify ? "1" : "0",
            tmp, geom
        ];
        shotFinishProc.running = true;
    }

    function shotFailure(message) {
        var text = String(message || "");
        shotOpen = false;
        shotBusy = false;
        shotError = text;
        shotErrorVisible = text !== "";
        if (text === "") return;
        console.warn("[screenshot] " + text);
        shotErrorTimer.restart();
        NotificationService.post("Screenshot failed", text);
    }

    function shotStartOverlay() {
        var scr = Quickshell.screens, names = [];
        for (var i = 0; i < scr.length; i++) names.push(scr[i].name);
        if (names.length === 0) { shotBusy = false; return; }
        shotSnap.command = [
            "sh", "-c",
            "command -v grim >/dev/null 2>&1 || { echo 'grim is not installed' >&2; exit 127; }; "
            + "d=\"$1\"; i=\"$2\"; shift 2; mkdir -p \"$d\" && chmod 700 \"$d\"; for n in \"$@\"; do grim -t ppm -o \"$n\" \"$d/lerp-screenshot-$i-$n.ppm\" & done; wait; "
            + "for n in \"$@\"; do [ -s \"$d/lerp-screenshot-$i-$n.ppm\" ] || exit 1; done",
            "sh", shotTmp, String(shotId)
        ].concat(names);
        shotSnap.running = true;
    }

    function shotStart() {
        if (shotOpen) { shotClose(); return; }
        if (shotBusy) return;
        if (Quickshell.screens.length === 0) return;
        shotError = "";
        shotErrorVisible = false;
        shotBusy = true;
        shotId++;
        shotSlurpProc.command = ["sh", "-c", shotSlurpScript, "sh", shotTmp, String(shotId) + "-" + Date.now()];
        shotSlurpProc.running = true;
    }

    function shot(region) {
        if (region === "sel") shotStart();
        else shotFinish(region, "");
    }

    function shotWindow(aw) {
        if (!aw || !aw.at || !aw.size) return;
        shot(Math.round(aw.at[0]) + "," + Math.round(aw.at[1]) + " " + Math.round(aw.size[0]) + "x" + Math.round(aw.size[1]));
    }

    function shotClose() {
        shotOpen = false;
        Quickshell.execDetached(["sh", "-c", "rm -f \"$1\"/lerp-screenshot-*.ppm", "sh", shotTmp]);
    }

    IpcHandler {
        target: "screenshot"
        function region(): void { root.shotStart(); }
        function screen(): void { root.shotFinish("", ""); }
        function window(): void { root.shotWindow(root.activeWin); }
    }

    Timer {
        id: shotErrorTimer
        interval: root.shotErrorMs
        onTriggered: root.shotErrorVisible = false
    }

    Process {
        id: shotSlurpProc
        stdout: StdioCollector { id: shotSlurpOut }
        stderr: StdioCollector { id: shotSlurpErr }
        onExited: (code, status) => {
            if (code === 2) { root.shotStartOverlay(); return; }
            root.shotBusy = false;
            if (code === 3) return;
            if (code === 0) {
                var outPath = shotSlurpOut.text.trim();
                if (outPath !== "") { root.shotFinish("@", outPath); return; }
            }
            var why = shotSlurpErr.text.trim();
            if (code === 127 || why.indexOf("not installed") >= 0)
                why = I18n.tr("grim is not installed. Install grim (and slurp if you use an external selector).");
            else if (why === "")
                why = I18n.tr("grim could not snapshot the screen.");
            root.shotFailure(I18n.tr("Region capture failed: ") + why);
        }
    }

    Process {
        id: shotSnap
        stderr: StdioCollector { id: shotSnapErr }
        onExited: (code, status) => {
            root.shotBusy = false;
            if (code === 0) { root.shotOpen = true; return; }
            var why = shotSnapErr.text.trim();
            if (code === 127 || why.indexOf("not installed") >= 0)
                why = I18n.tr("grim is not installed. Install grim (and slurp if you use an external selector).");
            else if (why === "")
                why = I18n.tr("grim could not snapshot the screen.");
            root.shotClose();
            root.shotFailure(I18n.tr("Region capture failed: ") + why);
        }
    }

    Process {
        id: shotFinishProc
        stderr: StdioCollector { id: shotFinishErr }
        onExited: (code, status) => {
            if (code === 0) return;
            var why = shotFinishErr.text.trim();
            if (code === 127 || why.indexOf("not installed") >= 0)
                why = I18n.tr("grim is not installed. Install grim (and wl-clipboard for clipboard copy).");
            else if (why === "")
                why = I18n.tr("grim could not capture the screen.");
            root.shotFailure(I18n.tr("Screenshot failed: ") + why);
        }
    }
}
