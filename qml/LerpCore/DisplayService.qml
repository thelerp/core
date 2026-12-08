pragma Singleton

import QtQml
import QtQuick
import Quickshell
import Quickshell.Hyprland
import Quickshell.Io
import LerpFiles
import LerpSystem

Scope {
    id: service

    property var displays: ({ primary: "", modes: {}, geometry: {} })
    property var monList: []
    property string pendingOut: ""
    property string pendingPrev: ""
    property string pendingMode: ""
    property string pendingPos: ""
    property real pendingScale: 1
    property string pendingPrevPos: ""
    property real pendingPrevScale: 1
    property int revertLeft: 0
    property bool stateCorrupt: false
    property string monitorPrimary: ""
    property int _refreshReqId: 0
    property int _initRefreshAttempts: 0
    property var _emitReqs: ({})

    readonly property string statePath: Paths.state("lerp/displays.json")

    FileView {
        id: stateFile
        path: service.statePath
        printErrors: false
        watchChanges: false
        onLoaded: service.readState(stateFile.text())
        onLoadFailed: service.refresh()
    }

    Timer {
        id: refreshSoon
        interval: 700
        onTriggered: service.refresh()
    }

    Timer {
        id: eventReapply
        interval: 200
        onTriggered: {
            if (service.pendingOut === "")
                service.applySavedModes();
            else
                service.refresh();
        }
    }

    Timer {
        id: countdown
        interval: 1000
        repeat: true
        onTriggered: service.tick()
    }

    Connections {
        target: Hyprland
        ignoreUnknownSignals: true
        function onRawEvent(event) {
            var name = event && event.name ? String(event.name) : "";
            if (name === "configreloaded" || name === "monitoradded" || name === "monitoraddedv2")
                eventReapply.restart();
            else if (name === "monitorremoved" || name === "monitorremovedv2")
                refreshSoon.restart();
        }
    }

    Connections {
        target: HyprlandRequest
        function onFinished(requestId, reply, ok) {
            if (requestId === service._refreshReqId) {
                service._refreshReqId = 0;
                if (!ok) {
                    if (service.monList.length === 0 && service._initRefreshAttempts < 6) {
                        service._initRefreshAttempts++;
                        refreshSoon.restart();
                    }
                    return;
                }
                service._initRefreshAttempts = 0;
                try {
                    var parsed = JSON.parse(reply);
                    if (Array.isArray(parsed))
                        service.monList = parsed;
                } catch (failure) {
                    // Keep the previous snapshot.
                }
                return;
            }
            var out = service._emitReqs[requestId];
            if (out !== undefined) {
                delete service._emitReqs[requestId];
                if (!ok || (reply && reply !== "ok"))
                    console.warn("DisplayService: monitor eval failed for " + out + ": " + reply);
                refreshSoon.restart();
            }
        }
    }

    function plainObject(value) {
        return value !== null && typeof value === "object" && !Array.isArray(value);
    }

    function readState(text) {
        var parsed;
        try {
            parsed = JSON.parse(text);
        } catch (failure) {
            stateCorrupt = true;
            console.warn("DisplayService: displays.json is unreadable");
            applySavedModes();
            return;
        }
        if (!plainObject(parsed)) {
            stateCorrupt = true;
            console.warn("DisplayService: displays.json is not an object");
            applySavedModes();
            return;
        }
        displays = parsed;
        stateCorrupt = false;
        applySavedModes();
    }

    function save() {
        if (stateCorrupt) {
            console.warn("DisplayService: refusing to replace a corrupt state file");
            return;
        }
        if (!AtomicFile.write(service.statePath, JSON.stringify(displays, null, 2)))
            console.warn("DisplayService: failed to write displays.json");
    }

    function refresh() {
        if (service._refreshReqId > 0)
            HyprlandRequest.cancel(service._refreshReqId);
        service._refreshReqId = HyprlandRequest.requestAsync(Hyprland.requestSocketPath, "j/monitors");
    }

    function modeOf(monitor) {
        return monitor.width + "x" + monitor.height + "@" + Number(monitor.refreshRate).toFixed(2);
    }

    function modeKey(mode) {
        if (typeof mode !== "string")
            return "";
        var shape = /^(\d+)x(\d+)@(\d+(?:\.\d+)?)$/.exec(mode.trim().replace(/hz$/i, ""));
        if (shape === null)
            return "";
        return shape[1] + "x" + shape[2] + "@" + Number(shape[3]).toFixed(2);
    }

    function modeValid(monitor, mode) {
        var text = typeof mode === "string" ? mode.trim().toLowerCase() : "";
        if (text === "preferred" || text === "highres" || text === "highrr"
                || text === "auto" || text === "current")
            return true;
        var key = modeKey(mode);
        if (key === "")
            return false;
        if (!monitor)
            return true;
        if (key === modeKey(modeOf(monitor)))
            return true;
        var available = monitor.availableModes;
        if (!available || available.length === 0)
            return true;
        for (var index = 0; index < available.length; index++) {
            if (modeKey(available[index]) === key)
                return true;
        }
        return false;
    }

    function posValid(pos) {
        return typeof pos === "string" && /^(auto|-?\d+x-?\d+)$/.test(pos.trim());
    }

    function scaleValid(scale) {
        return typeof scale === "number" && isFinite(scale) && scale > 0;
    }

    function luaString(value) {
        return String(value || "").split("\\").join("\\\\").split('"').join('\\"');
    }

    function emitMonitor(out, mode, pos, scale) {
        var reqId = HyprlandRequest.requestAsync(Hyprland.requestSocketPath,
            'eval hl.monitor({ output = "' + luaString(out)
            + '", mode = "' + luaString(mode)
            + '", position = "' + luaString(pos)
            + '", scale = ' + Number(scale) + ' })');
        service._emitReqs[reqId] = out;
    }

    function primaryScreen() {
        var screens = Quickshell.screens;
        if (!screens || screens.length === 0)
            return null;
        if (monitorPrimary) {
            for (var i = 0; i < screens.length; i++) {
                if (screens[i].name === monitorPrimary)
                    return screens[i];
            }
        }
        return screens[0];
    }

    function monitorFor(name) {
        var total = monList ? monList.length : 0;
        for (var index = 0; index < total; index++) {
            if (monList[index] && monList[index].name === name)
                return monList[index];
        }
        return null;
    }

    function reachableMonitor(out) {
        var monitor = monitorFor(out);
        if (!monitor && (!monList || monList.length === 0)) {
            refresh();
            monitor = monitorFor(out);
        }
        if (!monitor)
            console.warn("DisplayService: cannot reach output " + out);
        return monitor;
    }

    function geometryOf(monitor) {
        return { pos: monitor.x + "x" + monitor.y, scale: monitor.scale };
    }

    function applyMode(out, mode) {
        var monitor = monitorFor(out);
        if (!monitor) {
            console.warn("DisplayService: no monitor named " + out);
            return;
        }
        if (!modeValid(monitor, mode)) {
            console.warn("DisplayService: mode is not available for " + out);
            return;
        }
        var geometry = geometryOf(monitor);
        emitMonitor(out, mode, geometry.pos, geometry.scale);
    }

    function tryGeometry(out, mode, pos, scale) {
        var monitor = reachableMonitor(out);
        if (!monitor)
            return;
        if (!modeValid(monitor, mode)) {
            console.warn("DisplayService: rejected mode " + mode);
            return;
        }
        if (!posValid(pos)) {
            console.warn("DisplayService: rejected position " + pos);
            return;
        }
        if (!scaleValid(scale)) {
            console.warn("DisplayService: rejected scale " + scale);
            return;
        }

        if (pendingOut !== "" && pendingOut !== out)
            revertMode();

        if (pendingOut !== out) {
            var previous = geometryOf(monitor);
            pendingPrev = modeOf(monitor);
            pendingPrevPos = previous.pos;
            pendingPrevScale = previous.scale;
        }

        pendingOut = out;
        pendingMode = mode;
        pendingPos = pos;
        pendingScale = scale;
        emitMonitor(out, mode, pos, scale);
        revertLeft = 15;
        countdown.restart();
    }

    function tryMode(out, mode) {
        var monitor = reachableMonitor(out);
        if (!monitor)
            return;
        if (!modeValid(monitor, mode)) {
            console.warn("DisplayService: rejected mode " + mode);
            return;
        }
        var geometry = geometryOf(monitor);
        tryGeometry(out, mode, geometry.pos, geometry.scale);
    }

    function tryPosition(out, pos) {
        var monitor = reachableMonitor(out);
        if (!monitor)
            return;
        if (!posValid(pos)) {
            console.warn("DisplayService: rejected position " + pos);
            return;
        }
        tryGeometry(out, modeOf(monitor), pos, geometryOf(monitor).scale);
    }

    function tryScale(out, scale) {
        var monitor = reachableMonitor(out);
        if (!monitor)
            return;
        if (!scaleValid(scale)) {
            console.warn("DisplayService: rejected scale " + scale);
            return;
        }
        tryGeometry(out, modeOf(monitor), geometryOf(monitor).pos, scale);
    }

    function setScale(out, scale) {
        var monitor = reachableMonitor(out);
        if (!monitor)
            return;
        if (!scaleValid(scale)) {
            console.warn("DisplayService: rejected scale " + scale);
            return;
        }
        if (pendingOut === out) {
            tryGeometry(out, pendingMode, pendingPos, scale);
            return;
        }
        var mode = modeOf(monitor);
        var pos = geometryOf(monitor).pos;
        emitMonitor(out, mode, pos, scale);
        var merged = completeState();
        var modes = Object.assign({}, merged.modes);
        var geometry = Object.assign({}, merged.geometry);
        modes[out] = mode;
        geometry[out] = { pos: pos, scale: scale };
        merged.modes = modes;
        merged.geometry = geometry;
        displays = merged;
        save();
    }

    function completeState() {
        var source = plainObject(displays) ? displays : {};
        return Object.assign({ primary: "", modes: {}, geometry: {} }, source, {
            primary: typeof source.primary === "string" ? source.primary : "",
            modes: plainObject(source.modes) ? source.modes : {},
            geometry: plainObject(source.geometry) ? source.geometry : {}
        });
    }

    function keepMode() {
        countdown.stop();
        var merged = completeState();
        if (pendingOut !== "") {
            var modes = Object.assign({}, merged.modes);
            var geometry = Object.assign({}, merged.geometry);
            modes[pendingOut] = pendingMode;
            geometry[pendingOut] = { pos: pendingPos, scale: pendingScale };
            merged.modes = modes;
            merged.geometry = geometry;
        }
        displays = merged;
        save();
        pendingOut = "";
        pendingMode = "";
    }

    function revertMode() {
        countdown.stop();
        if (pendingOut !== "" && pendingPrev !== "") {
            emitMonitor(pendingOut, pendingPrev,
                pendingPrevPos !== "" ? pendingPrevPos : "auto",
                pendingPrevScale ? pendingPrevScale : 1);
        }
        pendingOut = "";
        pendingMode = "";
    }

    function tick() {
        revertLeft -= 1;
        if (revertLeft <= 0)
            revertMode();
    }

    function applySavedModes() {
        var modes = displays.modes;
        var geometries = displays.geometry || {};
        for (var output in modes) {
            var stored = modes[output];
            var mode = typeof stored === "string" ? stored.trim() : "";
            var word = mode.toLowerCase();
            var keyword = word === "preferred" || word === "highres"
                || word === "highrr" || word === "auto";
            if (!keyword && modeKey(mode) === "") {
                console.warn("DisplayService: skipping saved mode for " + output);
                continue;
            }
            var geometry = geometries[output] || {};
            var position = posValid(geometry.pos) ? geometry.pos : "auto";
            var factor = Number(geometry.scale);
            emitMonitor(output, mode, position, scaleValid(factor) ? factor : 1);
        }
        if (typeof displays.primary === "string" && displays.primary !== "")
            monitorPrimary = displays.primary;
        refresh();
    }

    function setPrimary(name) {
        var merged = completeState();
        merged.primary = name;
        displays = merged;
        save();
        monitorPrimary = name;
        Settings.patch("dock", { monitor: name });
    }
}
