// State behind the Alt+Tab switcher.
pragma Singleton
import QtQml
import QtQuick
import Quickshell
import Quickshell.Hyprland
import Quickshell.Io
import Quickshell.Wayland

Scope {
    id: root

    property bool swOpen: false
    property var swApps: []
    property int swIndex: 0
    property var swMru: []
    property var pending: null

    // Recently focused windows, newest first.
    function track() {
        var active = ToplevelManager.activeToplevel;
        if (!active || (swMru.length > 0 && swMru[0] === active))
            return;
        var mru = [active];
        for (var i = 0; i < swMru.length && mru.length < 60; i++) {
            if (swMru[i] !== active)
                mru.push(swMru[i]);
        }
        swMru = mru;
    }

    Connections {
        target: ToplevelManager
        function onActiveToplevelChanged() { root.track(); }
    }

    function hyprToplevelFor(win) {
        if (!win || !Hyprland.toplevels || !Hyprland.toplevels.values)
            return null;
        var windows = Hyprland.toplevels.values;
        for (var i = 0; i < windows.length; i++) {
            if (windows[i] && windows[i].wayland === win)
                return windows[i];
        }
        return null;
    }

    function rawWorkspaceId(workspace) {
        return workspace && workspace.id !== undefined && workspace.id !== 0 ? workspace.id : 0;
    }

    function windowWorkspace(win) {
        if (!win)
            return 0;
        var ht = hyprToplevelFor(win);
        if (ht)
            return rawWorkspaceId(ht.workspace) || rawWorkspaceId((ht.lastIpcObject || {}).workspace);
        return rawWorkspaceId(win.workspace) || rawWorkspaceId((win.lastIpcObject || {}).workspace);
    }

    function currentWorkspaceId() {
        var fw = Hyprland.focusedWorkspace;
        if (fw && fw.id !== undefined && fw.id !== 0)
            return fw.id;
        return windowWorkspace(ToplevelManager.activeToplevel);
    }

    // The focused window first, then the most recently used, then the rest on the active workspace.
    function windowOrder() {
        var curWs = currentWorkspaceId();
        var all = [];
        var source = ToplevelManager.toplevels.values;
        for (var i = 0; i < source.length; i++) {
            var win = source[i];
            if (!win)
                continue;
            if (curWs !== 0) {
                var ws = windowWorkspace(win);
                if (ws !== 0 && ws !== curWs)
                    continue;
            }
            all.push(win);
        }

        var candidates = [ToplevelManager.activeToplevel].concat(swMru, all);
        var order = [];
        for (var c = 0; c < candidates.length; c++) {
            var cand = candidates[c];
            if (cand && all.indexOf(cand) >= 0 && order.indexOf(cand) < 0)
                order.push(cand);
        }
        return order;
    }
    // The app id, display name and icon shown for a window.
    function appInfo(win, cls) {
        if (cls === "org.quickshell")
            return { id: cls, name: "Lerp", icon: AppHelpers.logoPath };
        var entry = AppHelpers.lookup(cls) || {};
        return { id: cls, name: entry.name || cls, icon: entry.icon || "" };
    }

    // One entry per app, ordered by how recently its windows were used.
    function build() {
        var apps = [];
        var seen = {};
        var order = windowOrder();
        for (var o = 0; o < order.length; o++) {
            var win = order[o];
            var cls = win.appId || "";
            if (cls === "")
                continue;

            var info = appInfo(win, cls);
            if (seen[info.id] !== undefined) {
                apps[seen[info.id]].count++;
                continue;
            }
            seen[info.id] = apps.length;
            apps.push({ appId: info.id, cls: cls, name: info.name, icon: info.icon,
                        win: win, count: 1 });
        }
        return apps;
    }

    function icon(app) {
        if (app.icon)
            return AppHelpers.iconSrc(app.icon, 48);
        var path = Icons.src(app.appId, 48);
        if (!path)
            path = Icons.src(String(app.appId || "").toLowerCase(), 48);
        return path || AppHelpers.iconSrc("", 48);
    }

    function next(direction) {
        if (!swOpen) {
            var apps = build();
            if (apps.length === 0)
                return;
            swApps = apps;
            // Index 0 is the current app, so the first press selects the previous one.
            swIndex = 0;
            swOpen = true;
        }
        var count = swApps.length;
        swIndex = (swIndex + (direction >= 0 ? 1 : count - 1)) % count;
    }

    function select(index) {
        swIndex = index;
    }

    function cancel() {
        swOpen = false;
    }

    // The live window for an app entry: the same handle, else the same class.
    // Among the class matches the one with the same title wins.
    function liveWindow(app) {
        var windows = Hyprland.toplevels.values;
        for (var i = 0; i < windows.length; i++) {
            if (windows[i].wayland === app.win)
                return windows[i];
        }

        var cls = (app.cls || app.appId || "").toLowerCase();
        var title = app.win.title || "";
        var curWs = currentWorkspaceId();
        var sameClass = null;
        var sameWsClass = null;
        var otherWsTitle = null;
        for (var j = 0; j < windows.length; j++) {
            var info = windows[j].lastIpcObject || {};
            if (String(info["class"] || "").toLowerCase() !== cls)
                continue;
            var wWs = rawWorkspaceId(windows[j].workspace) || rawWorkspaceId(info.workspace);
            var onCur = curWs !== 0 && wWs === curWs;
            if (String(info.title || "") === title) {
                if (onCur || curWs === 0)
                    return windows[j];
                if (!otherWsTitle)
                    otherWsTitle = windows[j];
            }
            if (onCur && !sameWsClass)
                sameWsClass = windows[j];
            if (!sameClass)
                sameClass = windows[j];
        }
        return sameWsClass || otherWsTitle || sameClass;
    }

    // Focus the selected app and close the switcher.
    function commit() {
        if (!swOpen)
            return;
        var app = swApps[swIndex];
        swOpen = false;
        if (!app || !app.win)
            return;

        try {
            Hyprland.refreshToplevels();
        } catch (e) {
        }

        var hit = liveWindow(app);
        if (!hit && !app.appId) {
            try {
                app.win.activate();
            } catch (e) {
            }
            return;
        }

        var address = "";
        var workspace = 0;
        if (hit) {
            address = String(hit.address);
            if (address.indexOf("0x") !== 0)
                address = "0x" + address;
            workspace = workspaceId(hit.workspace) || workspaceId((hit.lastIpcObject || {}).workspace);
        }
        focus(address, workspace, (app.cls || app.appId || "").replace(/[\\"']/g, ""));
    }

    function workspaceId(workspace) {
        return workspace && workspace.id > 0 ? workspace.id : 0;
    }

    // The dispatch is delayed slightly so the switcher surface is gone first.
    function focus(address, workspace, cls) {
        pending = { addr: address, ws: workspace, cls: cls };
        focusTimer.restart();
    }

    Timer {
        id: focusTimer
        interval: 60
        onTriggered: {
            var request = root.pending;
            root.pending = null;
            if (!request)
                return;
            var wsNum = Math.floor(Number(request.ws));
            var addr = request.addr && !AppHelpers.hasControlChars(request.addr) ? String(request.addr) : "";
            var cls = request.cls && !AppHelpers.hasControlChars(request.cls) ? String(request.cls) : "";
            var hasWs = isFinite(wsNum) && wsNum > 0;
            if (!addr && !cls && !hasWs)
                return;
            if (hasWs)
                Hyprland.dispatch('hl.dsp.focus({ workspace = "' + wsNum + '" })');
            if (addr)
                Hyprland.dispatch('hl.dsp.focus({ window = "address:' + AppHelpers.luaEscape(addr) + '" })');
            else if (cls)
                Hyprland.dispatch('hl.dsp.focus({ window = "class:^(' + AppHelpers.luaEscape(AppHelpers.regexEscape(cls)) + ')$" })');
            if (addr || cls)
                Hyprland.dispatch('hl.dsp.window.bring_to_top()');
        }
    }

    IpcHandler {
        target: "switcher"
        function next(): void { root.next(1); }
        function prev(): void { root.next(-1); }
        function commit(): void { root.commit(); }
        function cancel(): void { root.cancel(); }
    }
}
