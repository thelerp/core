pragma Singleton

import QtQuick
import Quickshell
import Quickshell.Services.Pipewire
import LerpSystem

QtObject {
    id: root

    property var quietOsd: null
    property int audioTick: 0
    property var appAudioKeys: []

    signal osdRequested(string kind, real value)

    readonly property var sink: Pipewire.defaultAudioSink
    readonly property var micSource: Pipewire.defaultAudioSource

    readonly property real volume: root.sink && root.sink.audio ? root.sink.audio.volume : 0
    readonly property bool muted: root.sink && root.sink.audio ? root.sink.audio.muted === true : false
    readonly property real micVolume: root.micSource && root.micSource.audio ? root.micSource.audio.volume : 0
    readonly property bool micMuted: !root.micSource || !root.micSource.audio ? true : root.micSource.audio.muted === true

    readonly property real volLevel: {
        if (root.muted || root.volume <= 0.001)
            return 0;
        if (root.volume < 0.34)
            return 1;
        if (root.volume < 0.67)
            return 2;
        return 3;
    }

    readonly property var audioOutputs: audioDevices(true)
    readonly property var audioInputs: audioDevices(false)
    // audioTick is read so that the poll in Bar can force a rebuild.
    readonly property var appAudioStreams: {
        root.audioTick;
        return audioApps();
    }

    property PwObjectTracker sinkTracker: PwObjectTracker {
        objects: root.sink ? [root.sink] : []
    }
    property PwObjectTracker sourceTracker: PwObjectTracker {
        objects: root.micSource ? [root.micSource] : []
    }
    property PwObjectTracker nodeTracker: PwObjectTracker {
        objects: root.audioNodes()
    }

    onAppAudioStreamsChanged: syncAppKeys()
    Component.onCompleted: syncAppKeys()

    function osdQuiet(kind, ms) {
        if (typeof root.quietOsd === "function")
            root.quietOsd(kind, ms);
    }

    function clamp01(value) {
        var number = Number(value);
        if (!isFinite(number))
            number = 0;
        return Math.max(0, Math.min(1, number));
    }

    function setVolume(v) {
        osdQuiet("volume", 600);
        if (!root.sink || !root.sink.audio)
            return;
        root.sink.audio.muted = false;
        root.sink.audio.volume = clamp01(v);
    }

    function toggleMute() {
        osdQuiet("volume", 600);
        if (!root.sink || !root.sink.audio)
            return;
        root.sink.audio.muted = !root.sink.audio.muted;
    }

    function setMicVolume(v) {
        if (!root.micSource || !root.micSource.audio)
            return;
        root.micSource.audio.muted = false;
        root.micSource.audio.volume = clamp01(v);
    }

    function toggleMicMute() {
        if (!root.micSource || !root.micSource.audio)
            return;
        root.micSource.audio.muted = !root.micSource.audio.muted;
    }

    function hwVolume(d) {
        if (!root.sink || !root.sink.audio)
            return;
        var step = Number(d);
        if (!isFinite(step))
            step = 0;
        var current = Number(root.sink.audio.volume);
        if (!isFinite(current))
            current = 0;
        var next = Math.round((current + step) * 100) / 100;
        next = Math.max(0, Math.min(1, next));
        root.sink.audio.volume = next;
        if (step > 0)
            root.sink.audio.muted = false;
        root.osdRequested("volume", root.sink.audio.muted === true ? 0 : next);
    }

    function hwMute() {
        if (!root.sink || !root.sink.audio)
            return;
        root.sink.audio.muted = !root.sink.audio.muted;
        root.osdRequested("volume", root.sink.audio.muted === true ? 0 : root.sink.audio.volume);
    }

    function hwMicMute() {
        if (!root.micSource || !root.micSource.audio)
            return;
        root.micSource.audio.muted = !root.micSource.audio.muted;
        root.osdRequested("mic", root.micSource.audio.muted === true ? 0 : 1);
    }

    function nodeList() {
        return Pipewire.nodes && Pipewire.nodes.values ? Pipewire.nodes.values : [];
    }

    function audioNodes() {
        var nodes = nodeList();
        var result = [];
        for (var i = 0; i < nodes.length; i++) {
            if (nodes[i] && nodes[i].audio)
                result.push(nodes[i]);
        }
        return result;
    }

    function isSinkNode(node) {
        if (node.type == null)
            return node.isSink === true;
        return (node.type & PwNodeType.Sink) !== 0;
    }

    function isOutputStream(node) {
        if (node.type == null)
            return node.isSink !== true;
        return (node.type & PwNodeType.AudioOutStream) !== 0;
    }

    function audioDevices(wantOutput) {
        var nodes = nodeList();
        var result = [];
        for (var i = 0; i < nodes.length; i++) {
            var node = nodes[i];
            if (!node || !node.audio || node.isStream)
                continue;
            if (node.type != null) {
                var hasSink = (node.type & PwNodeType.Sink) !== 0;
                var hasSource = (node.type & PwNodeType.Source) !== 0;
                if (hasSink === hasSource)
                    continue;
            }
            if (isSinkNode(node) !== !!wantOutput)
                continue;
            result.push(node);
        }
        result.sort(function (a, b) {
            return String(a.description || a.name || "").localeCompare(String(b.description || b.name || ""));
        });
        return result;
    }

    function audioKind(node, isOut) {
        if (!isOut)
            return "mic";
        var properties = node && node.properties ? node.properties : {};
        var form = String(properties["device.form-factor"] || "").toLowerCase();
        var text = node ? String(node.description || "") + " " + String(node.name || "") : "";
        text = text.toLowerCase();
        if (form === "headphone" || form === "headset"
                || /headphone|headset|airpods|buds|bluez/.test(text))
            return "headphones";
        if (form === "hdmi" || form === "tv" || form === "monitor"
                || /hdmi|displayport|display port/.test(text))
            return "monitor";
        return "speaker";
    }

    function audioSplit(value) {
        var text = String(value || "");
        var match = text.match(/\s+(analog|digital|pro|stereo|mono|speaker|headphones|headset|microphone|line|hdmi|displayport|s\/pdif|surround)\b/i);
        if (!match)
            return [text, ""];
        var suffixStart = match.index + match[0].length - match[1].length;
        var prefix = text.substring(0, match.index).trim();
        if (prefix.length <= 2)
            return [text, ""];
        return [prefix, text.substring(suffixStart).trim()];
    }

    function firstNonEmpty(values) {
        for (var i = 0; i < values.length; i++) {
            if (values[i] != null && String(values[i]) !== "")
                return String(values[i]);
        }
        return "";
    }

    function audioApps() {
        var nodes = nodeList();
        var groups = [];
        var indexByKey = Object.create(null);

        for (var i = 0; i < nodes.length; i++) {
            var node = nodes[i];
            if (!node || !node.audio || !node.isStream)
                continue;
            if (!isOutputStream(node))
                continue;

            var properties = node.properties || {};
            var name = firstNonEmpty([
                properties["application.name"],
                properties["node.description"],
                node.description,
                properties["application.process.binary"],
                properties["node.name"],
                node.name,
                "App"
            ]);
            if (name.toLowerCase() === "peak detect")
                continue;

            var key = firstNonEmpty([
                properties["application.id"],
                properties["application.process.binary"],
                name
            ]).toLowerCase();
            var group = indexByKey[key];
            if (!group) {
                group = { key: key, name: name, nodes: [], volume: 0, muted: true };
                indexByKey[key] = group;
                groups.push(group);
            }
            group.nodes.push(node);
        }

        for (var g = 0; g < groups.length; g++) {
            var members = groups[g].nodes;
            var total = 0;
            var allMuted = true;
            for (var m = 0; m < members.length; m++) {
                total += clamp01(members[m].audio.volume);
                if (members[m].audio.muted !== true)
                    allMuted = false;
            }
            groups[g].volume = members.length ? total / members.length : 0;
            groups[g].muted = allMuted;
        }

        groups.sort(function (a, b) {
            return a.name.localeCompare(b.name);
        });
        return groups;
    }

    function syncAppKeys() {
        var groups = root.appAudioStreams || [];
        var keys = [];
        for (var i = 0; i < groups.length; i++)
            keys.push(groups[i].key);
        if (JSON.stringify(keys) !== JSON.stringify(root.appAudioKeys))
            root.appAudioKeys = keys;
    }

    function appByKey(key) {
        var groups = root.appAudioStreams || [];
        for (var i = 0; i < groups.length; i++) {
            if (groups[i].key === key)
                return groups[i];
        }
        return null;
    }

    function setAppVolume(app, v) {
        if (!app || !app.nodes)
            return;
        osdQuiet("volume", 600);
        var volume = clamp01(v);
        for (var i = 0; i < app.nodes.length; i++) {
            var node = app.nodes[i];
            if (!node || !node.audio)
                continue;
            node.audio.muted = false;
            node.audio.volume = volume;
        }
    }

    function findPwNode(target) {
        if (!target)
            return null;
        var nodes = nodeList();
        for (var i = 0; i < nodes.length; i++) {
            var candidate = nodes[i];
            if (!candidate)
                continue;
            if (candidate === target)
                return candidate;
            if (target.id != null && candidate.id === target.id)
                return candidate;
            if (target.name && candidate.name === target.name)
                return candidate;
        }
        return null;
    }

    function chooseAudio(node) {
        if (!node)
            return;
        osdQuiet("volume", 1500);
        var pwNode = findPwNode(node);
        if (pwNode) {
            if (isSinkNode(pwNode))
                Pipewire.preferredDefaultAudioSink = pwNode;
            else
                Pipewire.preferredDefaultAudioSource = pwNode;
            return;
        }
        var isSource = !isSinkNode(node);
        var target = node.name ? String(node.name) : (node.id != null ? String(node.id) : "");
        if (target !== "" && typeof SystemInfo !== "undefined" && typeof SystemInfo.setDefaultAudioNode === "function") {
            if (SystemInfo.setDefaultAudioNode(target, isSource))
                return;
        }
        if (node.id != null) {
            var idNum = Math.floor(Number(node.id));
            if (isFinite(idNum) && idNum > 0)
                Quickshell.execDetached(["wpctl", "set-default", String(idNum)]);
        }
    }
}
