pragma Singleton
import QtQml
import QtQuick
import Quickshell
import Quickshell.Wayland
import LerpSystem
import "lib/EmojiData.js" as EmojiData
import "lib/I18n.js" as I18n

// Clipboard history, entry actions, emoji data and the paste chord.
// State lives here; Spotlight/Bar own tab, selection and presentation.
Scope {
    id: root

    readonly property var _bridge: typeof ClipboardBridge !== "undefined" ? ClipboardBridge : null

    readonly property var barCfg: Settings.bar || ({})
    readonly property var spotlightCfg: Settings.spotlight || ({})
    readonly property bool barEnabled: barCfg.barEnabled !== false
    readonly property bool clipHistory: spotlightCfg.clipHistory !== false
    readonly property bool clipAutoPaste: spotlightCfg.clipAutoPaste !== false
    readonly property var emojiRecent: {
        var raw = spotlightCfg.emojiRecent;
        if (!raw || typeof raw !== "object" || typeof raw.length !== "number")
            return [];
        var copy = [];
        for (var i = 0; i < raw.length; i++)
            copy.push(raw[i]);
        return copy;
    }
    readonly property bool use24h: barCfg.use24h !== false
    readonly property bool clipWanted: clipHistory && barEnabled && Settings.ready

    property string clipState: "unknown"
    property bool _clipStarted: false
    property var clipEntries: []
    readonly property var clipModel: root._bridge && root._bridge.entriesModel !== undefined ? root._bridge.entriesModel : null
    property bool clipLoading: false
    readonly property string clipDir: Paths.cache("lerp/bar")
    readonly property string clipTimes: clipDir + "/clip-times"

    property string emojiFont: "Noto Color Emoji"
    property bool emojiColorFont: true
    property var emojiList: EmojiData.list
    property string emojiSource: "bundled"
    readonly property var emojiIndex: {
        var map = ({});
        for (var i = 0; i < emojiList.length; i++) {
            if (emojiList[i].length > 0)
                map[String(emojiList[i][0])] = emojiList[i];
        }
        return map;
    }
    property bool emojiTried: false
    property var pasteCmd: null

    Connections {
        target: root._bridge
        ignoreUnknownSignals: true
        function onEntriesChanged() { root.syncEntries(); }
        function onAvailableChanged() { root.syncState(); }
        function onActiveChanged() { root.syncState(); }
    }

    Timer {
        id: pasteTimer
        interval: 230
        onTriggered: {
            if (root.pasteCmd !== null)
                Quickshell.execDetached(root.pasteCmd);
        }
    }

    Component.onCompleted: {
        loadEmojiFont();
        clipWatch();
    }
    onClipWantedChanged: clipWatch()

    function syncState() {
        if (!root._bridge) {
            clipState = "missing";
            return;
        }
        if (root._clipStarted && clipWanted)
            clipState = root._bridge.active ? "ok" : "missing";
        else
            clipState = (root._bridge.available || root._bridge.active) ? "ok" : "missing";
    }

    function clipWatch() {
        if (!root._bridge) {
            clipState = "missing";
            return;
        }
        if (clipWanted) {
            if (typeof root._bridge.setMaxEntries === "function")
                root._bridge.setMaxEntries(300);
            if (typeof root._bridge.start === "function") {
                root._bridge.start(clipDir);
                root._clipStarted = true;
            }
            syncState();
            syncEntries();
        } else {
            root._clipStarted = false;
            if (typeof root._bridge.stop === "function")
                root._bridge.stop();
            syncState();
        }
    }

    function refresh() {
        if (!root._bridge) {
            clipState = "missing";
            clipEntries = [];
            clipLoading = false;
            return;
        }
        syncState();
        syncEntries();
    }

    function formatBytes(bytes) {
        var b = Number(bytes);
        if (!isFinite(b) || b <= 0) return "";
        if (b >= 1024 * 1024) return (b / (1024 * 1024)).toFixed(1) + " MB";
        if (b >= 1024) return (b / 1024).toFixed(1) + " KB";
        return Math.round(b) + " B";
    }

    function syncEntries() {
        if (!root._bridge || typeof root._bridge.entries !== "function") {
            clipLoading = false;
            return;
        }
        var raw = root._bridge.entries();
        var out = [];
        if (raw && typeof raw === "object" && typeof raw.length === "number") {
            for (var i = 0; i < raw.length; i++) {
                var item = raw[i];
                if (item) out.push(clipBridgeEntry(item));
            }
        }
        clipEntries = out;
        clipLoading = false;
    }

    // A factory, so each row's closure keeps its own entry.
    function clipRunner(entry) {
        return function () { clipPick(entry, undefined); };
    }

    function clipBridgeEntry(raw) {
        var entryId = String(raw.id);
        var ts = Number(raw.ts) || 0;
        if (String(raw.kind || "") === "image") {
            var dims = String(raw.dims || "");
            var title = dims !== "" ? I18n.tr("Image ") + dims.replace("x", "×") : I18n.tr("Image ").trim();
            var ext = String(raw.ext || "png").toLowerCase();
            var sizeStr = formatBytes(raw.bytes);
            var label = I18n.tr("Image • ") + ext.toUpperCase() + (sizeStr !== "" ? " • " + sizeStr : "");
            var imgPath = String(raw.path || "");
            var thumb = imgPath !== ""
                ? "file://" + encodeURI(imgPath).replace(/#/g, "%23").replace(/\?/g, "%3F")
                : "";
            var when = clipWhen(ts);
            return {
                id: entryId, text: "", kind: "image", title: title, label: label,
                host: "", thumb: thumb, color: "", path: imgPath, ext: ext,
                sub: when ? label + " • " + when : label
            };
        }

        var content = String(raw.text || "");
        var preview = String(raw.preview || content);
        var entry = clipEntry(entryId, content, ts);
        if (entry.kind === "text" && preview !== "")
            entry.title = preview;
        entry.path = "";
        entry.ext = "txt";
        return entry;
    }

    function clipEntry(id, text, timestamp) {
        var content = String(text || "");
        var entryId = String(id);
        var kind = "text";
        var title = content;
        var label = I18n.tr("Text");
        var host = "";
        var thumb = "";
        var color = "";

        if (/^(?:https?|ftp):\/\/\S+$/i.test(content)
                || /^www\.[^.\s]+\.[^\s]+$/i.test(content)) {
            kind = "url";
            host = content.replace(/^(?:https?|ftp):\/\//i, "").split(/[\/?#]/)[0];
            label = I18n.tr("URL • ") + host;
        } else if (/^#(?:[0-9A-Fa-f]{3}|[0-9A-Fa-f]{6}|[0-9A-Fa-f]{8})$/.test(content)) {
            kind = "color";
            label = I18n.tr("Color");
            color = content;
        }

        var when = clipWhen(timestamp);
        return {
            id: entryId, text: content, kind: kind, title: title, label: label,
            host: host, thumb: thumb, color: color,
            sub: when ? label + " • " + when : label
        };
    }

    function clipWhen(epochSeconds) {
        var seconds = Number(epochSeconds);
        if (!isFinite(seconds) || seconds <= 0) return "";
        var date = new Date(seconds * 1000);
        var time = Qt.formatDateTime(date, use24h ? "HH:mm" : "h:mm ap");
        var now = new Date();
        var today = new Date(now.getFullYear(), now.getMonth(), now.getDate());
        var day = new Date(date.getFullYear(), date.getMonth(), date.getDate());
        var days = Math.round((today.getTime() - day.getTime()) / 86400000);
        if (days === 0) return I18n.tr("Copied ") + time;
        if (days === 1) return I18n.tr("Copied Yesterday, ") + time;
        return I18n.tr("Copied ") + I18n.locale().toString(date, "d MMM") + ", " + time;
    }

    function clipFiltered(query) {
        var q = String(query || "").trim().toLowerCase();
        var out = [];
        for (var i = 0; i < clipEntries.length && out.length < 150; i++) {
            var entry = clipEntries[i];
            var text = String(entry.text || "").toLowerCase();
            var label = String(entry.label || "").toLowerCase();
            if (q !== "" && text.indexOf(q) < 0 && label.indexOf(q) < 0) continue;
            var row = Object.assign({}, entry);
            row.confirm = false;
            row.run = clipRunner(entry);
            out.push(row);
        }
        return out;
    }

    function clipPick(entry, paste) {
        if (!entry) return;
        var id = parseInt(entry.id, 10);
        if (isNaN(id)) return;
        var copied = false;
        if (root._bridge && typeof root._bridge.copyEntry === "function")
            copied = root._bridge.copyEntry(id) === true;
        var doPaste = paste === undefined ? clipAutoPaste : paste;
        if (copied && doPaste) pasteSoon();
    }

    function clipOpen(entry) {
        if (!entry) return;
        var id = parseInt(entry.id, 10);
        if (isNaN(id)) return;

        if (entry.kind === "url") {
            var target = String(entry.text || "");
            if (/^www\./i.test(target)) target = "https://" + target;
            Quickshell.execDetached(["xdg-open", target]);
            return;
        }

        if (entry.kind === "image") {
            if (entry.path)
                Quickshell.execDetached(["xdg-open", String(entry.path)]);
            return;
        }

        if (root._bridge && typeof root._bridge.materializeText === "function") {
            var filePath = String(root._bridge.materializeText(id) || "");
            if (filePath !== "")
                Quickshell.execDetached(["xdg-open", filePath]);
        }
    }

    function clipDelete(entry) {
        if (!entry) return;
        var id = parseInt(entry.id, 10);
        if (isNaN(id)) return;
        clipEntries = clipEntries.filter(function (row) { return row.id !== entry.id; });
        if (root._bridge && typeof root._bridge.removeEntry === "function")
            root._bridge.removeEntry(id);
    }

    function clipClear() {
        clipEntries = [];
        if (root._bridge && typeof root._bridge.wipe === "function")
            root._bridge.wipe();
    }

    function pasteSoon() {
        var active = ToplevelManager.activeToplevel;
        var terminal = active && AppHelpers.appKind(active.appId) === "terminal";
        pasteCmd = AppHelpers.keysCommand(terminal ? ["ctrl", "shift"] : ["ctrl"], "v", "");
        pasteTimer.restart();
    }

    function setAutoPaste(on) {
        Settings.patch("spotlight", { clipAutoPaste: !!on });
    }

    function loadEmojiFont() {
        if (!root._bridge || typeof root._bridge.emojiFontInfo !== "function") return;
        var info = root._bridge.emojiFontInfo();
        if (!info) return;
        var fam = String(info.family || "").trim();
        var isColor = info.color === true;
        emojiColorFont = isColor;
        if (fam !== "" && isColor)
            emojiFont = fam;
    }

    function ensure() {
        if (emojiTried) return;
        emojiTried = true;
        if (!root._bridge || typeof root._bridge.loadEmojiData !== "function") return;
        var raw = root._bridge.loadEmojiData();
        if (!raw || typeof raw !== "object" || typeof raw.length !== "number" || raw.length < 800)
            return;
        var parsed = [];
        for (var i = 0; i < raw.length; i++) {
            var row = raw[i];
            if (row && typeof row === "object" && typeof row.length === "number" && row.length >= 5)
                parsed.push([String(row[0]), String(row[1]), String(row[2]), Number(row[3]), String(row[4])]);
        }
        if (parsed.length < 800) return;
        emojiList = parsed;
        emojiSource = "system";
    }

    function emojiItems(query, category) {
        var q = String(query || "").trim().toLowerCase();
        if (q !== "") return emojiSearch(q);

        var cat = Number(category);
        if (!isFinite(cat) || cat < 0) return [];
        var out = [];
        if (cat === 0) {
            for (var i = 0; i < emojiRecent.length; i++) {
                var glyph = String(emojiRecent[i]);
                if (Object.prototype.hasOwnProperty.call(emojiIndex, glyph))
                    out.push(emojiIndex[glyph]);
            }
            return out;
        }
        for (var j = 0; j < emojiList.length; j++) {
            if (emojiList[j][3] === cat - 1) out.push(emojiList[j]);
        }
        return out;
    }

    function emojiSearch(q) {
        var buckets = [[], [], [], [], [], []];
        for (var i = 0; i < emojiList.length; i++) {
            var row = emojiList[i];
            if (row.length < 5) continue;
            var name = row[1].toLowerCase();
            var keywords = row[2].toLowerCase();
            var search = row[4].toLowerCase();
            var score = -1;
            if (name === q) {
                score = 0;
            } else if (name.indexOf(q) === 0) {
                score = 1;
            } else if (keywords.split(/\s+/).indexOf(q) >= 0) {
                score = 2;
            } else if (name.split(/\s+/).some(function (word) { return word.indexOf(q) === 0; })) {
                score = 3;
            } else if (search.indexOf(q) === 0) {
                score = 4;
            } else if (search.indexOf(q) >= 0) {
                score = 5;
            }
            if (score >= 0) buckets[score].push(row);
        }
        var out = [];
        for (var b = 0; b < buckets.length && out.length < 240; b++) {
            for (var k = 0; k < buckets[b].length && out.length < 240; k++)
                out.push(buckets[b][k]);
        }
        return out;
    }

    function emojiPick(row) {
        if (!row || row.length === 0) return;
        var glyph = String(row[0]);
        var next = [glyph];
        for (var i = 0; i < emojiRecent.length && next.length < 24; i++) {
            if (String(emojiRecent[i]) !== glyph) next.push(emojiRecent[i]);
        }
        Settings.patch("spotlight", { emojiRecent: next });
        var copied = false;
        if (root._bridge && typeof root._bridge.copyText === "function")
            copied = root._bridge.copyText(glyph) === true;
        var doPaste = clipAutoPaste;
        if (copied && doPaste) pasteSoon();
    }
}
