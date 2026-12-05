// Wallpaper choice, picker model and the still/video apply hand-off.
// Settings persists the choice through one patch of the bar section. The video
// helper owns frame extraction and the cache; this file runs it and commits
// the state it reports once the child exits.
pragma Singleton
import QtQuick
import Quickshell
import Quickshell.Io
import "lib/SettingsSig.js" as SettingsSig

Scope {
    id: s

    property string wallpaperPath: ""
    property bool gaming: GamingService.gaming
    property var weather: null
    readonly property bool darkMode: !(Settings.bar && Settings.bar.darkMode === false)

    property string dir: ""
    property var favs: []
    property string video: ""
    property string restorePath: ""
    property string cmd: ""
    property string appearance: "auto"
    property string pairLight: ""
    property string pairDark: ""
    readonly property bool wpHasPair: pairLight !== "" && pairDark !== ""
    property string wpAppliedPair: ""

    property bool wpOpen: false
    property string wpStatus: ""
    property string wpQuery: ""
    property var wpThumbs: ({})
    property var wpPreviews: ({})
    property var wpDirList: []
    property var wpFavOk: ({})
    property var wpFiles: []
    readonly property var wpShown: {
        var q = s.wpQuery.trim().toLowerCase()
        if (q === "") return s.wpFiles
        return s.wpFiles.filter(function (row) { return row.name.toLowerCase().indexOf(q) >= 0 })
    }
    readonly property string wpDirEff: s.wpResolveDir()

    readonly property var storeKeys: ["wallpaperPath", "wallpaperDir", "wallpaperFavs",
                                     "wallpaperCmd", "wallpaperVideo", "wpRestorePath",
                                     "wpPairLight", "wpPairDark", "wallpaperAppearance"]
    readonly property var storeFields: ({
        wallpaperPath: "wallpaperPath", wallpaperDir: "dir", wallpaperFavs: "favs",
        wallpaperCmd: "cmd", wallpaperVideo: "video", wpRestorePath: "restorePath",
        wpPairLight: "pairLight", wpPairDark: "pairDark", wallpaperAppearance: "appearance"
    })
    readonly property string setwallScript: Paths.config("hypr-lerp/scripts/lerp-setwall.sh")
    readonly property string wallPauseScript: Paths.config("hypr-lerp/scripts/lerp-wallpause.sh")

    property var monData: []
    property var glassClients: []
    readonly property bool videoWall: video !== ""
    property var wallPaused: ({})
    property var screenCovered: ({})
    property var screenFullscreen: ({})

    readonly property bool liveWallGlass: GlassPolicy.mode === "liquid" && (Settings.glass || ({})).liveWallpaper === true
    property var glassProxy: ({})
    property var glassProxyFailed: ({})
    property string glassProxyFor: ""
    readonly property int glassProxyWidth: 720
    readonly property int glassProxyFps: 30
    readonly property string glassVideo: {
        if (!s.liveWallGlass || s.video === "") return ""
        var p = s.glassProxy[s.video]
        if (p) return p
        return s.glassProxyFailed[s.video] === true ? s.video : ""
    }

    signal wallpaperApplied()

    property var storeBaseline: ({})
    property bool storeReady: false
    property bool applyingStore: false

    function storeValue(key) {
        return s[s.storeFields[key]]
    }

    function storeTouch() {
        if (s.applyingStore || !s.storeReady) return
        storeSaveTimer.restart()
    }

    function storeSave() {
        if (!Settings.ready) return
        var delta = SettingsSig.changed(s.storeKeys, s.storeValue, s.storeBaseline)
        if (Object.keys(delta).length === 0) return
        Settings.patch("bar", delta)
        s.storeBaseline = SettingsSig.snapshot(s.storeKeys, s.storeValue)
    }

    function storeLoad() {
        if (!Settings.ready) return
        if (storeSaveTimer.running) {
            storeSaveTimer.stop()
            s.storeSave()
        }
        var wasReady = s.storeReady
        var prevAppearance = s.appearance
        var prevLight = s.pairLight
        var prevDark = s.pairDark
        var bar = Settings.bar || ({})
        s.applyingStore = true
        for (var i = 0; i < s.storeKeys.length; i++) {
            var key = s.storeKeys[i]
            if (bar[key] !== undefined) s[s.storeFields[key]] = bar[key]
        }
        s.applyingStore = false
        s.storeReady = true
        s.storeBaseline = SettingsSig.snapshot(s.storeKeys, s.storeValue)
        if (wasReady && s.wpHasPair && (s.appearance !== prevAppearance || s.pairLight !== prevLight || s.pairDark !== prevDark)) {
            s.wpApplyAppearance()
        }
    }

    Timer { id: storeSaveTimer; interval: 400; onTriggered: s.storeSave() }
    Timer { id: storeLoadTimer; interval: 0; running: true; onTriggered: s.storeLoad() }

    Connections {
        target: Settings
        function onReadyChanged() { storeLoadTimer.restart() }
        function onGenerationChanged() { storeLoadTimer.restart() }
    }

    onWallpaperPathChanged: s.storeTouch()
    onDirChanged: s.storeTouch()
    onFavsChanged: {
        s.storeTouch()
        if (s.wpOpen) s.wpRebuild()
    }
    onVideoChanged: {
        s.storeTouch()
        s.glassProxyEnsure()
    }
    onMonDataChanged: s.recomputeCoverage()
    onGlassClientsChanged: s.recomputeCoverage()
    onVideoWallChanged: {
        s.wallPaused = ({})
        if (s.videoWall) s.recomputeCoverage()
    }
    onLiveWallGlassChanged: s.glassProxyEnsure()
    onRestorePathChanged: s.storeTouch()
    onCmdChanged: s.storeTouch()
    onAppearanceChanged: {
        s.storeTouch()
        if (!s.applyingStore) s.wpApplyAppearance()
    }
    onPairLightChanged: s.storeTouch()
    onPairDarkChanged: s.storeTouch()
    onDarkModeChanged: {
        if (!s.applyingStore && s.appearance === "auto") s.wpApplyAppearance()
    }

    function wpResolveDir() {
        var d = String(s.dir || "").trim()
        if (d === "") d = "~/Pictures/Wallpapers"
        if (d.charAt(0) === "~") d = String(Quickshell.env("HOME") || "") + d.slice(1)
        while (d.length > 1 && d.charAt(d.length - 1) === "/") d = d.slice(0, d.length - 1)
        return d
    }

    function wpName(path) {
        var p = String(path || "")
        var base = p.slice(p.lastIndexOf("/") + 1)
        var dot = base.lastIndexOf(".")
        return dot > 0 ? base.slice(0, dot) : base
    }

    function wpIsVideo(p) {
        return /\.(mp4|webm|mkv|mov|m4v)$/i.test(String(p || ""))
    }

    function hhmmToMin(t) {
        var m = /T(\d+):(\d+)/.exec(String(t || ""))
        return m ? parseInt(m[1], 10) * 60 + parseInt(m[2], 10) : -1
    }

    function wpRow(path, fav) {
        return {
            path: path,
            name: s.wpName(path),
            fav: fav,
            video: s.wpIsVideo(path),
            thumb: s.wpThumbs[path] || "",
            preview: s.wpPreviews[path] || ""
        }
    }

    function wpRebuild() {
        var rows = []
        var seen = ({})
        var list = s.wpDirList
        var favorites = s.favs || []
        for (var i = 0; i < favorites.length; i++) {
            var fp = String(favorites[i] || "")
            if (fp === "" || seen[fp]) continue
            if (list.indexOf(fp) < 0 && !s.wpFavOk[fp]) continue
            seen[fp] = true
            rows.push(s.wpRow(fp, true))
        }
        for (var j = 0; j < list.length; j++) {
            var p = String(list[j] || "")
            if (p === "" || seen[p]) continue
            seen[p] = true
            rows.push(s.wpRow(p, false))
        }
        s.wpFiles = rows
    }

    // Scanner output: A: file, F: favourite still present.
    function wpParse(text) {
        var list = []
        var favok = ({})
        var lines = String(text || "").split("\n")
        for (var i = 0; i < lines.length; i++) {
            var line = lines[i].replace(/\r$/, "")
            var tag = line.slice(0, 2)
            var body = line.slice(2)
            if (tag === "A:") {
                if (body !== "") list.push(body)
            } else if (tag === "F:") {
                if (body !== "") favok[body] = true
            }
        }
        s.wpDirList = list
        s.wpThumbs = ({})
        s.wpPreviews = ({})
        s.wpFavOk = favok
        s.wpRebuild()

        var videos = list.filter(function (p) { return s.wpIsVideo(p) })
        if (thumbProc.running || videos.length === 0) return
        thumbProc.command = ["sh", "-c", [
            'cfg="${XDG_CONFIG_HOME:-$HOME/.config}"',
            'root="${XDG_CACHE_HOME:-$HOME/.cache}/lerp/thumbs"',
            'mkdir -p "$root" 2>/dev/null || exit 0',
            'h="$cfg/hypr-lerp/scripts/lerp-setwall.sh"',
            'for v in "$@"; do',
            '  mt=$(stat -c %Y "$v" 2>/dev/null) || continue',
            '  k=$(printf "%s:%s" "$v" "$mt" | md5sum | cut -c1-16)',
            '  j="$root/$k.jpg"',
            '  w="$root/$k.webp"',
            '  if [ ! -s "$j" ]; then',
            '    ffmpeg -loglevel error -y -ss 1 -i "$v" -frames:v 1 -vf "scale=360:-2" "$j" >/dev/null 2>&1 || true',
            '  fi',
            '  if [ -s "$j" ]; then printf "T:%s\\t%s\\n" "$v" "$j"; fi',
            '  if [ ! -s "$w" ] && [ -x "$h" ]; then',
            '    setsid nice -n 15 "$h" --prepare "$v" >/dev/null 2>&1 &',
            '  fi',
            'done',
            'exit 0'
        ].join("\n"), "sh"].concat(videos)
        thumbProc.running = true
    }

    function wpMergeThumbs(text) {
        var merged = Object.assign({}, s.wpThumbs)
        var lines = String(text || "").split("\n")
        for (var i = 0; i < lines.length; i++) {
            var line = lines[i].replace(/\r$/, "")
            if (line.slice(0, 2) !== "T:") continue
            var body = line.slice(2)
            var tab = body.indexOf("\t")
            if (tab > 0) merged[body.slice(0, tab)] = body.slice(tab + 1)
        }
        s.wpThumbs = merged
        s.wpRebuild()
    }

    function wpToggleFav(path) {
        var list = (s.favs || []).slice()
        var i = list.indexOf(path)
        if (i >= 0) list.splice(i, 1)
        else list.push(path)
        s.favs = list
        s.wpRebuild()
    }

    // Pairs share a folder and base name with light/dark or day/night swapped.
    function wpPairOf(path) {
        var p = String(path || "")
        var slash = p.lastIndexOf("/")
        var dirPart = p.slice(0, slash + 1)
        var base = p.slice(slash + 1)
        var m = /^(.*[-_ ])(light|dark|day|night)(\.[^.\/]+)$/i.exec(base)
        if (!m) return null
        var label = m[2].toLowerCase()
        var swap = { light: "dark", dark: "light", day: "night", night: "day" }
        var isLight = (label === "light" || label === "day")
        var prefix = (m[1] + swap[label] + ".").toLowerCase()
        var list = s.wpDirList
        for (var i = 0; i < list.length; i++) {
            var candidate = String(list[i] || "")
            var cs = candidate.lastIndexOf("/")
            if (candidate.slice(0, cs + 1) !== dirPart) continue
            var lower = candidate.slice(cs + 1).toLowerCase()
            if (lower.length > prefix.length && lower.indexOf(prefix) === 0) {
                return isLight ? { light: p, dark: candidate } : { light: candidate, dark: p }
            }
        }
        return null
    }

    function wpRefresh() {
        if (scanProc.running) return
        var script = [
            'd="$1"; c="$2"; shift 2',
            '[ "$c" = "1" ] && [ ! -d "$d" ] && mkdir -p "$d"',
            'if [ -d "$d" ]; then',
            '  find -L "$d" -maxdepth 3 -type f 2>/dev/null | grep -iE "\\.(jpe?g|png|webp|bmp|gif|mp4|webm|mkv|mov|m4v)$" | sort -V | sed "s/^/A:/"',
            'fi',
            'for f in "$@"; do [ -f "$f" ] && echo "F:$f"; done',
            'exit 0'
        ].join("\n")
        var make = String(s.dir || "").trim() === "" ? "1" : "0"
        scanProc.command = ["sh", "-c", script, "sh", s.wpDirEff, make].concat((s.favs || []).map(String))
        scanProc.running = true
    }

    function wpSetDir(d) {
        s.wpStatus = ""
        s.dir = String(d || "").trim()
        s.wpRefresh()
    }

    function wpToggle() {
        s.wpOpen = !s.wpOpen
        if (s.wpOpen) s.wpRefresh()
    }

    function stopPreamble() {
        return [
            'p="$1"',
            'cfg="${XDG_CONFIG_HOME:-$HOME/.config}"',
            'rm -f "$cfg/lerp/wallpaper-video" "$cfg/lerp/wallpaper-video-play" "$cfg/lerp/wallpaper-video-glass"',
            'if [ -f "${XDG_CACHE_HOME:-$HOME/.cache}/lerp/wallsup.pid" ]; then',
            '  g=$(cat "${XDG_CACHE_HOME:-$HOME/.cache}/lerp/wallsup.pid" 2>/dev/null)',
            '  case "$g" in ""|*[!0-9]*) ;; *) [ "$g" -gt 1 ] && kill -TERM -- "-$g" 2>/dev/null ;; esac',
            '  rm -f "${XDG_CACHE_HOME:-$HOME/.cache}/lerp/wallsup.pid"',
            'fi',
            'pkill -CONT -x mpvpaper 2>/dev/null',
            'pkill -TERM -x mpvpaper 2>/dev/null',
            'sleep 0.2',
            'pkill -KILL -x mpvpaper 2>/dev/null'
        ].join("\n")
    }

    function autoChain() {
        return [
            s.stopPreamble(),
            'if command -v awww >/dev/null 2>&1; then',
            '  if ! awww query >/dev/null 2>&1; then',
            '    if command -v awww-daemon >/dev/null 2>&1; then setsid awww-daemon >/dev/null 2>&1 & fi',
            '    i=0',
            '    while [ "$i" -lt 15 ]; do awww query >/dev/null 2>&1 && break; sleep 0.3; i=$((i+1)); done',
            '  fi',
            '  if awww img "$p" --transition-type fade --transition-duration 0.7; then echo "applied with: awww"; exit 0; fi',
            'fi',
            'if command -v swww >/dev/null 2>&1 && swww query >/dev/null 2>&1; then',
            '  if swww img "$p" --transition-type fade --transition-duration 0.7; then echo "applied with: swww"; exit 0; fi',
            'fi',
            'if pgrep -x hyprpaper >/dev/null 2>&1; then',
            '  if hyprctl hyprpaper wallpaper ",$p" >/dev/null 2>&1; then echo "applied with: hyprpaper"; exit 0; fi',
            '  hyprctl hyprpaper preload "$p" >/dev/null 2>&1',
            '  if hyprctl hyprpaper wallpaper ",$p" >/dev/null 2>&1; then echo "applied with: hyprpaper"; exit 0; fi',
            'fi',
            'if pgrep -x swaybg >/dev/null 2>&1; then',
            '  pkill -x swaybg 2>/dev/null',
            '  setsid swaybg -i "$p" -m fill >/dev/null 2>&1 &',
            '  echo "applied with: swaybg"',
            '  exit 0',
            'fi',
            'echo "no wallpaper daemon accepted the image (tried awww, swww, hyprpaper, swaybg)" >&2',
            'command -v notify-send >/dev/null 2>&1 && notify-send "Wallpaper" "Could not set it: install awww (and start awww-daemon), or set cmd in the shell settings."',
            'exit 1'
        ].join("\n")
    }

    function wpBusy() {
        return wpApplyProc.running || setwallProc.running
    }

    // The user's command with {} standing for the image path.
    function customScript(custom) {
        return s.stopPreamble() + "\n" + custom.split("{}").join('"$1"')
    }

    function startInline(job, script) {
        wpApplyProc.job = job
        wpApplyProc.command = ["sh", "-c", script, "sh", job.path]
        wpApplyProc.running = true
    }

    function startSetwall(job, command) {
        setwallProc.job = job
        setwallProc.command = command
        setwallProc.running = true
    }

    function wpApply(path) {
        if (s.wpBusy()) return
        var pair = s.wpPairOf(path)
        s.pairLight = pair ? pair.light : ""
        s.pairDark = pair ? pair.dark : ""
        s.wpAppliedPair = ""
        if (pair) {
            s.wpApplyAppearance()
            return
        }
        if (s.wpIsVideo(path)) {
            startSetwall({ video: path }, [s.setwallScript, path])
            return
        }
        var custom = (s.cmd || "").trim()
        var script = custom === "" ? s.autoChain() : s.customScript(custom)
        s.startInline({ path: path, pair: "", restore: path, video: "" }, script)
    }

    function wpApplyDone(code) {
        var job = wpApplyProc.job
        var err = String(wpApplyProc.stderr.text || "").trim()
        wpApplyProc.job = null
        if (code !== 0) {
            s.wpStatus = err || "Could not set the wallpaper."
            return
        }
        s.wpStatus = ""
        if (!job) return
        if (!job.video) s.video = ""
        if (job.restore) s.restorePath = job.restore
        if (job.pair) s.wpAppliedPair = job.pair
        if (job.path) s.wallpaperPath = job.path
    }

    function wpVideoDone(code) {
        var job = setwallProc.job
        var err = String(setwallProc.stderr.text || "").trim()
        var out = String(setwallProc.stdout.text || "")
        setwallProc.job = null
        if (code !== 0) {
            s.wpStatus = err || "Could not set the wallpaper."
            return
        }
        s.wpStatus = ""
        if (!job) return
        if (job.video) s.video = job.video
        var frame = out.split("\n").map(function (l) { return l.trim() })
            .filter(function (l) { return l !== "" }).pop()
        if (frame) s.wallpaperPath = frame
    }

    function wpWeatherMin(which, fallback) {
        try {
            var w = s.weather
            if (!w || !w.daily) return fallback
            var arr = which === "sunrise" ? w.daily.sunrise : w.daily.sunset
            if (!arr || arr.length === 0) return fallback
            var v = s.hhmmToMin(arr[0])
            return v > 0 ? v : fallback
        } catch (e) {
            return fallback
        }
    }

    function wpApplyAppearance() {
        if (!s.wpHasPair || s.wpBusy()) return
        var chosen = s.pairLight
        var mode = s.appearance
        if (mode === "dark") {
            chosen = s.pairDark
        } else if (mode === "dynamic") {
            var sunrise = s.wpWeatherMin("sunrise", 390)
            var sunset = s.wpWeatherMin("sunset", 1110)
            var now = new Date()
            var minute = now.getHours() * 60 + now.getMinutes()
            chosen = (minute >= sunrise && minute < sunset) ? s.pairLight : s.pairDark
        } else if (mode === "auto") {
            chosen = s.darkMode ? s.pairDark : s.pairLight
        }
        if (chosen === "" || chosen === s.wpAppliedPair) return
        s.startInline({ path: chosen, pair: chosen, restore: "", video: "" }, s.autoChain())
    }

    onWpDirListChanged: {
        if (s.wpHasPair) return
        var p = s.wpPairOf(s.wallpaperPath)
        if (!p && s.wallpaperPath === "" && s.video === "" && s.restorePath === "") {
            for (var i = 0; i < s.wpDirList.length; i++) {
                if (s.wpName(s.wpDirList[i]).toLowerCase() === "golden gate-dark") {
                    p = s.wpPairOf(s.wpDirList[i])
                    break
                }
            }
        }
        if (!p) return
        s.pairLight = p.light
        s.pairDark = p.dark
        s.wpAppliedPair = ""
        s.wpApplyAppearance()
    }

    function wpRestore() {
        if (s.wpHasPair || s.wpBusy()) return
        if (s.video !== "") {
            startSetwall({ video: s.video }, ["sh", "-c", '[ -x "$1" ] && exec "$1" "$2"', "sh",
                                             s.setwallScript, s.video])
            return
        }
        var p = s.restorePath
        if (!p) return
        var custom = (s.cmd || "").trim()
        var head = '[ -f "$1" ] || exit 0\n'
        var script = custom !== ""
            ? head + s.customScript(custom)
            : head + 'awww query 2>/dev/null | grep -qF -- "$1" && exit 0\n' + s.autoChain()
        s.startInline({ path: p, pair: "", restore: "", video: "" }, script)
    }

    function wpPickFolder() {
        var start = s.wpDirEff
        s.wpOpen = false
        var script = [
            'd="$1"; [ -d "$d" ] || d="$HOME"',
            'if command -v zenity >/dev/null 2>&1; then',
            '  zenity --file-selection --directory --filename="$d/" --title="Wallpaper folder" 2>/dev/null',
            'elif command -v kdialog >/dev/null 2>&1; then',
            '  kdialog --getexistingdirectory "$d" 2>/dev/null',
            'elif command -v yad >/dev/null 2>&1; then',
            '  yad --file --directory --filename="$d/" 2>/dev/null',
            'else',
            '  echo "!nopicker"',
            'fi'
        ].join("\n")
        pickProc.command = ["sh", "-c", script, "sh", start]
        pickProc.running = true
    }

    function wpPickerDone(text) {
        var result = String(text || "").trim()
        if (result === "!nopicker") {
            s.wpStatus = "No folder dialog found (install zenity or kdialog) - type the path instead."
        } else if (result !== "") {
            s.dir = result
            s.wpStatus = ""
        }
        s.wpOpen = true
        s.wpRefresh()
    }

    Process {
        id: scanProc
        stdout: StdioCollector { id: scanOut }
        stderr: StdioCollector {}
        onExited: s.wpParse(scanOut.text)
    }

    Process {
        id: thumbProc
        stdout: StdioCollector { id: thumbOut }
        stderr: StdioCollector {}
        onExited: s.wpMergeThumbs(thumbOut.text)
    }

    Process {
        id: setwallProc
        property var job: null
        stdout: StdioCollector {}
        stderr: StdioCollector {}
        onExited: s.wpVideoDone(exitCode)
    }

    Process {
        id: pickProc
        stdout: StdioCollector { id: pickOut }
        stderr: StdioCollector {}
        onExited: s.wpPickerDone(pickOut.text)
    }

    Process {
        id: wpApplyProc
        property var job: null
        stdout: StdioCollector {}
        stderr: StdioCollector {}
        onExited: (code, status) => {
            s.wpApplyDone(code)
            s.wallpaperApplied()
        }
    }

    function recomputeCoverage() {
        var mons = s.monData
        var clients = s.glassClients
        if (!mons || !clients) return
        var next = {}
        var fullMap = {}
        for (var i = 0; i < mons.length; i++) {
            var m = mons[i]
            var ws = m.activeWorkspace ? m.activeWorkspace.id : -999
            var mw = m.width / (m.scale || 1)
            var mh = m.height / (m.scale || 1)
            var area = 0
            var full = false
            for (var j = 0; j < clients.length; j++) {
                var c = clients[j]
                if (!c.mapped || c.hidden || c.monitor !== m.id || !c.workspace || c.workspace.id !== ws) continue
                if (c.fullscreen > 0 || c.fullscreen === true) { full = true; break }
                if (!c.floating && c.size) area += Math.min(c.size[0], mw) * Math.min(c.size[1], mh)
            }
            next[m.name] = full || area >= mw * mh * 0.86
            fullMap[m.name] = full
        }
        var sameF = true
        for (var f in fullMap) if (fullMap[f] !== (s.screenFullscreen[f] === true)) sameF = false
        if (sameF) for (var f2 in s.screenFullscreen) if (!(f2 in fullMap)) sameF = false
        if (!sameF) s.screenFullscreen = fullMap
        var same = true
        for (var q in next) if (next[q] !== (s.screenCovered[q] === true)) same = false
        if (same) for (var q2 in s.screenCovered) if (!(q2 in next)) same = false
        if (!same) s.screenCovered = next
        if (!s.videoWall) return
        for (var k in next) {
            if (next[k] !== (s.wallPaused[k] === true))
                Quickshell.execDetached([s.wallPauseScript, k, next[k] ? "pause" : "resume"])
        }
        s.wallPaused = next
    }

    // Build one low-res cached copy so blurred glass surfaces do not each decode full-res video.
    function glassProxyEnsure() {
        if (!s.liveWallGlass || s.video === "" || s.glassProxy[s.video] || s.glassProxyFailed[s.video] === true) return
        if (glassProxyBuild.running) return
        s.glassProxyFor = s.video
        glassProxyBuild.command = ["sh", "-c", [
            'v="$1"; w="$2"; f="$3"',
            'command -v ffmpeg >/dev/null 2>&1 || exit 1',
            'd="${XDG_CACHE_HOME:-$HOME/.cache}/lerp/glass"; mkdir -p "$d"',
            'find "$d" -name "*.mp4" -mtime +60 -delete 2>/dev/null',
            'k="$(printf "%s:%s:%s:%s" "$v" "$(stat -c %Y "$v" 2>/dev/null)" "$w" "$f" | md5sum | cut -c1-16)"',
            'o="$d/$k.mp4"',
            'if [ ! -s "$o" ]; then',
            '  t="$d/$k.part.mp4"',
            '  nice -n 15 ffmpeg -loglevel error -y -i "$v" -an -sn -dn -vf "fps=$f,scale=\'min($w,iw)\':-2" -c:v libx264 -preset veryfast -crf 30 -pix_fmt yuv420p -g 60 -movflags +faststart -f mp4 "$t" </dev/null >/dev/null 2>&1 \\',
            '    && mv -f "$t" "$o" || { rm -f "$t"; exit 1; }',
            'fi',
            'printf "P:%s\\n" "$o"'
        ].join("\n"), "sh", s.glassProxyFor, String(s.glassProxyWidth), String(s.glassProxyFps)]
        glassProxyBuild.running = true
    }

    Process {
        id: glassProxyBuild
        stdout: StdioCollector {
            onStreamFinished: {
                var m = /^P:(.+)$/m.exec(text)
                var v = s.glassProxyFor
                if (m) {
                    var ok = Object.assign({}, s.glassProxy)
                    ok[v] = m[1]
                    s.glassProxy = ok
                }
            }
        }
        onExited: (code, status) => {
            var v = s.glassProxyFor
            if (code !== 0 && !s.glassProxy[v]) {
                var bad = Object.assign({}, s.glassProxyFailed)
                bad[v] = true
                s.glassProxyFailed = bad
            }
            s.glassProxyFor = ""
            s.glassProxyEnsure()
        }
    }

    Timer { id: scanTimer; interval: 1500; running: true; onTriggered: s.wpRefresh() }
    Timer { id: appearanceTimer; interval: 2500; running: true; onTriggered: s.wpApplyAppearance() }
    Timer { id: glassProxyTimer; interval: 2500; running: true; onTriggered: s.glassProxyEnsure() }
    Timer { id: restoreTimer; interval: 3500; running: true; onTriggered: s.wpRestore() }
    Timer {
        interval: 60000
        repeat: true
        running: s.wpHasPair && s.appearance === "dynamic" && !s.gaming
        onTriggered: s.wpApplyAppearance()
    }

    function wpApplyPair(lightPath, darkPath) {
        if (s.wpBusy()) return
        var lp = String(lightPath || ""), dp = String(darkPath || "")
        if (lp === "" || dp === "") return
        s.pairLight = lp
        s.pairDark = dp
        s.wpAppliedPair = ""
        s.wpApplyAppearance()
    }

    IpcHandler {
        target: "wallpapers"
        function toggle(): void { s.wpToggle() }
        function set(path: string): void { s.wpApply(path) }
        function setPair(lightPath: string, darkPath: string): void { s.wpApplyPair(lightPath, darkPath) }
        function refresh(): void { s.wpRefresh() }
        function appearance(mode: string): void {
            if (mode === "auto" || mode === "light" || mode === "dark" || mode === "dynamic")
                s.appearance = mode
        }
        function open(): void { if (!s.wpOpen) s.wpToggle() }
        function close(): void { s.wpOpen = false }
    }
}
