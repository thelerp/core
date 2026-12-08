// State behind Mission Control and App Exposé.
pragma Singleton
import QtQuick
import Quickshell
import Quickshell.Hyprland
import Quickshell.Io
import Quickshell.Wayland
import LerpSystem

Scope {
    id: root

    readonly property bool nativeSupported: Quickshell.env("LERP_COMPOSITOR") === "hyprlerp"
    property bool nativeOpen: false
    property bool open: false
    property string mode: "mission" // "mission" | "expose"
    property string exposeAppId: ""
    property string exposeAppName: ""
    property string exposeAppIcon: ""
    property int selectedIndex: -1
    property bool keyboardActive: false
    property var windows: []
    property var spaceWindows: ({}) // wsId -> [{ rx, ry, rw, rh, win, active, minimized }]
    property var _pendingFocus: null

    function _appInfo(cls) {
        if (cls === "org.quickshell")
            return { id: cls, name: "Lerp", icon: AppHelpers.logoPath };
        var entry = AppHelpers.lookup(cls) || {};
        return { id: cls, name: entry.name || cls, icon: entry.icon || "" };
    }

    function iconFor(entry) {
        if (!entry) return AppHelpers.iconSrc("", 48);
        if (entry.icon) return AppHelpers.iconSrc(entry.icon, 48);
        var p = Icons.src(entry.appId, 48) || Icons.src(String(entry.appId || "").toLowerCase(), 48);
        return p || AppHelpers.iconSrc("", 48);
    }

    function _activeWorkspaceId() {
        var fw = Hyprland.focusedWorkspace;
        return fw && fw.id > 0 ? fw.id : 1;
    }

    function _focusedMonitorGeom() {
        var fm = Hyprland.focusedMonitor;
        if (fm && fm.width > 0 && fm.height > 0) {
            var s = (fm.scale && fm.scale > 0) ? fm.scale : 1.0;
            return {
                x: fm.x || 0,
                y: fm.y || 0,
                w: fm.width / s,
                h: fm.height / s
            };
        }
        return { x: 0, y: 0, w: 1920, h: 1080 };
    }

    function _hyprByWayland(wl) {
        var vals = Hyprland.toplevels.values;
        for (var i = 0; i < vals.length; i++) {
            if (vals[i].wayland === wl) return vals[i];
        }
        return null;
    }

    function rebuild() {
        try { Hyprland.refreshToplevels(); } catch (e) {}
        try { Hyprland.refreshWorkspaces(); } catch (e) {}

        var activeWs = _activeWorkspaceId();
        var mon = _focusedMonitorGeom();
        var wlList = ToplevelManager.toplevels.values;
        var out = [];
        var bySpace = {};
        var wantApp = mode === "expose" ? exposeAppId.toLowerCase() : "";

        for (var i = 0; i < wlList.length; i++) {
            var wl = wlList[i];
            if (!wl) continue;
            var cls = wl.appId || "";
            if (cls === "") continue;

            var ht = _hyprByWayland(wl);
            var ipc = ht ? (ht.lastIpcObject || {}) : {};
            var wsId = (ht && ht.workspace && ht.workspace.id) ? ht.workspace.id
                     : (ipc.workspace && ipc.workspace.id ? ipc.workspace.id : activeWs);
            var minimized = Boolean(ipc.minimized === true || wsId < 0);
            var at = (ipc.at && ipc.at.length >= 2) ? ipc.at : [mon.x + 120, mon.y + 80];
            var size = (ipc.size && ipc.size.length >= 2 && ipc.size[0] > 0 && ipc.size[1] > 0)
                     ? ipc.size : [960, 640];

            var info = _appInfo(cls);

            if (!minimized && wsId > 0) {
                if (!bySpace[wsId]) bySpace[wsId] = [];
                bySpace[wsId].push({
                    win: wl,
                    active: wsId === activeWs,
                    appId: cls,
                    icon: info.icon,
                    rx: Math.max(0.0, Math.min(0.95, (at[0] - mon.x) / mon.w)),
                    ry: Math.max(0.0, Math.min(0.95, (at[1] - mon.y) / mon.h)),
                    rw: Math.max(0.08, Math.min(1.0, size[0] / mon.w)),
                    rh: Math.max(0.08, Math.min(1.0, size[1] / mon.h)),
                    focusOrder: ipc.focusHistoryID !== undefined ? ipc.focusHistoryID : i
                });
            }

            if (mode === "expose") {
                if (cls.toLowerCase() !== wantApp) continue;
            } else {
                if (minimized || wsId !== activeWs) continue;
            }

            var addr = ht && ht.address ? String(ht.address) : "";
            if (addr !== "" && addr.indexOf("0x") !== 0) addr = "0x" + addr;
            out.push({
                win: wl,
                address: addr,
                workspaceId: wsId,
                appId: cls,
                appName: info.name,
                title: wl.title || ipc.title || info.name,
                icon: info.icon,
                minimized: minimized,
                x: at[0] - mon.x,
                y: at[1] - mon.y,
                w: size[0],
                h: size[1],
                cx: (at[0] - mon.x) + size[0] * 0.5,
                cy: (at[1] - mon.y) + size[1] * 0.5
            });
        }

        // Paint lower-focus windows first in Space thumbnails so the focused window sits on top.
        for (var k in bySpace) {
            bySpace[k].sort(function(a, b) { return b.focusOrder - a.focusOrder; });
        }

        // Preserve approximate spatial order (left-to-right, top-to-bottom).
        out.sort(function(a, b) {
            if (Math.abs(a.cy - b.cy) > 140) return a.cy - b.cy;
            return a.cx - b.cx;
        });

        spaceWindows = bySpace;
        windows = out;
        if (selectedIndex >= out.length) selectedIndex = out.length - 1;
    }

    // Compute organic macOS-style non-overlapping exposé rects preserving real aspect ratios.
    function layoutWindows(list, areaW, areaH) {
        var n = list ? list.length : 0;
        if (n === 0 || areaW <= 0 || areaH <= 0) return [];

        var gapX = 28;
        var gapY = 26;
        var numRows = n <= 2 ? 1 : (n <= 6 ? 2 : 3);
        var rows = [];
        var base = Math.floor(n / numRows);
        var extra = n % numRows;
        var idx = 0;

        for (var r = 0; r < numRows; r++) {
            var count = base + (r < extra ? 1 : 0);
            var row = [];
            for (var c = 0; c < count; c++) row.push({ item: list[idx], index: idx++ });
            row.sort(function(a, b) { return a.item.cx - b.item.cx; });
            rows.push(row);
        }

        // Find uniform scale so every window keeps its true relative size and aspect ratio.
        var maxScale = n === 1 ? 0.68 : 0.76;
        var rowHeights = [];
        var totalNatH = 0;
        var maxRowNatW = 0;
        var maxCols = 1;

        for (var r2 = 0; r2 < rows.length; r2++) {
            var rw = 0;
            var rh = 0;
            for (var c2 = 0; c2 < rows[r2].length; c2++) {
                var it = rows[r2][c2].item;
                rw += it.w;
                if (it.h > rh) rh = it.h;
            }
            rowHeights.push(rh);
            totalNatH += rh;
            if (rw > maxRowNatW) {
                maxRowNatW = rw;
                maxCols = rows[r2].length;
            }
        }

        var availH = Math.max(120, areaH - gapY * (rows.length - 1));
        var scale = Math.min(maxScale, availH / Math.max(1, totalNatH));

        for (var r3 = 0; r3 < rows.length; r3++) {
            var rowNatW = 0;
            for (var c3 = 0; c3 < rows[r3].length; c3++) rowNatW += rows[r3][c3].item.w;
            var availW = Math.max(120, areaW - gapX * (rows[r3].length - 1));
            scale = Math.min(scale, availW / Math.max(1, rowNatW));
        }

        var scaledTotalH = 0;
        for (var r4 = 0; r4 < rowHeights.length; r4++) scaledTotalH += rowHeights[r4] * scale;
        scaledTotalH += gapY * (rows.length - 1);

        var curY = Math.round((areaH - scaledTotalH) * 0.5);
        var rects = new Array(n);

        for (var r5 = 0; r5 < rows.length; r5++) {
            var rowW = 0;
            var rowH = rowHeights[r5] * scale;
            for (var c5 = 0; c5 < rows[r5].length; c5++) rowW += rows[r5][c5].item.w * scale;
            rowW += gapX * (rows[r5].length - 1);

            var curX = Math.round((areaW - rowW) * 0.5);
            for (var c6 = 0; c6 < rows[r5].length; c6++) {
                var slot = rows[r5][c6];
                var w = Math.max(120, Math.round(slot.item.w * scale));
                var h = Math.max(84, Math.round(slot.item.h * scale));
                rects[slot.index] = {
                    x: curX,
                    y: Math.round(curY + (rowH - h) * 0.5),
                    w: w,
                    h: h
                };
                curX += w + gapX;
            }
            curY += Math.round(rowH) + gapY;
        }

        return rects;
    }

    function show(nextMode) {
        mode = nextMode === "expose" ? "expose" : "mission";
        if (mode === "expose") {
            var active = ToplevelManager.activeToplevel;
            var cls = active ? (active.appId || "") : "";
            if (cls === "") {
                mode = "mission";
                exposeAppId = "";
                exposeAppName = "";
                exposeAppIcon = "";
            } else {
                var info = _appInfo(cls);
                exposeAppId = cls;
                exposeAppName = info.name;
                exposeAppIcon = info.icon;
            }
        } else {
            exposeAppId = "";
            exposeAppName = "";
            exposeAppIcon = "";
        }
        selectedIndex = -1;
        keyboardActive = false;
        rebuild();
        open = true;
    }

    function close() {
        if (nativeSupported) {
            HyprlandRequest.requestAsync(Hyprland.requestSocketPath, 'eval if hl.mission_control then hl.mission_control("close") end');
            nativeOpen = false;
        }
        open = false;
        keyboardActive = false;
        selectedIndex = -1;
    }

    function triggerMissionControl() {
        if (nativeSupported) {
            HyprlandRequest.requestAsync(Hyprland.requestSocketPath, 'eval if hl.mission_control then hl.mission_control("toggle", "mission") end');
            return;
        }
        if (open) {
            close();
            return;
        }
        show("mission");
    }

    function triggerAppExpose() {
        if (nativeSupported) {
            HyprlandRequest.requestAsync(Hyprland.requestSocketPath, 'eval if hl.mission_control then hl.mission_control("toggle", "expose") end');
            return;
        }
        if (open) {
            close();
            return;
        }
        show("expose");
    }

    function stepSelection(delta) {
        if (!open || windows.length === 0) return;
        keyboardActive = true;
        if (selectedIndex < 0) selectedIndex = delta >= 0 ? 0 : windows.length - 1;
        else selectedIndex = (selectedIndex + delta + windows.length) % windows.length;
    }

    function focusSelected() {
        if (!open || selectedIndex < 0 || selectedIndex >= windows.length) {
            close();
            return;
        }
        focusEntry(windows[selectedIndex]);
    }

    function focusEntry(entry) {
        if (!entry) {
            close();
            return;
        }
        open = false;
        _pendingFocus = entry;
        focusTimer.restart();
    }

    function switchWorkspace(id) {
        if (id < 1) return;
        WorkspaceService.focus(String(id));
        refreshTimer.restart();
    }

    function addWorkspace() {
        var ids = WorkspaceService.wsIds || [1];
        var nextId = (ids.length > 0 ? ids[ids.length - 1] : 1) + 1;
        WorkspaceService.focus(String(nextId));
        refreshTimer.restart();
    }

    Timer {
        id: focusTimer
        interval: 60
        onTriggered: {
            var entry = root._pendingFocus;
            root._pendingFocus = null;
            if (!entry) return;
            var wsNum = Math.floor(Number(entry.workspaceId));
            var rawAddr = entry.address ? String(entry.address).trim() : "";
            var safeAddr = (rawAddr !== "" && !AppHelpers.hasControlChars(rawAddr))
                ? AppHelpers.luaEscape(rawAddr) : "";
            if (isFinite(wsNum) && wsNum > 0)
                Hyprland.dispatch('hl.dsp.focus({ workspace = "' + wsNum + '" })');
            if (entry.minimized && safeAddr)
                Hyprland.dispatch('hl.dsp.window.minimize({ action = "unset", window = "address:' + safeAddr + '" })');
            if (safeAddr)
                Hyprland.dispatch('hl.dsp.focus({ window = "address:' + safeAddr + '" })');
            else if (entry.win)
                try { entry.win.activate(); } catch (e) {}
            Hyprland.dispatch('hl.dsp.window.bring_to_top()');
        }
    }

    Timer {
        id: refreshTimer
        interval: 90
        onTriggered: if (root.open) root.rebuild()
    }

    Connections {
        target: Hyprland
        function onRawEvent(event) {
            var n = event.name;
            if (n === "missioncontrol") {
                var d = String(event.data || "").trim();
                root.nativeOpen = (d !== "" && d !== "0");
                if (d === "mission" || d === "expose")
                    root.mode = d;
                return;
            }
            if (!root.open) return;
            if (n === "openwindow" || n === "closewindow" || n === "movewindowv2" || n === "workspacev2")
                refreshTimer.restart();
        }
    }

    IpcHandler {
        target: "overview"
        function mission(): void { root.triggerMissionControl(); }
        function expose(): void { root.triggerAppExpose(); }
        function close(): void { root.close(); }
    }
}
