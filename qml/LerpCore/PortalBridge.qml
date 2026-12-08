pragma Singleton

import QtQuick
import Quickshell
import Quickshell.Io
import Quickshell.Hyprland

Scope {
    id: root

    readonly property string socketPath: Paths.runtime("lerp-globalshortcuts.sock")
    property bool _dirReady: Paths.xdgRuntimeDir !== ""
    property var activeBindings: []
    property var portalSocket: null
    property var requestSockets: ({})

    signal promptRequested(var payload)
    signal remotePromptRequested(var payload)
    signal screenShareRequested(var payload)
    signal appChooserRequested(var payload)
    signal promptClosed(string requestId)

    function sendJson(obj, targetSock) {
        var sock = targetSock || portalSocket;
        if (!sock || !sock.connected) return false;
        try {
            sock.write(JSON.stringify(obj) + "\n");
            sock.flush();
            return true;
        } catch (e) {
            return false;
        }
    }

    function sendEvent(appId, shortcutId, pressed) {
        sendJson({ type: "event", appId: appId, shortcutId: shortcutId, pressed: pressed, timestamp: Date.now() });
    }

    function sendShortcutsResult(requestId, accepted, triggers) {
        sendJson({ type: "prompt_result", requestId: requestId, accepted: accepted, triggers: triggers || ({}) });
    }

    function sendRemoteResult(requestId, accepted, remember) {
        sendJson({ type: "remote_result", requestId: requestId, accepted: accepted, remember: !!remember });
    }

    function sendScreenShareResult(requestId, accepted, selection, remember) {
        var reqId = String(requestId || "");
        var sock = requestSockets[reqId] || portalSocket;
        if (requestSockets[reqId]) {
            var copy = Object.assign({}, requestSockets);
            delete copy[reqId];
            requestSockets = copy;
        }
        return sendJson({
            type: "screencast_result",
            requestId: reqId,
            accepted: !!accepted,
            selection: String(selection || ""),
            remember: !!remember
        }, sock);
    }

    function sendAppChooserResult(requestId, accepted, appId, remember) {
        var reqId = String(requestId || "");
        var sock = requestSockets[reqId] || portalSocket;
        if (requestSockets[reqId]) {
            var copy = Object.assign({}, requestSockets);
            delete copy[reqId];
            requestSockets = copy;
        }
        return sendJson({
            type: "appchooser_result",
            requestId: reqId,
            accepted: !!accepted,
            appId: String(appId || ""),
            remember: !!remember
        }, sock);
    }

    function handleMessage(line, sourceSock) {
        var text = String(line || "").trim();
        if (text === "") return;
        var msg = null;
        try { msg = JSON.parse(text); } catch (e) { return; }
        if (!msg || typeof msg !== "object") return;

        var reqId = msg.requestId ? String(msg.requestId) : "";
        if (reqId !== "" && sourceSock && sourceSock !== portalSocket) {
            var next = Object.assign({}, requestSockets);
            next[reqId] = sourceSock;
            requestSockets = next;
        }

        if (msg.type === "sync" && Array.isArray(msg.bindings)) {
            if (sourceSock) portalSocket = sourceSock;
            activeBindings = msg.bindings;
        } else if (msg.type === "prompt") {
            promptRequested(msg);
        } else if (msg.type === "remote_prompt") {
            remotePromptRequested(msg);
        } else if (msg.type === "screencast_prompt") {
            screenShareRequested(msg);
        } else if (msg.type === "appchooser_prompt") {
            appChooserRequested(msg);
        } else if (msg.type === "close_prompt") {
            promptClosed(reqId);
        }
    }

    Process {
        id: fallbackDirProc
        running: Paths.xdgRuntimeDir === ""
        command: ["sh", "-c", 'mkdir -p "$1" && chmod 700 "$1"', "sh", Paths.runtimeHome]
        onExited: (code, status) => {
            if (code === 0) root._dirReady = true;
        }
    }

    SocketServer {
        id: portalServer
        active: root._dirReady
        path: root.socketPath
        handler: Socket {
            id: sock
            onConnectedChanged: {
                if (connected) {
                    if (!root.portalSocket || !root.portalSocket.connected)
                        root.portalSocket = sock;
                    sock.write(JSON.stringify({ type: "hello" }) + "\n");
                    sock.flush();
                } else {
                    if (root.portalSocket === sock)
                        root.portalSocket = null;
                    var cleaned = {};
                    var keys = Object.keys(root.requestSockets);
                    for (var i = 0; i < keys.length; i++) {
                        if (root.requestSockets[keys[i]] !== sock)
                            cleaned[keys[i]] = root.requestSockets[keys[i]];
                    }
                    root.requestSockets = cleaned;
                }
            }
            parser: SplitParser {
                onRead: line => root.handleMessage(line, sock)
            }
        }
    }

    Instantiator {
        model: root.activeBindings
        delegate: GlobalShortcut {
            required property var modelData
            appid: "lerp-gs"
            name: modelData.key
            description: modelData.description
            onPressed: root.sendEvent(modelData.appId, modelData.shortcutId, true)
            onReleased: root.sendEvent(modelData.appId, modelData.shortcutId, false)
        }
    }
}
