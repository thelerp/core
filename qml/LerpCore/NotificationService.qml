pragma Singleton

import QtQuick
import Quickshell
import Quickshell.Io
import Quickshell.Services.Notifications
import LerpFiles

Scope {
    id: s

    property bool dnd: false
    property bool wantEnabled: true
    property int unread: 0
    property int seq: 0
    property var refs: ({})
    property var _handlers: ({})
    property bool drainSoundPlayed: false
    property bool gone: false
    property bool open: false
    property bool clearing: false
    property int clearCut: 0
    property var mergeFrom: ({})
    property bool flying: false

    readonly property var histModel: hist
    readonly property var toastsModel: toasts
    readonly property var service: Plugins.serviceMap["lerp.notifications"] || null
    readonly property var systemNotifApps: [
        "", "lerp", "settings", "system", "notify-send", "networkmanager",
        "network", "power", "upower", "battery", "udiskie", "udisks", "disks",
        "polkit", "systemd", "screenshot", "grim", "hyprland", "bluetooth",
        "blueman", "updates", "pacman"
    ]

    signal notifDustAll()

    ListModel {
        id: hist
        onCountChanged: writeTimer.restart()
    }

    ListModel {
        id: toasts
    }

    Timer {
        id: attachTimer
        interval: 0
        onTriggered: s.attach()
    }

    Timer {
        id: writeTimer
        interval: 300
        onTriggered: s.writeHistory()
    }

    Timer {
        id: flyTimer
        interval: 900
        onTriggered: s.flying = false
    }

    Timer {
        id: clearTimer
        onTriggered: {
            s.clear();
            s.clearing = false;
        }
    }

    Connections {
        target: Settings
        function onNotificationsChanged() { attachTimer.restart(); }
        function onReadyChanged() { attachTimer.restart(); }
    }

    Connections {
        target: s.service
        function onReceived(notification) { s.receive(notification); }
        function onReceiverReadyChanged() {
            if (!s.gone && s.service && s.service.receiverReady !== true) Qt.callLater(s.attach);
        }
        function onDrainingChanged() {
            if (s.service && s.service.draining === true) s.drainSoundPlayed = false;
        }
    }

    Component.onCompleted: Qt.callLater(s.attach)

    Component.onDestruction: {
        s.gone = true;
        var ns = s.service;
        if (!ns) return;
        if (typeof ns.releaseReceiver === "function") ns.releaseReceiver(s);
        else if (typeof ns.setReceiverReady === "function") ns.setReceiverReady(false);
    }

    onServiceChanged: {
        s.releaseAllRefs();
        Qt.callLater(s.attach);
    }

    onUnreadChanged: writeTimer.restart()

    onMergeFromChanged: {
        if (mergeFrom && Object.keys(mergeFrom).length > 0) {
            flying = true;
            flyTimer.restart();
        }
    }

    onOpenChanged: {
        if (!open) mergeFrom = ({});
    }

    function readSettings() {
        if (!Settings.ready) return false;
        var on = Settings.get("notifications", "notificationsEnabled") !== false;
        if (s.wantEnabled !== on) {
            s.wantEnabled = on;
            if (!on) { s.releaseAllRefs(); s.dropToasts(); }
        }
        var d = Settings.get("notifications", "notifDnd") === true;
        if (s.dnd !== d) s.dnd = d;
        return true;
    }

    function attach() {
        if (s.gone) return;
        if (!s.readSettings()) return;
        var ns = s.service;
        if (!ns) return;
        if (ns.enabled !== s.wantEnabled) ns.enabled = s.wantEnabled;
        if (!s.wantEnabled && typeof ns.clearPending === "function") ns.clearPending();
        if (typeof ns.claimReceiver === "function") {
            if (ns.receiverReady !== true || ns.receiverOwner !== s) ns.claimReceiver(s);
        } else if (typeof ns.setReceiverReady === "function" && ns.receiverReady !== true) {
            ns.setReceiverReady(true, s);
        }
        if (typeof ns.drain === "function") ns.drain();
    }

    function setDnd(v) {
        var d = v === true;
        if (s.dnd === d) return;
        s.dnd = d;
        Settings.patch("notifications", { notifDnd: d });
    }

    function setOpen(v) {
        s.open = v === true;
    }

    function setMergeFrom(m) {
        s.mergeFrom = m;
    }

    function index(model, id) {
        for (var i = 0; i < model.count; i++) {
            if (model.get(i).nid === id) return i;
        }
        return -1;
    }

    function unreadSync() {
        var n = 0;
        for (var i = 0; i < hist.count; i++) {
            if (hist.get(i).unread === true) n++;
        }
        if (s.unread !== n) s.unread = n;
    }

    function markRead() {
        for (var i = 0; i < hist.count; i++) {
            if (hist.get(i).unread === true) hist.setProperty(i, "unread", false);
        }
        s.unread = 0;
    }

    function dropToasts() {
        if (toasts.count > 0) toasts.clear();
    }

    function isSystem(n) {
        var app = String(n.appName || n.app || "").toLowerCase();
        try {
            if (n.hints && (n.hints["sound-file"] || n.hints["sound-name"])) return false;
        } catch (e) {}
        return s.systemNotifApps.indexOf(app) >= 0;
    }

    function post(summary, body, appName, timeoutSeconds) {
        if (!s.wantEnabled) return;
        s.receive({
            appName: appName || "Lerp",
            summary: summary || "",
            body: body || "",
            appIcon: "",
            image: "",
            urgency: 1,
            expireTimeout: timeoutSeconds === undefined ? 5 : timeoutSeconds,
            actions: []
        });
    }

    function releaseRef(id, shouldDismiss) {
        var n = s.refs[id];
        var h = s._handlers[id];
        delete s.refs[id];
        delete s._handlers[id];
        if (n && h) {
            try { n.closed.disconnect(h.closed); } catch (e) {}
            try { n.summaryChanged.disconnect(h.summary); } catch (e) {}
            try { n.bodyChanged.disconnect(h.body); } catch (e) {}
            try { n.urgencyChanged.disconnect(h.urgency); } catch (e) {}
            try { n.imageChanged.disconnect(h.image); } catch (e) {}
        }
        if (n) {
            if (shouldDismiss) {
                try { if (typeof n.dismiss === "function") n.dismiss(); } catch (e) {}
            }
            try { n.tracked = false; } catch (e) {}
        }
    }

    function releaseAllRefs() {
        var keys = Object.keys(s.refs);
        for (var i = 0; i < keys.length; i++)
            s.releaseRef(keys[i], false);
        s.refs = ({});
        s._handlers = ({});
    }

    function updateField(id, key, val) {
        var ti = s.index(toasts, id);
        if (ti >= 0) toasts.setProperty(ti, key, val);
        var hi = s.index(hist, id);
        if (hi >= 0) hist.setProperty(hi, key, val);
    }

    function receive(n) {
        if (!n) return;
        var replay = n.notifReplay === true;
        var id = ++s.seq;
        if (!replay) {
            n.tracked = true;
            s.refs[id] = n;
        }
        var ic = n.image ? String(n.image) : (n.appIcon ? Icons.src(n.appIcon, 40) : "");
        var urg = replay
            ? Math.max(0, Math.min(2, Math.round(Number(n.urgency) || 0)))
            : (n.urgency === NotificationUrgency.Critical ? 2 : (n.urgency === NotificationUrgency.Low ? 0 : 1));
        var rec = {
            nid: id, app: n.appName || n.app || "",
            summary: n.summary || "",
            body: n.body || "",
            icon: ic || "",
            urgency: urg,
            time: (replay && Number(n.time) > 0) ? Number(n.time) : Date.now(),
            timeout: n.expireTimeout > 0 ? Math.round(n.expireTimeout * 1000) : 0,
            unread: !s.open,
            actions: replay && Array.isArray(n.actions) ? n.actions : []
        };

        hist.insert(0, rec);
        while (hist.count > 60) {
            var old = hist.get(hist.count - 1).nid;
            hist.remove(hist.count - 1);
            if (s.index(toasts, old) < 0) s.releaseRef(old, false);
        }

        if ((!s.dnd || urg === 2) && !s.open) {
            var drainBurst = s.service && s.service.draining === true;
            if (!s.dnd && s.isSystem(n)
                    && !(String(rec.app).toLowerCase() === "lerp" && rec.summary.indexOf("Screenshot") === 0)
                    && (!drainBurst || !s.drainSoundPlayed)) {
                if (!GamingService.gaming) AppHelpers.playSound("glass", 0.7);
                if (drainBurst) s.drainSoundPlayed = true;
            }
            toasts.insert(0, rec);
            while (toasts.count > 4) toasts.remove(toasts.count - 1);
        }

        s.unreadSync();
        if (replay) return;
        var h = {
            closed: function() { s.toastRemove(id); },
            summary: function() { s.updateField(id, "summary", n.summary || ""); },
            body: function() { s.updateField(id, "body", n.body || ""); },
            urgency: function() {
                var u = n.urgency === NotificationUrgency.Critical ? 2 : (n.urgency === NotificationUrgency.Low ? 0 : 1);
                s.updateField(id, "urgency", u);
            },
            image: function() {
                var nextIc = n.image ? String(n.image) : (n.appIcon ? Icons.src(n.appIcon, 40) : "");
                s.updateField(id, "icon", nextIc || "");
            }
        };
        s._handlers[id] = h;
        try { n.closed.connect(h.closed); } catch (e) {}
        try { n.summaryChanged.connect(h.summary); } catch (e) {}
        try { n.bodyChanged.connect(h.body); } catch (e) {}
        try { n.urgencyChanged.connect(h.urgency); } catch (e) {}
        try { n.imageChanged.connect(h.image); } catch (e) {}
    }

    function appIcon(app) {
        var name = "";
        if (app) {
            try {
                var entry = DesktopEntries.heuristicLookup(app);
                if (entry && entry.icon) name = entry.icon;
            } catch (e) {}
            if (!name) name = String(app).toLowerCase();
        }
        return name ? (Icons.src(name, 32) || "") : "";
    }

    function writeHistory() {
        var out = [];
        for (var i = 0; i < hist.count && out.length < 20; i++) {
            var r = hist.get(i);
            if (r.unread !== true) continue;
            out.push({
                id: r.nid,
                app: r.app || "Notification",
                icon: s.appIcon(r.app),
                time: r.time
            });
        }
        AtomicFile.write(Paths.cache("lerp/lock-notifs.json"), JSON.stringify(out));
    }

    function toastRemove(id) {
        var i = s.index(toasts, id);
        if (i >= 0) toasts.remove(i);
        if (s.index(hist, id) < 0) s.releaseRef(id, false);
    }

    function deleteNotification(id) {
        s.toastRemove(id);
        var i = s.index(hist, id);
        if (i >= 0) hist.remove(i);
        s.releaseRef(id, true);
        s.unreadSync();
        Qt.callLater(s.unreadSync);
    }

    function clearAnimated() {
        if (hist.count === 0) return;
        s.clearCut = s.seq;
        s.clearing = true;
        s.notifDustAll();
        clearTimer.interval = 950 + Math.min(hist.count, 12) * 55;
        clearTimer.restart();
    }

    function clear() {
        var cut = s.clearCut > 0 ? s.clearCut : s.seq;
        for (var ti = toasts.count - 1; ti >= 0; ti--) {
            if (toasts.get(ti).nid <= cut) toasts.remove(ti);
        }
        var keep = {};
        var keepHandlers = {};
        for (var hi = hist.count - 1; hi >= 0; hi--) {
            var nid = hist.get(hi).nid;
            if (nid > cut) {
                if (s.refs[nid]) keep[nid] = s.refs[nid];
                if (s._handlers[nid]) keepHandlers[nid] = s._handlers[nid];
                continue;
            }
            hist.remove(hi);
            s.releaseRef(nid, true);
        }
        var remKeys = Object.keys(s.refs);
        for (var ri = 0; ri < remKeys.length; ri++) {
            var rk = remKeys[ri];
            if (!keep[rk]) s.releaseRef(rk, false);
        }
        s.refs = keep;
        s._handlers = keepHandlers;
        s.clearCut = 0;
        s.unreadSync();
    }

    function activate(id) {
        var n = s.refs[id];
        if (n && n.actions) {
            try {
                for (var i = 0; i < n.actions.length; i++) {
                    if (n.actions[i].identifier === "default") {
                        n.actions[i].invoke();
                        break;
                    }
                }
            } catch (e) {}
        }
        s.toastRemove(id);
    }
}
