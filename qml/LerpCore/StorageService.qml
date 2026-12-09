pragma Singleton
// Encrypted volume unlock, mount, and safe-eject service backed by LerpSystem.UDisks2Bridge.
import QtQuick
import Quickshell
import Quickshell.Io
import LerpSystem

Scope {
    id: root

    readonly property var _bridge: typeof UDisks2Bridge !== "undefined" ? UDisks2Bridge : null

    property bool open: false
    property string mode: "unlock"    // "unlock" | "busy"
    property string device: ""
    property string label: ""
    property string sizeText: ""
    property string fsType: "LUKS"
    property bool busy: false
    property string errorText: ""
    property var blockingApps: []
    property var volumes: []
    readonly property var volumesModel: root._bridge && root._bridge.volumesModel !== undefined ? root._bridge.volumesModel : null

    property string _pendingOp: ""
    property string _pendingTarget: ""
    property bool _pendingReadOnly: false
    property string _pendingCleartextPath: ""
    property string _pendingMountPoint: ""
    property bool _pendingForce: false
    property string _pendingDrivePath: ""
    property bool _pendingCanPowerOff: false
    property bool _pendingEjectable: false
    property var _pendingUnmountQueue: []
    property var _pendingLockQueue: []

    signal unlockFailed()
    signal volumeMounted(string device, string mountPoint)

    function _clearPending() {
        _pendingOp = "";
        _pendingTarget = "";
        _pendingReadOnly = false;
        _pendingCleartextPath = "";
        _pendingMountPoint = "";
        _pendingForce = false;
        _pendingDrivePath = "";
        _pendingCanPowerOff = false;
        _pendingEjectable = false;
        _pendingUnmountQueue = [];
        _pendingLockQueue = [];
    }

    function _normalizeVolumes(raw) {
        var list = [];
        if (raw && typeof raw === "object" && typeof raw.length === "number") {
            for (var i = 0; i < raw.length; i++) {
                if (raw[i]) list.push(raw[i]);
            }
        }
        return list;
    }

    function refreshVolumes() {
        if (!root._bridge) {
            volumes = [];
            return [];
        }
        if (typeof root._bridge.refreshVolumes === "function")
            root._bridge.refreshVolumes();
        if (typeof root._bridge.volumes === "function") {
            var list = _normalizeVolumes(root._bridge.volumes());
            volumes = list;
            return list;
        }
        return volumes;
    }

    function _findVolume(target) {
        var t = String(target || "").trim();
        if (!t) return null;
        var list = refreshVolumes();
        for (var i = 0; i < list.length; i++) {
            var v = list[i];
            if (String(v.objectPath || "") === t
                    || String(v.devPath || "") === t
                    || String(v.rawDevPath || "") === t
                    || String(v.name || "") === t) {
                return v;
            }
        }
        return null;
    }

    function _blockObjectPath(target, vol) {
        var t = String(target || "").trim();
        if (t.indexOf("/org/freedesktop/UDisks2/block_devices/") === 0)
            return t;
        if (vol && vol.objectPath)
            return String(vol.objectPath);
        if (t.indexOf("/dev/") === 0) {
            var base = t.substring(5);
            if (/^[A-Za-z0-9_-]+$/.test(base))
                return "/org/freedesktop/UDisks2/block_devices/" + base.replace(/-/g, "_");
        }
        return "";
    }

    function _driveObjectPath(target, vol) {
        var t = String(target || "").trim();
        if (t.indexOf("/org/freedesktop/UDisks2/drives/") === 0)
            return t;
        if (vol && vol.drivePath)
            return String(vol.drivePath);
        return "";
    }

    function promptUnlock(dev, volLabel, sizeStr, fs) {
        device = String(dev || "").trim();
        label = String(volLabel || device || "Encrypted Volume");
        sizeText = String(sizeStr || "");
        fsType = String(fs || "LUKS");
        errorText = "";
        blockingApps = [];
        mode = "unlock";
        busy = false;
        open = true;
    }

    function promptBusy(dev, volLabel, blockers) {
        device = String(dev || "").trim();
        label = String(volLabel || device || "Volume");
        var list = [];
        if (blockers && typeof blockers === "object" && typeof blockers.length === "number") {
            for (var i = 0; i < blockers.length; i++)
                list.push(blockers[i]);
        }
        blockingApps = list;
        errorText = "";
        mode = "busy";
        busy = false;
        open = true;
    }

    function close() {
        open = false;
        busy = false;
        errorText = "";
    }

    function submitPassphrase(passphrase, remember, readOnly) {
        if (busy || !device) return;
        if (!passphrase) {
            errorText = "Enter a passphrase";
            unlockFailed();
            return;
        }
        if (!root._bridge || typeof root._bridge.unlock !== "function") {
            errorText = "Storage service is unavailable";
            unlockFailed();
            return;
        }
        var vol = _findVolume(device);
        var objPath = _blockObjectPath(device, vol);
        if (!objPath) {
            errorText = "Could not locate volume";
            unlockFailed();
            return;
        }
        _clearPending();
        errorText = "";
        busy = true;
        _pendingOp = "unlock";
        _pendingTarget = objPath;
        _pendingReadOnly = !!readOnly;
        root._bridge.unlock(objPath, String(passphrase));
    }

    function _advanceEjectQueue() {
        if (_pendingUnmountQueue.length > 0 && root._bridge && typeof root._bridge.unmount === "function") {
            var nextUnmount = _pendingUnmountQueue[0];
            _pendingUnmountQueue = _pendingUnmountQueue.slice(1);
            _pendingOp = "eject-unmount";
            _pendingTarget = nextUnmount;
            root._bridge.unmount(nextUnmount, _pendingForce);
            return;
        }
        if (_pendingLockQueue.length > 0 && root._bridge && typeof root._bridge.lock === "function") {
            var nextLock = _pendingLockQueue[0];
            _pendingLockQueue = _pendingLockQueue.slice(1);
            _pendingOp = "eject-lock";
            _pendingTarget = nextLock;
            root._bridge.lock(nextLock);
            return;
        }
        if (_pendingDrivePath !== "" && root._bridge) {
            var drivePath = _pendingDrivePath;
            _pendingDrivePath = "";
            if (_pendingCanPowerOff && typeof root._bridge.powerOff === "function") {
                _pendingOp = "eject-poweroff";
                _pendingTarget = drivePath;
                root._bridge.powerOff(drivePath);
                return;
            }
            if (_pendingEjectable && typeof root._bridge.eject === "function") {
                _pendingOp = "eject-drive";
                _pendingTarget = drivePath;
                root._bridge.eject(drivePath);
                return;
            }
        }
        _clearPending();
        busy = false;
        root.close();
    }

    function ejectDevice(dev, force) {
        var target = String(dev || device || "").trim();
        if (!target || busy) return;
        if (!root._bridge) {
            device = target;
            mode = "busy";
            errorText = "Storage service is unavailable";
            open = true;
            return;
        }
        var list = refreshVolumes();
        var vol = null;
        for (var i = 0; i < list.length; i++) {
            var v = list[i];
            if (String(v.objectPath || "") === target
                    || String(v.devPath || "") === target
                    || String(v.rawDevPath || "") === target
                    || String(v.name || "") === target) {
                vol = v;
                break;
            }
        }
        var objPath = _blockObjectPath(target, vol);
        var drivePath = _driveObjectPath(target, vol);
        if (!objPath && !drivePath) {
            device = target;
            mode = "busy";
            errorText = "Could not locate volume";
            open = true;
            return;
        }

        _clearPending();
        if (device !== target || label === "")
            label = String((vol && (vol.label || vol.name)) || target);
        device = target;
        busy = true;
        errorText = "";
        _pendingForce = !!force;
        _pendingDrivePath = drivePath;
        _pendingCanPowerOff = Boolean(vol && vol.canPowerOff === true);
        _pendingEjectable = Boolean(vol && vol.ejectable === true);

        var unmountQueue = [];
        var lockQueue = [];
        var seenUnmount = {};
        var seenLock = {};

        function pushUnmount(path) {
            var p = String(path || "");
            if (p !== "" && !seenUnmount[p]) {
                seenUnmount[p] = true;
                unmountQueue.push(p);
            }
        }

        function pushLock(path) {
            var p = String(path || "");
            if (p !== "" && !seenLock[p]) {
                seenLock[p] = true;
                lockQueue.push(p);
            }
        }

        if (drivePath !== "") {
            for (var j = 0; j < list.length; j++) {
                var sib = list[j];
                if (String(sib.drivePath || "") !== drivePath)
                    continue;
                if (sib.canPowerOff === true)
                    _pendingCanPowerOff = true;
                if (sib.ejectable === true)
                    _pendingEjectable = true;
                if (sib.mounted === true && sib.objectPath)
                    pushUnmount(sib.objectPath);
                if (sib.cryptoBackingPath)
                    pushLock(sib.cryptoBackingPath);
                else if (sib.encrypted === true && sib.locked === false && sib.objectPath)
                    pushLock(sib.objectPath);
            }
        }

        if (objPath && (!vol || vol.mounted === true))
            pushUnmount(objPath);
        if (vol) {
            if (vol.cryptoBackingPath)
                pushLock(vol.cryptoBackingPath);
            else if (vol.encrypted === true && vol.locked === false && vol.objectPath)
                pushLock(vol.objectPath);
        }

        _pendingUnmountQueue = unmountQueue;
        _pendingLockQueue = lockQueue;
        _advanceEjectQueue();
    }

    function mount(target, options) {
        if (!root._bridge || typeof root._bridge.mount !== "function") return;
        var vol = _findVolume(target);
        var objPath = _blockObjectPath(target, vol);
        if (!objPath) return;
        root._bridge.mount(objPath, options || ({}));
    }

    function unmount(target, force) {
        if (!root._bridge || typeof root._bridge.unmount !== "function") return;
        var vol = _findVolume(target);
        var objPath = _blockObjectPath(target, vol);
        if (!objPath) return;
        root._bridge.unmount(objPath, !!force);
    }

    function unlock(target, passphrase) {
        if (!root._bridge || typeof root._bridge.unlock !== "function") return;
        var vol = _findVolume(target);
        var objPath = _blockObjectPath(target, vol);
        if (!objPath) return;
        root._bridge.unlock(objPath, String(passphrase || ""));
    }

    function lock(target) {
        if (!root._bridge || typeof root._bridge.lock !== "function") return;
        var vol = _findVolume(target);
        var objPath = _blockObjectPath(target, vol);
        if (!objPath) return;
        root._bridge.lock(objPath);
    }

    function eject(target) {
        var t = String(target || "").trim();
        if (!t) return;
        if (t.indexOf("/org/freedesktop/UDisks2/drives/") === 0
                && root._bridge && typeof root._bridge.eject === "function") {
            root._bridge.eject(t);
            return;
        }
        ejectDevice(t, false);
    }

    Connections {
        target: root._bridge
        ignoreUnknownSignals: true

        function onVolumesChanged() {
            if (root._bridge && typeof root._bridge.refreshVolumes === "function")
                root._bridge.refreshVolumes();
            else
                root.refreshVolumes();
        }

        function onVolumesReady(vols) {
            root.volumes = root._normalizeVolumes(vols);
        }

        function onUnlocked(objectPath, cleartextPath) {
            if (root._pendingOp === "unlock" && objectPath === root._pendingTarget)
                root._pendingCleartextPath = String(cleartextPath || "");
        }

        function onMounted(objectPath, mountPoint) {
            if (root._pendingOp === "unlock-mount" && objectPath === root._pendingTarget) {
                root._pendingMountPoint = String(mountPoint || "");
            } else if (root._pendingOp === "") {
                root.volumeMounted(objectPath, String(mountPoint || ""));
            }
        }

        function onOperationFinished(op, target, ok, error) {
            if (op === "unlock" && root._pendingOp === "unlock" && target === root._pendingTarget) {
                if (!ok) {
                    var err = String(error || "").trim();
                    root._clearPending();
                    root.busy = false;
                    root.errorText = /passphrase|key|incorrect|failed|wrong|decrypt/i.test(err)
                        ? "Incorrect passphrase — try again"
                        : (err || "Could not unlock volume");
                    root.unlockFailed();
                    return;
                }
                var clearPath = root._pendingCleartextPath;
                var refreshed = root.refreshVolumes();
                var clearVol = null;
                if (clearPath !== "") {
                    for (var i = 0; i < refreshed.length; i++) {
                        if (String(refreshed[i].objectPath || "") === clearPath) {
                            clearVol = refreshed[i];
                            break;
                        }
                    }
                }
                var hasFs = Boolean(clearVol
                    && (clearVol.hasFilesystem === true
                        || (clearVol.hasFilesystem === undefined
                            && !clearVol.locked
                            && String(clearVol.fsType || "") !== "crypto_LUKS")));
                if (clearVol && clearVol.mounted === true) {
                    var devAlready = root.device;
                    var existingMp = String(clearVol.mountPoint || "");
                    root._clearPending();
                    root.busy = false;
                    root.close();
                    root.volumeMounted(devAlready, existingMp);
                } else if (clearPath !== "" && hasFs && root._bridge && typeof root._bridge.mount === "function") {
                    var ro = root._pendingReadOnly;
                    root._pendingOp = "unlock-mount";
                    root._pendingTarget = clearPath;
                    root._pendingMountPoint = "";
                    root._bridge.mount(clearPath, ro ? { readOnly: true } : ({}));
                } else {
                    var dev = root.device;
                    root._clearPending();
                    root.busy = false;
                    root.close();
                    root.volumeMounted(dev, "");
                }
                return;
            }

            if (op === "mount" && root._pendingOp === "unlock-mount" && target === root._pendingTarget) {
                var mp = root._pendingMountPoint;
                var devMounted = root.device;
                var mountErr = String(error || "").trim();
                var alreadyMounted = !ok && /AlreadyMounted|already mounted/i.test(mountErr);
                if (alreadyMounted && mp === "") {
                    var afterList = root.refreshVolumes();
                    for (var k = 0; k < afterList.length; k++) {
                        if (String(afterList[k].objectPath || "") === target) {
                            mp = String(afterList[k].mountPoint || "");
                            break;
                        }
                    }
                }
                root._clearPending();
                root.busy = false;
                if (ok || alreadyMounted) {
                    root.close();
                    root.volumeMounted(devMounted, mp);
                } else {
                    root.errorText = mountErr || "Could not mount unlocked volume";
                    root.unlockFailed();
                }
                return;
            }

            if (op === "unmount" && root._pendingOp === "eject-unmount" && target === root._pendingTarget) {
                if (!ok) {
                    root._clearPending();
                    root.busy = false;
                    root.mode = "busy";
                    root.errorText = String(error || "").trim() || "Target is busy";
                    root.open = true;
                    return;
                }
                root._advanceEjectQueue();
                return;
            }

            if (op === "lock" && root._pendingOp === "eject-lock" && target === root._pendingTarget) {
                if (!ok) {
                    root._clearPending();
                    root.busy = false;
                    root.mode = "busy";
                    root.errorText = String(error || "").trim() || "Could not lock encrypted volume";
                    root.open = true;
                    return;
                }
                root._advanceEjectQueue();
                return;
            }

            if ((op === "powerOff" && root._pendingOp === "eject-poweroff" && target === root._pendingTarget)
                    || (op === "eject" && root._pendingOp === "eject-drive" && target === root._pendingTarget)) {
                if (!ok) {
                    root._clearPending();
                    root.busy = false;
                    root.mode = "busy";
                    root.errorText = String(error || "").trim()
                        || (op === "powerOff" ? "Could not power off drive" : "Could not eject drive");
                    root.open = true;
                    return;
                }
                root._clearPending();
                root.busy = false;
                root.close();
            }
        }
    }

    IpcHandler {
        target: "storage"
        function unlock(dev: string, volLabel: string, sizeStr: string): void {
            root.promptUnlock(dev || "/dev/sdb1", volLabel || "Backup SSD", sizeStr || "1.0 TB", "LUKS2");
        }
        function busy(dev: string, volLabel: string): void {
            root.promptBusy(dev || "/dev/sdb1", volLabel || "Backup SSD", ["nautilus", "kitty"]);
        }
        function eject(dev: string): void { root.ejectDevice(dev, false); }
        function close(): void { root.close(); }
    }
}
