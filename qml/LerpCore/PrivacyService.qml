pragma Singleton

import QtQuick
import Quickshell
import Quickshell.Io
import Quickshell.Hyprland
import Quickshell.Services.Pipewire
import "lib/I18n.js" as I18n
import "lib/Recording.js" as Recording

// Privacy dots come from the PipeWire link graph. The recorder is a short
// shell pipeline started after a delay and stopped through its PID file.
Scope {
    id: root

    property bool recording: false
    property int recSecs: 0
    property bool recRun: false
    property real recGuardUntil: 0
    property bool recAllOutputs: false
    property int recOutputCount: 0
    property string recordFile: ""

    // A process exit only clears the run it was started for.
    property int runSerial: 0
    property int launchedSerial: 0

    readonly property string runtimeSpec: ""
    readonly property string micColor: "#FF9F0A"
    readonly property string camColor: "#30D158"
    readonly property string shareColor: "#BF5AF2"

    readonly property var privacy: computePrivacy()
    readonly property var privacyDots: buildDots()
    readonly property bool privacyAny: privacyDots.length > 0
    readonly property var privacyRows: buildRows()

    readonly property string recorderScript: Paths.asset("lerp-recorder.sh")

    function str(value) {
        return value === undefined || value === null ? "" : String(value);
    }

    function appName(node) {
        var props = node.properties || {};
        var names = [props["application.name"], props["node.description"],
                     node.description, props["node.name"], node.name];
        var name = "";
        for (var i = 0; i < names.length && name === ""; i++)
            name = str(names[i]);
        name = name.replace(/ (input|output)$/i, "");
        return name === "" ? "An app" : name;
    }

    // "mic", "cam", "share", or "" when the link is not a capture.
    function captureKind(source, target) {
        var targetProps = target.properties || {};
        if (target.type & PwNodeType.AudioInStream) {
            // Sink monitors are playback; peak meters and mixers are not capture.
            if ((source.type & PwNodeType.Sink)
                    || str(targetProps["media.name"]).toLowerCase() === "peak detect"
                    || str(targetProps["application.id"]).indexOf("pavucontrol") >= 0)
                return "";
            return "mic";
        }
        if (!((target.type & PwNodeType.Video) && (source.type & PwNodeType.Video)))
            return "";
        var sourceProps = source.properties || {};
        var nodeName = str(sourceProps["node.name"] !== undefined
                           ? sourceProps["node.name"] : source["node.name"]);
        var camera = sourceProps["device.api"] !== undefined
            || sourceProps["media.role"] === "Camera"
            || nodeName.indexOf("v4l2") === 0
            || nodeName.indexOf("libcamera") === 0;
        return camera ? "cam" : "share";
    }

    function computePrivacy() {
        var result = { mic: [], cam: [], share: [] };
        var groups = Pipewire.linkGroups.values;
        for (var i = 0; i < groups.length; i++) {
            var group = groups[i];
            if (!group || group.state !== PwLinkState.Active || !group.source || !group.target
                    || group.source.type === undefined)
                continue;
            var kind = captureKind(group.source, group.target);
            if (kind === "")
                continue;
            var who = appName(group.target);
            if (result[kind].indexOf(who) < 0)
                result[kind].push(who);
        }
        return result;
    }

    function buildDots() {
        var dots = [];
        if (privacy.mic.length > 0)
            dots.push(micColor);
        if (privacy.cam.length > 0)
            dots.push(camColor);
        if (privacy.share.length > 0 || recording)
            dots.push(shareColor);
        return dots;
    }

    function buildRows() {
        var rows = [];
        if (privacy.mic.length > 0)
            rows.push({ k: "mic", glyph: "mic", c: micColor,
                        title: I18n.tr("Microphone"), sub: privacy.mic.join(", ") });
        if (privacy.cam.length > 0)
            rows.push({ k: "cam", glyph: "camera", c: camColor,
                        title: "Camera", sub: privacy.cam.join(", ") });
        if (privacy.share.length > 0)
            rows.push({ k: "share", glyph: "monitor", c: shareColor,
                        title: I18n.tr("Screen Sharing"), sub: privacy.share.join(", ") });
        if (recording)
            rows.push({ k: "rec", glyph: "monitor", c: shareColor,
                        title: I18n.tr("Screen Recording"), sub: I18n.tr("Recording ") + recTime() });
        return rows;
    }

    function recTime() {
        var minutes = Math.floor(recSecs / 60);
        var seconds = recSecs % 60;
        return minutes + ":" + (seconds < 10 ? "0" : "") + seconds;
    }

    function recordAllOutputsSetting() {
        return !!Settings.system && Settings.system.recordAllOutputs === true;
    }

    function recordAudioSetting() {
        return !!Settings.system && Settings.system.recordAudio === true;
    }

    function recordDirectory() {
        return Recording.expandDir(Settings.system ? Settings.system.recordDir : "",
                                   Quickshell.env("XDG_VIDEOS_DIR"),
                                   Quickshell.env("HOME"));
    }

    function recordOutputs() {
        var focused = Hyprland.focusedMonitor ? Hyprland.focusedMonitor.name : "";
        return Recording.outputNames(Hyprland.monitors.values, focused,
                                     recordAllOutputsSetting());
    }

    function toggleRecording() {
        // Ignore presses within 1.5 s so a double click cannot start and stop in one go.
        var now = Date.now();
        if (now < recGuardUntil)
            return;
        recGuardUntil = now + 1500;

        if (recording) {
            launchDelay.stop();
            recording = false;
            if (recRun) {
                Quickshell.execDetached(["/bin/sh", root.recorderScript, "stop", runtimeSpec]);
                forceStop.restart();
            }
            return;
        }
        if (recRun || recorder.running)
            return;

        var dir = recordDirectory();
        var outputs = recordOutputs();
        var problem = "";
        if (!Recording.isUsableDir(dir))
            problem = "Choose an absolute recording folder, or leave it empty for Videos.";
        else if (outputs.length === 0)
            problem = "No display is available to record.";
        if (problem !== "") {
            NotificationService.post("Screen Recording Failed", problem);
            return;
        }

        var multi = recordAllOutputsSetting() && outputs.length >= 2;
        runSerial++;
        launchedSerial = 0;
        recAllOutputs = multi;
        recOutputCount = outputs.length;
        recordFile = Recording.target(dir, Qt.formatDateTime(new Date(), "yyyyMMdd-HHmmss"), multi);
        recSecs = 0;
        recording = true;
        launchDelay.restart();
    }

    PwObjectTracker {
        objects: Pipewire.linkGroups.values
    }

    Process {
        id: orphanScan
        command: ["/bin/sh", root.recorderScript, "orphans"]
    }

    Process {
        id: recorder
        running: root.recRun
        onExited: (code, status) => {
            if (root.launchedSerial !== root.runSerial)
                return;
            root.recRun = false;
            launchDelay.stop();
            forceStop.stop();
            root.recording = false;
            root.launchedSerial = 0;
            Quickshell.execDetached(["/bin/sh", root.recorderScript, "cleanup",
                                     root.runtimeSpec,
                                     root.recAllOutputs ? "1" : "0", root.recordFile,
                                     String(code), String(root.recOutputCount)]);
        }
    }

    Timer {
        id: launchDelay
        interval: 900
        onTriggered: {
            root.launchedSerial = root.runSerial;
            recorder.command = ["/bin/sh", root.recorderScript, "record",
                                root.runtimeSpec, root.recordFile,
                                root.recordOutputs().join("\n"),
                                root.recordAudioSetting() ? "1" : "0",
                                root.recAllOutputs ? "1" : "0"];
            root.recRun = true;
        }
    }

    // The recorder gets 10 s to exit after SIGINT before the run is forgotten.
    Timer {
        id: forceStop
        interval: 10000
        onTriggered: root.recRun = false
    }

    Timer {
        id: secondCounter
        interval: 1000
        repeat: true
        running: root.recRun
        onTriggered: root.recSecs++
    }

    Component.onCompleted: orphanScan.running = true
}
