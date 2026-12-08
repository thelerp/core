// Application catalog, launcher rows, menu models, session actions and the
// shell's menu IPC. Presentation (open menu, selected row, geometry) stays in
// the bar and popover components.
pragma Singleton
import QtQuick
import Quickshell
import Quickshell.Hyprland
import Quickshell.Io
import Quickshell.Wayland
import LerpSystem
import "." as Core
import "lib/I18n.js" as I18n

Scope {
    id: s

    readonly property var barCfg: Settings.bar || ({})
    readonly property var spotlightCfg: Settings.spotlight || ({})
    readonly property var systemCfg: Settings.system || ({})
    readonly property var appUsage: Core.State.appUsage || Object.create(null)
    readonly property string terminal: String(systemCfg.terminal || "").trim() !== "" ? String(systemCfg.terminal) : "kitty"
    readonly property string filesCmd: String(systemCfg.filesCmd || "") || "xdg-open \"$HOME\""
    readonly property var activeTl: ToplevelManager.activeToplevel
    readonly property string activeAppId: activeTl && activeTl.appId ? String(activeTl.appId) : ""

    // The bar uses the same rule for its menu titles.
    readonly property string appName: {
        var id = activeAppId
        if (id === "") return I18n.tr("Desktop")
        if (id === "org.quickshell") return "Lerp"
        var entry = AppHelpers.lookup(id)
        return entry ? String(entry.name || "") : id
    }

    property var activeWin: null
    property int _activeReqId: 0
    onActiveTlChanged: s.refreshActive()

    function refreshActive() {
        if (s._activeReqId > 0)
            HyprlandRequest.cancel(s._activeReqId)
        s._activeReqId = HyprlandRequest.requestAsync(Hyprland.requestSocketPath, "j/activewindow")
    }

    Connections {
        target: HyprlandRequest
        function onFinished(requestId, reply, ok) {
            if (requestId !== s._activeReqId) return
            s._activeReqId = 0
            if (!ok) {
                s.activeWin = null
                return
            }
            var parsed = null
            try {
                parsed = JSON.parse(reply)
            } catch (failure) {
            }
            s.activeWin = parsed && parsed.address ? parsed : null
        }
    }

    function needle(query) {
        return String(query || "").trim().toLowerCase()
    }

    readonly property var appList: {
        var apps = DesktopEntries.applications.values.filter(function(entry) { return !entry.noDisplay })
        apps.sort(function(a, b) { return (a.name || "").localeCompare(b.name || "") })
        return apps
    }

    readonly property var appCats: {
        var m = Object.create(null)
        m[I18n.tr("Games")] = ["Game"]
        m[I18n.tr("Productivity & Finance")] = ["Office", "Finance"]
        m[I18n.tr("Internet & Social")] = ["Network", "WebBrowser"]
        m[I18n.tr("Developer Tools")] = ["Development"]
        m[I18n.tr("Graphics & Design")] = ["Graphics"]
        m[I18n.tr("Music & Video")] = ["AudioVideo", "Audio", "Video"]
        m[I18n.tr("Education & Science")] = ["Education", "Science"]
        m[I18n.tr("System")] = ["Settings", "System"]
        m[I18n.tr("Utilities")] = ["Utility"]
        return m
    }

    readonly property var catOrder: [
        I18n.tr("Games"), I18n.tr("Productivity & Finance"), I18n.tr("Internet & Social"), I18n.tr("Developer Tools"),
        I18n.tr("Graphics & Design"), I18n.tr("Music & Video"), I18n.tr("Education & Science"), I18n.tr("Utilities"), I18n.tr("System")
    ]

    function appCategory(entry) {
        var categories = entry.categories || []
        for (var group in appCats) {
            if (Object.prototype.hasOwnProperty.call(appCats, group)
                    && appCats[group].some(function(token) { return categories.indexOf(token) >= 0 })) return group
        }
        return I18n.tr("Utilities")
    }

    readonly property var appSections: {
        var apps = appList
        var used = apps.map(function(app, i) {
            var count = Object.prototype.hasOwnProperty.call(appUsage, app.id) ? Number(appUsage[app.id]) : 0
            return { app: app, count: isFinite(count) ? count : 0, order: i }
        }).filter(function(u) { return u.count > 0 })
        used.sort(function(a, b) { return b.count - a.count || a.order - b.order })

        var suggestions = used.slice(0, 10).map(function(u) { return u.app })
        for (var a = 0; a < apps.length && suggestions.length < 5; a++) {
            var id = apps[a].id
            if (!suggestions.some(function(x) { return x.id === id })) suggestions.push(apps[a])
        }

        var buckets = Object.create(null)
        apps.forEach(function(app) {
            var group = appCategory(app)
            if (!buckets[group]) buckets[group] = []
            buckets[group].push(app)
        })
        var sections = [{ name: I18n.tr("Suggestions"), apps: suggestions }]
        catOrder.forEach(function(name) {
            if (Object.prototype.hasOwnProperty.call(buckets, name)) sections.push({ name: name, apps: buckets[name] })
        })
        return sections
    }

    function searchApps(query) {
        var q = needle(query)
        if (q === "") return []
        var scored = []
        appList.forEach(function(entry, i) {
            var name = (entry.name || "").toLowerCase()
            var generic = (entry.genericName || "").toLowerCase()
            var comment = (entry.comment || "").toLowerCase()
            var score = 0
            if (name === q) score = 100
            else if (name.indexOf(q) === 0) score = 80
            else if (name.indexOf(" " + q) >= 0) score = 60
            else if (name.indexOf(q) >= 0) score = 40
            else if (generic.indexOf(q) >= 0) score = 25
            else if (comment.indexOf(q) >= 0) score = 10
            else if ((entry.keywords || []).some(function(k) { return k.toLowerCase().indexOf(q) >= 0 })) score = 15
            if (score > 0) {
                var bonus = Object.prototype.hasOwnProperty.call(appUsage, entry.id) ? Number(appUsage[entry.id]) : 0
                scored.push({ entry: entry, score: score + Math.min(isFinite(bonus) ? bonus : 0, 20), order: i })
            }
        })
        scored.sort(function(a, b) { return b.score - a.score || a.order - b.order })
        return scored.map(function(hit) { return hit.entry })
    }

    function appSearchSection(query) {
        var hits = searchApps(query)
        return hits.length > 0 ? [{ name: I18n.tr("Top Hits"), apps: hits }] : []
    }

    readonly property string lockHelper: Paths.config("quickshell/LerpLock/lock-via-ipc.sh")

    function iconSrc(name, logicalPx) { return AppHelpers.iconSrc(name, logicalPx) }
    function appKind(id) { return AppHelpers.appKind(id) }

    function appRunner(entry) {
        return function() { s.launchApp(entry) }
    }

    function appItems(query, limit) {
        var hits = searchApps(query)
        var max = limit === undefined ? 200 : Math.floor(Number(limit))
        var rows = []
        for (var i = 0; i < hits.length && i < max; i++) {
            var entry = hits[i]
            rows.push({ title: entry.name, sub: entry.genericName || I18n.tr("Application"),
                        icon: entry.icon || "", glyph: "", confirm: false, run: appRunner(entry) })
        }
        return rows
    }

    function action(title, glyph, confirm, run) {
        return { title: title, sub: I18n.tr("Action"), icon: "", glyph: glyph, confirm: confirm, run: run }
    }

    function actionItems(query) {
        var rows = [
            action(I18n.tr("Lock Screen"), "lock", false, function() { s.lockScreen() }),
            action(I18n.tr("Sleep"), "moon", false, function() { s.sleepMachine() }),
            action(I18n.tr("System Settings…"), "gear", false, function() { s.openSettings() }),
            action(I18n.tr("Log Out"), "logout", true, function() { s.logOut() }),
            action(I18n.tr("Restart"), "restart", true, function() { AppHelpers.sh("systemctl reboot") }),
            action(I18n.tr("Shut Down"), "power", true, function() { AppHelpers.sh("systemctl poweroff") })
        ]
        var q = needle(query)
        if (q === "") return rows
        return rows.filter(function(row) { return row.title.toLowerCase().indexOf(q) >= 0 })
    }

    // Delay so the launcher surface closes before the app starts.
    property var launchPending: null
    Timer {
        id: launchTimer
        interval: 120
        onTriggered: {
            var entry = s.launchPending
            s.launchPending = null
            s.runEntry(entry)
        }
    }

    function launchApp(entry) {
        if (!entry) return
        var usage = Object.create(null)
        for (var key in appUsage) {
            if (Object.prototype.hasOwnProperty.call(appUsage, key))
                usage[key] = appUsage[key]
        }
        var prev = Object.prototype.hasOwnProperty.call(usage, entry.id) ? Number(usage[entry.id]) : 0
        usage[entry.id] = (isFinite(prev) ? prev : 0) + 1
        Core.State.set("appUsage", usage)
        launchPending = entry
        launchTimer.restart()
    }

    function runEntry(entry) {
        if (!entry) return
        var command = Array.prototype.map.call(entry.command || [], function(part) { return String(part) })
        if (entry.runInTerminal === true && command.length > 0) {
            var working = entry.workingDirectory ? String(entry.workingDirectory) : ""
            var termParts = terminal.trim().split(/\s+/).filter(function(part) { return part !== "" })
            var script = 'wd=$1; n=$2; shift 2; '
                + '[ -n "$wd" ] && cd -- "$wd" 2>/dev/null || true; '
                + 'if [ "$n" -gt 0 ] && command -v "$1" >/dev/null 2>&1; then exec "$@"; fi; '
                + 'shift $((n + 1)); '
                + 'for tm in kitty alacritty foot wezterm ghostty konsole xterm; '
                + 'do if command -v "$tm" >/dev/null 2>&1; then exec "$tm" -e "$@"; fi; done'
            Quickshell.execDetached(
                ["sh", "-c", script, "sh", working, String(termParts.length)]
                    .concat(termParts, ["-e"], command))
            return
        }
        entry.execute()
    }

    function calcValue(expression) {
        var text = String(expression)
        if (!/[0-9]/.test(text) || !/^[0-9\s+\-*/%.()xX×÷]*$/.test(text)) return null
        var source = text.replace(/[xX×]/g, "*").replace(/÷/g, "/")
        var pos = 0
        var invalid = false

        // Next character after skipping spaces.
        function peek() {
            while (/\s/.test(source.charAt(pos))) pos++
            return source.charAt(pos)
        }
        function digits() {
            var start = pos
            while (/[0-9]/.test(source.charAt(pos))) pos++
            return pos - start
        }
        function number() {
            peek()
            var start = pos
            var count = digits()
            if (source.charAt(pos) === ".") { pos++; count += digits() }
            if (count === 0) throw new Error("number")
            return parseFloat(source.slice(start, pos))
        }
        function primary() {
            if (peek() !== "(") return number()
            pos++
            var value = addition()
            if (peek() !== ")") throw new Error("parenthesis")
            pos++
            return value
        }
        function unary() {
            var c = peek()
            if (c === "+") { pos++; return unary() }
            if (c === "-") { pos++; return -unary() }
            return primary()
        }
        function multiplication() {
            var value = unary()
            for (var op = peek(); op === "*" || op === "/" || op === "%"; op = peek()) {
                pos++
                var rhs = unary()
                if (op !== "*" && rhs === 0) { invalid = true; return 0 }
                value = op === "*" ? value * rhs : op === "/" ? value / rhs : value % rhs
            }
            return value
        }
        function addition() {
            var value = multiplication()
            for (var op = peek(); op === "+" || op === "-"; op = peek()) {
                pos++
                var rhs = multiplication()
                value = op === "+" ? value + rhs : value - rhs
            }
            return value
        }

        var result
        try {
            result = addition()
        } catch (failure) {
            return null
        }
        if (peek() !== "" || invalid || !isFinite(result)) return null
        return result
    }

    function copyRow(title, sub, glyph, text) {
        return { title: title, sub: sub, icon: "", glyph: glyph,
                 run: function() { Quickshell.execDetached(["wl-copy", "--", text]) } }
    }

    function conversion(query) {
        var match = /^(-?(?:\d+(?:\.\d+)?|\.\d+))\s*([a-z°]+)\s*(?:to|in)\s+([a-z°]+)$/i.exec(needle(query))
        if (!match) return null

        var amount = Number(match[1])
        var from = match[2].toLowerCase()
        var to = match[3].toLowerCase()
        var temps = ["c", "°c", "f", "°f"]
        var length = Object.assign(Object.create(null), { mm: 0.001, cm: 0.01, m: 1, km: 1000, in: 0.0254, ft: 0.3048, mi: 1609.344 })
        var mass = Object.assign(Object.create(null), { g: 0.001, kg: 1, lb: 0.45359237, oz: 0.0283495 })
        var volume = Object.assign(Object.create(null), { ml: 0.001, l: 1, gal: 3.78541 })
        var time = Object.assign(Object.create(null), { ms: 0.001, s: 1, min: 60, h: 3600 })
        var result = NaN

        if (temps.indexOf(from) >= 0 && temps.indexOf(to) >= 0) {
            var celsius = (from === "c" || from === "°c") ? amount : (amount - 32) * 5 / 9
            result = (to === "c" || to === "°c") ? celsius : celsius * 9 / 5 + 32
        } else {
            var table = [length, mass, volume, time].filter(function(t) {
                return Object.prototype.hasOwnProperty.call(t, from) && Object.prototype.hasOwnProperty.call(t, to)
            })[0]
            if (table) result = amount * table[from] / table[to]
        }
        if (!isFinite(result)) return null
        return copyRow(String(Number(result.toPrecision(7))) + " " + to, I18n.tr("Unit conversion"), "link", String(result))
    }

    function windowItems(query) {
        var q = needle(query)
        if (q === "") return []
        var source = Hyprland.toplevels.values
        var rows = []
        for (var i = 0; i < source.length && rows.length < 4; i++) {
            var top = source[i]
            var ipc = top.lastIpcObject || ({})
            var title = String(ipc.title || top.title || "")
            var cls = String(ipc["class"] || top.appId || "")
            var entry = AppHelpers.lookup(cls)
            var name = String((entry && entry.name) || cls)
            if ((title + " " + cls + " " + name).toLowerCase().indexOf(q) < 0) continue
            var address = AppHelpers.normalizeAddress(ipc.address || top.address, false)
            var wsId = ipc.workspace ? Math.floor(Number(ipc.workspace.id)) : 0
            var workspace = (isFinite(wsId) && wsId > 0) ? wsId : 0
            var safeCls = AppHelpers.hasControlChars(cls) ? "" : cls
            rows.push({
                title: title || name || cls,
                sub: I18n.tr("Open Window"),
                icon: entry ? iconSrc(entry.icon, 24) : "",
                glyph: "layers",
                run: (function(addr, ws, klass) {
                    return function() { SwitcherService.focus(addr, ws, klass) }
                })(address, workspace, safeCls)
            })
        }
        return rows
    }

    function pathItem(path, isDirectory, subPrefix) {
        var original = String(path || "")
        var home = String(Quickshell.env("HOME") || "")
        var shown = home !== "" && original.indexOf(home + "/") === 0 ? "~" + original.slice(home.length) : original
        return {
            title: original.slice(original.lastIndexOf("/") + 1) || original,
            sub: (subPrefix ? subPrefix + " · " : "") + shown,
            path: true,
            icon: "",
            glyph: isDirectory ? "folder" : "doc",
            run: function() { DesktopToolsService.openPath(original) }
        }
    }

    function fileNote(title) {
        return { title: title, sub: I18n.tr("Files"), icon: "", glyph: "folder" }
    }

    function fileItems(query) {
        var hits = DesktopToolsService.fileHits || []
        var rows = []
        for (var i = 0; i < hits.length && rows.length < 60; i++) {
            var hit = hits[i]
            var p = hit && hit.path !== undefined ? hit.path : hit
            if (!p) continue
            rows.push(pathItem(p, false, ""))
        }
        return rows
    }

    function recentItems() {
        var hits = DesktopToolsService.recentHits || []
        var rows = []
        for (var i = 0; i < hits.length && rows.length < 40; i++) {
            var hit = hits[i]
            if (hit) rows.push(pathItem(hit.path, hit.kind === "d", DesktopToolsService.relTime(hit.t)))
        }
        return rows
    }

    function pluginCommandItems(query) {
        var cmdHost = Plugins.commandHost
        if (!cmdHost) return []
        // Reading generation makes bindings that call this re-run when plugins change.
        void Plugins.generation
        var q = needle(query)
        if (q === "") return []
        var commands
        try {
            commands = cmdHost.list()
        } catch (failure) {
            commands = null
        }
        if (!commands) return []
        var rows = []
        for (var i = 0; i < commands.length; i++) {
            var command = commands[i]
            if (!command) continue
            var title = String(command.title || "")
            var sub = String(command.subtitle || "")
            if (title.toLowerCase().indexOf(q) < 0 && sub.toLowerCase().indexOf(q) < 0) continue
            var icon = String(command.icon || "")
            var isImage = icon.indexOf("/") >= 0 || icon.indexOf(".") >= 0
            rows.push({
                title: title,
                sub: sub,
                icon: isImage ? icon : "",
                glyph: isImage ? "" : icon,
                run: (function(pluginId, id) {
                    return function() { cmdHost.run(pluginId, id) }
                })(String(command.pluginId), String(command.id))
            })
        }
        return rows
    }

    function homeItems(query) {
        var raw = String(query || "")
        var allowApps = spotlightCfg.spotlightApps !== false
        var allowFiles = spotlightCfg.spotlightFiles !== false
        var allowCalc = spotlightCfg.spotlightCalc !== false
        var allowActions = spotlightCfg.spotlightActions !== false
        var allowWindows = spotlightCfg.spotlightWindows !== false
        var allowWeb = spotlightCfg.spotlightWeb !== false
        var fileMatch = /^\s*(?:file|find)\s+/i.exec(raw)
        if (fileMatch) {
            if (!allowFiles) return []
            var fileQuery = raw.slice(fileMatch[0].length).trim().toLowerCase()
            if (fileQuery === "") {
                var recents = recentItems()
                if (recents.length > 0) return recents
                return [fileNote(DesktopToolsService.recentLoading ? I18n.tr("Loading recent files…") : I18n.tr("No recent files"))]
            }
            if (DesktopToolsService.fileQuery !== fileQuery) DesktopToolsService.updateFileSearch(fileQuery)
            var files = fileItems(fileQuery)
            if (files.length > 0) return files
            return [fileNote(DesktopToolsService.fileSearchPending ? I18n.tr("Searching files…") : I18n.tr("No matching files"))]
        }

        var q = raw.trim()
        var rows = (q !== "" && allowApps) ? appItems(q, 4) : []
        if (allowCalc && q !== "") {
            var converted = conversion(q)
            if (converted) {
                rows.unshift(converted)
            } else if (q.charAt(0) === "=" || /[+*/%xX×÷()]/.test(q)) {
                var value = calcValue(q.replace(/^=\s*/, ""))
                if (value !== null)
                    rows.unshift(copyRow(String(Number(value.toPrecision(10))), I18n.tr("Calculator · Return to copy"), "search", String(value)))
            }
        }

        if (allowWindows) {
            var windows = windowItems(q)
            for (var w = 0; w < windows.length && rows.length < 6; w++) rows.push(windows[w])
        }

        var ql = needle(q)
        if (allowActions) {
            var actions = actionItems(q)
            for (var a = 0; a < actions.length && rows.length < 6; a++) {
                if (actions[a].title.toLowerCase().indexOf(ql) === 0) rows.push(actions[a])
            }
        }

        if (allowWeb && q !== "" && rows.length < 7) {
            var web = "https://search.brave.com/search?q=" + encodeURIComponent(q)
            rows.push({
                title: I18n.tr("Search the web for “") + q + "”",
                sub: I18n.tr("Web Search · Return to open"),
                icon: "",
                glyph: "search",
                run: function() { Quickshell.execDetached(["xdg-open", web]) }
            })
        }

        if (rows.length > 8) rows = rows.slice(0, 8)
        return allowActions ? rows.concat(pluginCommandItems(q)) : rows
    }

    function mi(label, shortcut, run) {
        return { kind: "item", label: label, shortcut: shortcut || "", run: run }
    }
    function mc(label, run) {
        return { kind: "item", label: label, shortcut: "", run: run, confirm: true }
    }
    function msep() { return { kind: "sep" } }
    function ico(item, glyph) { item.glyph = glyph; return item }
    function hlx(expression) { Hyprland.dispatch(expression) }

    function menuModelFor(name) {
        if (name === "system" || name === "lerp") {
            return [
                ico(mi(I18n.tr("About This Linux"), "", function() { s.aboutRequested() }), "m_about"),
                msep(),
                ico(mi(I18n.tr("System Settings…"), "", function() { s.openSettings() }), "gear"),
                msep(),
                ico(mi(I18n.tr("Sleep"), "", function() { s.sleepMachine() }), "moon"),
                ico(mc(I18n.tr("Restart…"), function() { AppHelpers.sh("systemctl reboot") }), "m_restart"),
                ico(mc(I18n.tr("Shut Down…"), function() { AppHelpers.sh("systemctl poweroff") }), "m_power"),
                msep(),
                ico(mi(I18n.tr("Lock Screen"), "", function() { s.lockScreen() }), "m_lock"),
                ico(mc(I18n.tr("Log Out…"), function() { s.logOut() }), "m_logout")
            ]
        }
        if (name !== "app") return []

        if (activeAppId === "") {
            return [
                mi(I18n.tr("New Terminal"), "", function() { AppHelpers.sh(s.terminal) }),
                mi(I18n.tr("Open Home Folder"), "", function() { AppHelpers.sh(s.filesCmd) }),
                msep(),
                mi(I18n.tr("Search…"), "", function() { s.spotlightSearchRequested() })
            ]
        }

        var focused = appName
        return [
            mi(I18n.tr("About ") + focused, "", function() { s.aboutActive(s.activeWin, focused) }),
            msep(),
            mi(I18n.tr("Hide ") + focused, "", function() {
                hlx('hl.dsp.window.move({ workspace = "special:hidden", follow = false })')
            }),
            mi(I18n.tr("Show Hidden Windows"), "", function() { hlx('hl.dsp.workspace.toggle_special("hidden")') }),
            msep(),
            mi(I18n.tr("Quit ") + focused, "Ctrl+Q", function() { s.quitActive() }),
            mc(I18n.tr("Force Quit ") + focused, function() { s.forceQuitActive(s.activeWin) })
        ]
    }

    function lockScreen() {
        Quickshell.execDetached(["sh", lockHelper])
    }
    function sleepMachine() {
        // Wait for LerpLock to confirm the session is locked before suspending.
        Quickshell.execDetached(["sh", "-c", 'sh "$1" --wait && systemctl suspend', "sh", lockHelper])
    }
    function logOut() {
        AppHelpers.sh('if command -v uwsm >/dev/null 2>&1 && uwsm check is-active >/dev/null 2>&1; then uwsm stop; else hyprctl dispatch "hl.dsp.exit()"; fi')
    }
    function openSettings() { settingsRequested("") }
    function wifiJoin(ssid) {
        var value = String(ssid || "").trim()
        if (value !== "") wifiJoinRequested(value)
    }

    function aboutActive(window, name) {
        var lines = [I18n.tr("Class: ") + (window && window["class"] !== undefined ? window["class"] : activeAppId)]
        if (window) {
            lines.push(I18n.tr("PID: ") + (window.pid === undefined ? "" : window.pid))
            if (window.workspace && window.workspace.name !== undefined) lines.push(I18n.tr("Workspace: ") + window.workspace.name)
            if (window.title !== undefined && window.title !== "") lines.push(I18n.tr("Title: ") + window.title)
        }
        NotificationService.post(I18n.tr("About ") + name, lines.join("\n"))
    }

    function forceQuitActive(window) {
        var pid = Math.floor(Number(window && window.pid))
        if (!isFinite(pid) || pid <= 1) return
        if (typeof ProcessInfo !== "undefined" && typeof ProcessInfo.terminatePid === "function")
            ProcessInfo.terminatePid(pid, true)
        else
            Quickshell.execDetached(["kill", "-9", String(pid)])
    }

    function quitActive() {
        var matches = ToplevelManager.toplevels.values.filter(function(top) { return top.appId === activeAppId })
        closeQuietlyRequested(function() {
            // One window failing to close must not stop the others.
            for (var c = 0; c < matches.length; c++) {
                try { matches[c].close() } catch (failure) {}
            }
        })
    }

    function keys(mods, key) {
        return function() {
            var address = String(activeWin && activeWin.address || "")
            Quickshell.execDetached(AppHelpers.keysCommand(mods, key, address))
        }
    }

    IpcHandler {
        target: "bar"
        function toggle(): void { Settings.patch("bar", { barEnabled: s.barCfg.barEnabled === false }) }
    }

    IpcHandler {
        target: "controlcenter"
        function open(): void { s.controlCentreRequested(true) }
        function close(): void { s.controlCentreRequested(false) }
    }

    IpcHandler {
        target: "hardware"
        function volumeUp(): void { AudioService.hwVolume(0.05); }
        function volumeDown(): void { AudioService.hwVolume(-0.05); }
        function mute(): void { AudioService.hwMute(); }
        function micMute(): void { AudioService.hwMicMute(); }
        function brightnessUp(): void { s.brightnessStepRequested(0.05); }
        function brightnessDown(): void { s.brightnessStepRequested(-0.05); }
        function keyboardUp(): void { s.keyboardStepRequested(0.1); }
        function keyboardDown(): void { s.keyboardStepRequested(-0.1); }
    }

    IpcHandler {
        target: "spotlight"
        function toggle(): void { s.spotlightSearchRequested() }
        function clipboard(): void { s.spotlightPanelRequested("clip") }
        function emoji(): void { s.spotlightPanelRequested("emoji") }
        function apps(): void { s.spotlightPanelRequested("apps") }
        function query(q: string): void { s.spotlightQueryRequested(q) }
    }

    signal closeQuietlyRequested(var close)
    signal controlCentreRequested(bool open)
    signal wifiJoinRequested(string ssid)
    signal settingsRequested(string pane)
    signal brightnessStepRequested(real delta)
    signal keyboardStepRequested(real delta)
    signal spotlightSearchRequested()
    signal spotlightPanelRequested(string mode)
    signal spotlightQueryRequested(string query)
    signal aboutRequested()
}
