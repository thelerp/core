pragma Singleton

import QtQuick
import Quickshell
import Quickshell.Networking
import LerpSystem

// Wi-Fi state and actions come from Quickshell.Networking; IPv4 lookup and rfkill
// run in-process via LerpSystem.NetworkHelpers. Nothing here is persisted.
Scope {
    id: root

    readonly property var devices: root.valueOfModel(Networking.devices)
    readonly property var wifiDevices: root.devicesOfType(root.devices, DeviceType.Wifi)
    readonly property var wiredDevices: root.devicesOfType(root.devices, DeviceType.Wired)
    readonly property var wifiDevice: root.wifiDevices[0] || null
    readonly property var wiredDevice: root.firstConnected(root.wiredDevices) || root.wiredDevices[0] || null

    readonly property bool available: Networking.backend === NetworkBackendType.NetworkManager
    readonly property bool wifiOn: Networking.wifiEnabled === true
    readonly property bool wifiHardwareEnabled: !!Networking.wifiHardwareEnabled
    readonly property bool ethernetUp: root.firstConnected(root.wiredDevices) !== null

    property int netRevision: 0

    // Reading netRevision re-evaluates these bindings when Wi-Fi state changes.
    readonly property var activeWifi: {
        root.netRevision;
        return root.firstConnected(root.networksOf(root.wifiDevice));
    }

    readonly property string wifiSsid: {
        root.netRevision;
        return root.activeWifi ? String(root.activeWifi.name || "") : "";
    }

    readonly property int wifiSignal: {
        root.netRevision;
        var net = root.activeWifi;
        if (!net) return 0;
        var raw = Number(net.signalStrength);
        if (!isFinite(raw)) return 0;
        return Math.min(100, Math.max(0, Math.round(raw * 100)));
    }

    readonly property var wifiNets: {
        root.netRevision;
        var nets = root.networksOf(root.wifiDevice);
        var rows = [];
        for (var i = 0; i < nets.length; i++) {
            var net = nets[i];
            if (!net || !net.name) continue;

            var signal = Math.round(Number(net.signalStrength) * 100);
            if (!isFinite(signal)) signal = 0;
            var secure = net.security !== WifiSecurityType.Open && net.security !== WifiSecurityType.Unknown;
            var inUse = net.connected === true;
            var saved = net.known === true;

            var row = null;
            for (var r = 0; r < rows.length; r++) {
                if (rows[r].ssid === net.name) {
                    row = rows[r];
                    break;
                }
            }

            if (row) {
                row.signal = Math.max(row.signal, signal);
                row.secure = row.secure || secure;
                row.inUse = row.inUse || inUse;
                row.saved = row.saved || saved;
            } else {
                rows.push({ ssid: net.name, signal: signal, secure: secure, inUse: inUse, saved: saved });
            }
        }

        rows.sort(function(left, right) {
            if (left.inUse !== right.inUse) return left.inUse ? -1 : 1;
            return right.signal - left.signal;
        });
        return rows;
    }

    property int addressRevision: 0
    readonly property string wifiIp: {
        root.addressRevision;
        return root.addressFor(root.wifiDevice);
    }
    readonly property string wiredIp: {
        root.addressRevision;
        return root.addressFor(root.wiredDevice);
    }

    property bool scanning: false
    property string busy: ""
    property bool disconnecting: false
    property string error: ""
    property bool airplane: false
    property bool preAirWifi: true
    property bool preAirBt: false
    property var connectTarget: null
    // The network being disconnected while a disconnect is in flight.
    property var disconnectTarget: null

    onWifiOnChanged: if (wifiOn && airplane) airplane = false

    Connections {
        target: BluetoothService
        function onOnChanged() { if (BluetoothService.on && root.airplane) root.airplane = false; }
    }

    Timer {
        id: scanIdle
        interval: 2500
        onTriggered: root.scanning = false
    }

    Timer {
        id: joinDeadline
        interval: 30000
        onTriggered: {
            if (root.busy !== "") {
                root.error = "Couldn't join the network.";
                root.busy = "";
            }
        }
    }

    Timer {
        id: disconnectDeadline
        interval: 15000
        onTriggered: {
            if (root.disconnecting) {
                root.error = "Couldn't disconnect.";
                root.disconnecting = false;
            }
        }
    }

    function valueOfModel(model) {
        if (!model) return [];
        if (Array.isArray(model)) return model;
        if (model.values !== undefined && typeof model.values !== "function") return model.values || [];
        return [];
    }

    function networksOf(device) {
        return device ? root.valueOfModel(device.networks) : [];
    }

    function devicesOfType(list, wanted) {
        var result = [];
        for (var i = 0; i < list.length; i++) {
            if (list[i] && list[i].type === wanted) result.push(list[i]);
        }
        return result;
    }

    function firstConnected(list) {
        for (var i = 0; i < list.length; i++) {
            if (list[i] && list[i].connected) return list[i];
        }
        return null;
    }

    function addressFor(device) {
        if (!device || !device.name) return "";
        return NetworkHelpers.ipv4Address(String(device.name));
    }

    // One watcher per device for address invalidation.
    Instantiator {
        model: Networking.devices
        delegate: Connections {
            required property var modelData
            target: modelData
            ignoreUnknownSignals: true
            function onConnectedChanged() { root.refreshAddresses(); }
            function onStateChanged() { root.refreshAddresses(); }
            function onNameChanged() { root.refreshAddresses(); }
        }
    }

    // One watcher per visible Wi-Fi network: the revision counter and the join and
    // disconnect outcomes reported by the live network object.
    Instantiator {
        model: root.wifiDevice ? root.wifiDevice.networks : null
        delegate: Connections {
            required property var modelData
            target: modelData
            ignoreUnknownSignals: true

            function onSignalStrengthChanged() { root.netRevision++; }
            function onKnownChanged() { root.netRevision++; }
            function onNameChanged() { root.netRevision++; }

            function onConnectedChanged() {
                root.netRevision++;
                if (modelData === root.connectTarget && modelData.connected) {
                    root.joinDone();
                    root.error = "";
                }
                if (root.disconnecting && modelData === root.disconnectTarget
                        && !modelData.connected && root.firstConnected(root.networksOf(root.wifiDevice)) === null) {
                    root.disconnecting = false;
                    root.error = "";
                    root.disconnectTarget = null;
                    disconnectDeadline.stop();
                }
            }

            function onStateChanged() {
                root.netRevision++;
                if (modelData === root.connectTarget && modelData.connected) root.joinDone();
            }

            function onConnectionFailed(reason) {
                if (modelData !== root.connectTarget) return;
                root.error = reason === ConnectionFailReason.NoSecrets
                        ? "Incorrect password."
                        : "Couldn't join the network.";
                root.joinDone();
            }
        }
    }

    // A refreshed scan result list can keep the same device but replace its model.
    Connections {
        target: root.wifiDevice ? root.wifiDevice.networks : null
        ignoreUnknownSignals: true
        function onValuesChanged() { root.netRevision++; }
    }

    Connections {
        target: Networking.devices
        ignoreUnknownSignals: true
        function onValuesChanged() { root.refreshAddresses(); }
    }

    function refreshAirplane() {
        root.airplane = NetworkHelpers.rfkillBlocked("wlan")
            && (!BluetoothService.adapter || NetworkHelpers.rfkillBlocked("bluetooth"));
    }

    Connections {
        target: NetworkHelpers
        ignoreUnknownSignals: true
        function onRfkillChanged() { root.refreshAirplane(); }
    }

    Component.onCompleted: {
        root.refreshAirplane();
        root.refreshAddresses();
    }

    function refreshAddresses() {
        root.addressRevision++;
    }

    function scanWifi() {
        if (!root.wifiDevice || !root.wifiOn) return;
        root.wifiDevice.scannerEnabled = true;
        root.scanning = true;
        scanIdle.restart();
    }

    function stopWifiScan() {
        root.scanning = false;
        scanIdle.stop();
        if (root.wifiDevice) root.wifiDevice.scannerEnabled = false;
    }

    function clearError() {
        root.error = "";
    }

    function setError(message) {
        root.error = String(message || "");
    }

    function toggleWifi() {
        if (!root.available) {
            root.error = "NetworkManager is not available.";
            return;
        }
        root.setWifiOn(!root.wifiOn);
        root.error = "";
    }

    function setWifiOn(on) {
        if (Networking.wifiEnabled === on) return;
        if (!on) root.stopWifiScan();
        Networking.wifiEnabled = on;
    }

    function toggleAirplane() {
        if (root.airplane) {
            root.airplane = false;
            if (!NetworkHelpers.setRfkill("all", false))
                AppHelpers.sh("rfkill unblock all");
            root.setWifiOn(root.preAirWifi);
            BluetoothService.setPowered(root.preAirBt);
        } else {
            root.preAirWifi = root.wifiOn;
            root.preAirBt = BluetoothService.on;
            root.airplane = true;
            BluetoothService.stopScan();
            if (!NetworkHelpers.setRfkill("all", true))
                AppHelpers.sh("rfkill block all");
            root.setWifiOn(false);
            BluetoothService.setPowered(false);
        }
    }

    // The join is over, either way: stop waiting and clear the busy name.
    function joinDone() {
        root.busy = "";
        joinDeadline.stop();
    }

    function connectWifi(ssid, pw) {
        if (root.busy !== "" || root.disconnecting) return;

        var net = null;
        var nets = root.networksOf(root.wifiDevice);
        for (var i = 0; i < nets.length; i++) {
            if (nets[i] && nets[i].name === ssid) {
                net = nets[i];
                break;
            }
        }
        if (!net) {
            root.error = "Network not found.";
            return;
        }

        root.error = "";
        root.busy = ssid;
        root.connectTarget = net;
        joinDeadline.restart();

        if (pw) net.connectWithPsk(pw);
        else net.connect();
    }

    function disconnectWifi() {
        if (root.busy !== "" || root.disconnecting) return;

        root.error = "";
        root.disconnecting = true;
        root.disconnectTarget = root.activeWifi;
        disconnectDeadline.restart();

        if (root.disconnectTarget) root.disconnectTarget.disconnect();
        else if (root.wifiDevice) root.wifiDevice.disconnect();
    }
}
