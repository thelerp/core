import QtQuick
import Quickshell
import Quickshell.Hyprland
import Quickshell.Wayland
import Quickshell.Io
import LerpSystem

QtObject {
    id: root

    readonly property int lockMinutes: root.minutes(Settings.power ? Settings.power.idleLockMinutes : 10, 10)
    readonly property int blankMinutes: root.minutes(Settings.power ? Settings.power.idleBlankMinutes : 20, 20)
    readonly property int suspendMinutes: root.minutes(Settings.power ? Settings.power.idleSuspendMinutes : 0, 0)

    // Keep Awake holds a logind inhibitor, not a Wayland idle inhibitor.
    readonly property bool keepAwake: Settings.power ? Settings.power.keepAwake === true : false
    readonly property bool lockEnabled: !root.keepAwake && root.lockMinutes > 0
    readonly property bool blankEnabled: !root.keepAwake && root.blankMinutes > 0
    readonly property bool suspendEnabled: !root.keepAwake && root.suspendMinutes > 0

    property var lockCommand: []
    readonly property var fallbackLockCommand: [Paths.config("quickshell/LerpLock/lock-via-ipc.sh")]
    property var suspendCommand: []

    // Only unblank displays that this service blanked.
    property bool displayBlanked: false
    property var _dpmsReqs: ({})

    function minutes(value, fallback) {
        // Reject null, "", NaN, and negatives so invalid values do not turn into 0 (off).
        if (typeof value === "string" && /^[0-9]+$/.test(value)) value = Number(value);
        if (typeof value !== "number" || !isFinite(value) || value < 0) return fallback;
        return Math.min(1440, Math.floor(value));
    }
    function seconds(value) { return Math.max(1, Math.round(value * 60)); }

    function runLockCommand(cmd) {
        if (!cmd || cmd.length === 0) return;
        lockProc.command = cmd;
        if (!lockProc.running) lockProc.running = true;
    }

    function lockNow() {
        if (root.lockCommand && root.lockCommand.length > 0) {
            root.runLockCommand(root.lockCommand);
            return;
        }
        if (Hyprland.requestSocketPath) {
            Hyprland.dispatch("hl.dsp.lock_session()");
            return;
        }
        root.runLockCommand(root.fallbackLockCommand);
    }
    property Process lockProc: Process {
        id: lockProc
        command: root.fallbackLockCommand
        onExited: (code, status) => {
            if (code !== 0) console.warn("[Idle] lock helper failed (exit " + code + ")");
        }
    }
    property Connections dpmsReplies: Connections {
        target: HyprlandRequest
        function onFinished(requestId, reply, ok) {
            var action = root._dpmsReqs[requestId];
            if (action === undefined) return;
            delete root._dpmsReqs[requestId];
            if (!ok || reply !== "ok") {
                if (action === "off") root.displayBlanked = false;
                console.warn("[Idle] DPMS " + action + " failed: " + reply);
            }
        }
    }
    function requestDpms(action) {
        var reqId = HyprlandRequest.requestAsync(Hyprland.requestSocketPath,
            action === "off" ? 'dispatch hl.dsp.dpms({ action = "off" })'
                             : 'dispatch hl.dsp.dpms({ action = "on" })');
        root._dpmsReqs[reqId] = action;
    }
    function blankDisplay() {
        if (root.displayBlanked) return;
        root.displayBlanked = true;
        root.requestDpms("off");
    }
    function unblankDisplay() {
        if (!root.displayBlanked) return;
        root.displayBlanked = false;
        root.requestDpms("on");
    }
    property Process suspendProc: Process {
        id: suspendProc
        onExited: (code, status) => {
            if (code !== 0) console.warn("[Idle] suspend aborted: lock failed (exit " + code + ")");
        }
    }
    function suspendNow() {
        if (root.suspendCommand && root.suspendCommand.length > 0) {
            Quickshell.execDetached(root.suspendCommand);
            return;
        }
        if (suspendProc.running) return;
        if (root.lockCommand && root.lockCommand.length > 0) {
            suspendProc.command = ["sh", "-c", '"$@" --wait && systemctl suspend', "sh"].concat(root.lockCommand);
        } else {
            var lockScript = root.fallbackLockCommand[0];
            suspendProc.command = [
                "sh", "-c",
                'if [ ! -f "$1" ]; then printf "[Idle] aborting suspend: missing lock helper %s\\n" "$1" >&2; exit 1; fi; sh "$1" --wait && systemctl suspend',
                "sh", lockScript
            ];
        }
        suspendProc.running = true;
    }

    property IdleMonitor lockMonitor: IdleMonitor {
        id: lockMonitorItem
        enabled: root.lockEnabled
        timeout: root.seconds(root.lockEnabled ? root.lockMinutes : 1)
        respectInhibitors: true
        onIsIdleChanged: if (lockMonitorItem.isIdle && root.lockEnabled) root.lockNow()
    }

    property IdleMonitor blankMonitor: IdleMonitor {
        id: blankMonitorItem
        enabled: root.blankEnabled
        timeout: root.seconds(root.blankEnabled ? root.blankMinutes : 1)
        respectInhibitors: true
        onIsIdleChanged: {
            if (blankMonitorItem.isIdle) {
                if (root.blankEnabled) root.blankDisplay();
            } else {
                root.unblankDisplay();
            }
        }
        // Restore DPMS if blanking is turned off while the display is already dark.
        onEnabledChanged: if (!blankMonitorItem.enabled) root.unblankDisplay()
    }

    property IdleMonitor suspendMonitor: IdleMonitor {
        id: suspendMonitorItem
        enabled: root.suspendEnabled
        timeout: root.seconds(root.suspendEnabled ? root.suspendMinutes : 1)
        respectInhibitors: true
        onIsIdleChanged: if (suspendMonitorItem.isIdle && root.suspendEnabled) root.suspendNow()
    }
}
