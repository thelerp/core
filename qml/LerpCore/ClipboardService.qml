pragma Singleton
import QtQml
import QtQuick
import Quickshell
import Quickshell.Io
import Quickshell.Wayland
import "lib/EmojiData.js" as EmojiData
import "lib/I18n.js" as I18n

// Clipboard history, entry actions, emoji data and the paste chord.
// State lives here; Spotlight/Bar own tab, selection and presentation.
Scope {
    id: root

    readonly property var barCfg: Settings.bar || ({})
    readonly property var spotlightCfg: Settings.spotlight || ({})
    readonly property bool barEnabled: barCfg.barEnabled !== false
    readonly property bool clipHistory: spotlightCfg.clipHistory !== false
    readonly property bool clipAutoPaste: spotlightCfg.clipAutoPaste !== false
    readonly property var emojiRecent: Array.isArray(spotlightCfg.emojiRecent) ? spotlightCfg.emojiRecent : []
    readonly property bool use24h: barCfg.use24h !== false
    readonly property bool clipWanted: clipHistory && barEnabled && Settings.ready

    property string clipState: "unknown"
    property var clipEntries: []
    property bool clipLoading: false
    readonly property string clipDir: Paths.cache("lerp/bar")
    readonly property string clipTimes: clipDir + "/clip-times"

    property string emojiFont: "Noto Color Emoji"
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

    readonly property string clipProbeCmd: `if ! command -v wl-paste >/dev/null 2>&1 || ! command -v cliphist >/dev/null 2>&1; then
    echo missing
    exit 0
fi
mkdir -p "$1/clip"
for p in $(pgrep -x wl-paste 2>/dev/null); do
    if tr '\\0' ' ' < "/proc/$p/cmdline" 2>/dev/null | grep -q cliphist; then
        echo external
        exit 0
    fi
done
echo ok`

    readonly property string clipStoreCmd: `cliphist store
id=$(cliphist list | head -n1 | cut -f1)
last=$(tail -n1 "$1" 2>/dev/null | cut -f1)
if [ -n "$id" ] && [ "$id" != "$last" ]; then
    printf '%s\\t%s\\n' "$id" "$(date +%s)" >> "$1"
fi`

    readonly property string clipListCmd: `if ! command -v cliphist >/dev/null 2>&1; then
    echo '@@MISSING@@'
    exit 0
fi
mkdir -p "$1/clip" || exit 1
touch "$1/clip-times" || exit 1
rows=$(mktemp "\${TMPDIR:-/tmp}/lerp-clip-rows.XXXXXX") || exit 1
images=$(mktemp "\${TMPDIR:-/tmp}/lerp-clip-images.XXXXXX") || exit 1
trap 'rm -f "$rows" "$images"' EXIT
timeout 10 cliphist list 2>/dev/null | head -n 300 > "$rows" || true
now=$(date +%s)
: > "$images"
while IFS= read -r row; do
    [ -n "$row" ] || continue
    id=$(printf '%s' "$row" | cut -f1)
    [ "$id" != "$row" ] || continue
    [ -n "$id" ] || continue
    if ! grep -q "^$id[[:space:]]" "$1/clip-times" 2>/dev/null; then
        printf '%s\\t%s\\n' "$id" "$now" >> "$1/clip-times"
    fi
    content=$(printf '%s' "$row" | cut -f2-)
    case "$content" in
        "[[ binary data "*) printf '%s\\n' "$row" >> "$images" ;;
    esac
done < "$rows"
if [ -s "$1/clip-times" ]; then
    tail -n 3000 "$1/clip-times" > "$1/clip-times.tmp" && mv "$1/clip-times.tmp" "$1/clip-times"
fi
head -n 30 "$images" | while IFS= read -r row; do
    id=$(printf '%s' "$row" | cut -f1)
    [ -n "$id" ] || continue
    img="$1/clip/$id.img"
    if [ ! -s "$img" ]; then
        if timeout 10 cliphist decode "$id" > "$img.tmp" 2>/dev/null; then
            mv "$img.tmp" "$img"
        else
            rm -f "$img.tmp"
        fi
    fi
done
find "$1/clip" -type f -name '*.img' -mtime +3 -delete 2>/dev/null || true
cat "$rows"
echo '@@TIMES@@'
cat "$1/clip-times"`

    readonly property string emojiLoadCmd: `testfile=
for f in /usr/share/unicode/emoji/emoji-test.txt /usr/share/unicode/ucd/emoji/emoji-test.txt /usr/share/unicode-emoji/emoji-test.txt /usr/local/share/unicode/emoji/emoji-test.txt "\${XDG_DATA_HOME:-$HOME/.local/share}/unicode/emoji-test.txt"; do
    if [ -r "$f" ]; then testfile="$f"; break; fi
done
if [ -z "$testfile" ]; then
    testfile=$(find /usr/share /usr/local/share -maxdepth 6 -type f -name emoji-test.txt 2>/dev/null | head -n1)
fi
if [ -z "$testfile" ] || [ ! -r "$testfile" ]; then
    echo '@@NONE@@'
    exit 0
fi
echo '@@TEST@@'
grep -E '^(# group:|[0-9A-Fa-f].*; )' "$testfile"
echo '@@CLDR@@'
for f in /usr/share/unicode/cldr/common/annotations/en.xml /usr/share/unicode/cldr/common/annotationsDerived/en.xml /usr/share/cldr/common/annotations/en.xml /usr/share/cldr/common/annotationsDerived/en.xml /usr/share/unicode/annotations/en.xml /usr/share/unicode/annotationsDerived/en.xml "\${XDG_DATA_HOME:-$HOME/.local/share}/unicode/cldr/common/annotations/en.xml" "\${XDG_DATA_HOME:-$HOME/.local/share}/unicode/cldr/common/annotationsDerived/en.xml"; do
    [ -r "$f" ] && grep -o '<annotation[^>]*>[^<]*</annotation>' "$f"
done
find /usr/share /usr/local/share -maxdepth 7 -type f \\( -path '*/annotations/en.xml' -o -path '*/annotationsDerived/en.xml' \\) ! -path '/usr/share/unicode/cldr/common/*' ! -path '/usr/share/cldr/common/*' ! -path '/usr/share/unicode/*' -exec grep -ho '<annotation[^>]*>[^<]*</annotation>' {} + 2>/dev/null || true`

    Process {
        id: clipProbe
        command: ["sh", "-c", root.clipProbeCmd, "sh", root.clipDir]
        stdout: StdioCollector {
            id: probeOut
            onStreamFinished: root.readProbe()
        }
    }

    Process {
        id: clipWatchText
        command: ["wl-paste", "--type", "text", "--watch", "sh", "-c",
                  root.clipStoreCmd, "sh", root.clipTimes]
    }

    Process {
        id: clipWatchImg
        command: ["wl-paste", "--type", "image", "--watch", "sh", "-c",
                  root.clipStoreCmd, "sh", root.clipTimes]
    }

    Process {
        id: clipListProc
        command: ["sh", "-c", root.clipListCmd, "sh", root.clipDir]
        property bool exitReceived: false
        property bool streamDone: false
        property int lastExitCode: -1
        stdout: StdioCollector {
            id: listOut
            onStreamFinished: {
                clipListProc.streamDone = true;
                root.finishListIfReady();
            }
        }
        onExited: (code, status) => {
            clipListProc.lastExitCode = code;
            clipListProc.exitReceived = true;
            if (code !== 0) {
                root.clipLoading = false;
                return;
            }
            root.finishListIfReady();
        }
    }

    Process {
        id: fontProbe
        command: ["sh", "-c", "fc-match -f '%{family[0]}|%{color}' emoji 2>/dev/null"]
        stdout: StdioCollector {
            id: fontOut
            onStreamFinished: root.readFont(fontOut.text)
        }
        running: true
    }

    Process {
        id: emojiLoadProc
        command: ["sh", "-c", root.emojiLoadCmd]
        stdout: StdioCollector {
            id: emojiOut
            onStreamFinished: root.emojiLoad(emojiOut.text)
        }
    }

    Timer {
        id: pasteTimer
        interval: 230
        onTriggered: {
            if (root.pasteCmd !== null)
                Quickshell.execDetached(root.pasteCmd);
        }
    }

    Component.onCompleted: clipWatch()
    onClipWantedChanged: clipWatch()

    function clipWatch() {
        clipProbe.running = clipWanted;
        if (clipWanted) return;
        clipWatchText.running = false;
        clipWatchImg.running = false;
    }

    function readProbe() {
        clipState = String(probeOut.text || "").trim();
        if (!clipWanted) return;
        clipWatchText.running = clipState === "ok";
        clipWatchImg.running = clipState === "ok";
    }

    function refresh() {
        if (clipLoading) return;
        clipLoading = true;
        clipListProc.exitReceived = false;
        clipListProc.streamDone = false;
        clipListProc.lastExitCode = -1;
        clipListProc.running = true;
    }

    function finishListIfReady() {
        if (!clipListProc.exitReceived || !clipListProc.streamDone) return;
        clipLoading = false;
        if (clipListProc.lastExitCode !== 0) return;
        readList();
    }

    function readList() {
        var text = String(listOut.text || "");
        clipLoading = false;
        if (text.indexOf("@@MISSING@@") === 0) {
            clipState = "missing";
            clipEntries = [];
            return;
        }
        clipEntries = clipParse(text);
    }

    // A factory, so each row's closure keeps its own entry.
    function clipRunner(entry) {
        return function () { clipPick(entry, undefined); };
    }

    function clipParse(text) {
        var raw = String(text || "");
        var marker = "@@TIMES@@\n";
        var at = raw.indexOf(marker);
        var listText = at >= 0 ? raw.substring(0, at) : raw;
        var timesText = at >= 0 ? raw.substring(at + marker.length) : "";

        var times = ({});
        var trows = timesText.split("\n");
        for (var i = 0; i < trows.length; i++) {
            var tab = trows[i].indexOf("\t");
            if (tab < 0) continue;
            var tid = trows[i].substring(0, tab);
            var stamp = Number(trows[i].substring(tab + 1));
            times[tid] = isFinite(stamp) ? stamp : 0;
        }

        var entries = [];
        var rows = listText.split("\n");
        for (var j = 0; j < rows.length; j++) {
            var split = rows[j].indexOf("\t");
            if (split < 1) continue;
            var id = rows[j].substring(0, split);
            var known = Object.prototype.hasOwnProperty.call(times, id);
            entries.push(clipEntry(id, rows[j].substring(split + 1), known ? times[id] : 0));
        }
        return entries;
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

        var image = /^\[\[ binary data (.+) (\S+) ([0-9]+)x([0-9]+) \]\]$/.exec(content);
        if (image) {
            kind = "image";
            title = I18n.tr("Image ") + image[3] + "×" + image[4];
            label = I18n.tr("Image • ") + image[2].toUpperCase() + " • " + image[1];
            thumb = "file://" + encodeURI(clipDir + "/clip/" + entryId + ".img")
                .replace(/#/g, "%23").replace(/\?/g, "%3F");
        } else if (/^(?:https?|ftp):\/\/\S+$/i.test(content)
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
        AppHelpers.sh("cliphist decode " + id + " | wl-copy");
        var doPaste = paste === undefined ? clipAutoPaste : paste;
        if (doPaste) pasteSoon();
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

        var ext = "txt";
        if (entry.kind === "image") {
            // First label match wins; an unknown image type opens as PNG.
            var imageTypes = [["png", "png"], ["jpeg", "jpeg"], ["jpg", "jpeg"], ["webp", "webp"],
                              ["gif", "gif"], ["bmp", "bmp"]];
            var label = String(entry.label || "").toLowerCase();
            ext = "png";
            for (var i = 0; i < imageTypes.length; i++) {
                if (label.indexOf(imageTypes[i][0]) >= 0) {
                    ext = imageTypes[i][1];
                    break;
                }
            }
        }
        var script = 'umask 077; '
            + 'base="${XDG_RUNTIME_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}}"; '
            + '[ -n "$base" ] || exit 1; '
            + 'd="$base/lerp-clip"; '
            + 'mkdir -p -m 0700 "$d" && chmod 0700 "$d" || exit 1; '
            + 'f="$d/clip-$1.$2"; timeout 10 cliphist decode "$1" > "$f" '
            + '&& exec xdg-open "$f"';
        Quickshell.execDetached(["sh", "-c", script, "sh", String(id), ext]);
    }

    function clipDelete(entry) {
        if (!entry) return;
        if (isNaN(parseInt(entry.id, 10))) return;
        clipEntries = clipEntries.filter(function (row) { return row.id !== entry.id; });
        var script = "printf '%s\\t\\n' \"$1\" | cliphist delete; rm -f \"$2\"";
        Quickshell.execDetached(["sh", "-c", script, "sh", String(entry.id),
                                 clipDir + "/clip/" + String(entry.id) + ".img"]);
    }

    function clipClear() {
        clipEntries = [];
        Quickshell.execDetached(["sh", "-c", 'cliphist wipe; rm -f "$1/clip-times" "$1/clip/"*',
                                 "sh", clipDir]);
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

    function ensure() {
        if (emojiTried) return;
        emojiTried = true;
        emojiLoadProc.running = true;
    }

    function readFont(text) {
        var parts = String(text || "").trim().split("|");
        if (parts.length === 2 && parts[0] && parts[1].toLowerCase() === "true")
            emojiFont = parts[0];
    }

    // &amp; comes last so an escaped "&lt;" in the source stays as text.
    function emojiDecode(value) {
        var entities = [["&quot;", "\""], ["&apos;", "'"], ["&lt;", "<"], ["&gt;", ">"], ["&amp;", "&"]];
        var out = String(value);
        for (var i = 0; i < entities.length; i++)
            out = out.split(entities[i][0]).join(entities[i][1]);
        return out;
    }

    function emojiAnnotations(cldrPart) {
        var annotations = ({});
        var annotationRe = /<annotation\b([^>]*)>([^<]*)<\/annotation>/g;
        var match;
        while ((match = annotationRe.exec(cldrPart)) !== null) {
            var attrs = match[1];
            if (/\btype\s*=\s*["']tts["']/.test(attrs)) continue;
            var cp = /\bcp\s*=\s*["']([^"']*)["']/.exec(attrs);
            if (!cp) continue;
            var key = emojiDecode(cp[1]).replace(/️/g, "");
            var value = emojiDecode(match[2]);
            annotations[key] = annotations[key] === undefined ? value : annotations[key] + " | " + value;
        }

        return annotations;
    }

    function emojiRows(testPart, annotations) {
        var groups = ["Smileys & Emotion", "People & Body", "Animals & Nature", "Food & Drink",
                      "Travel & Places", "Activities", "Objects", "Symbols", "Flags"];
        var category = -1;
        var parsed = [];
        var lines = testPart.split("\n");
        for (var i = 0; i < lines.length; i++) {
            var line = lines[i].trim();
            var group = /^#\s*group:\s*(.*)$/.exec(line);
            if (group) {
                category = groups.indexOf(group[1].trim());
                continue;
            }
            if (/^#\s*subgroup:/.test(line)) continue;
            var emoji = /^([0-9A-Fa-f]+(?:\s+[0-9A-Fa-f]+)*)\s*;\s*fully-qualified\s*#\s*(\S+)\s+E[0-9.]+\s+(.+)$/.exec(line);
            if (!emoji) continue;
            var title = emoji[3];
            if (title.toLowerCase().indexOf("skin tone") >= 0) continue;
            if (category < 0) continue;
            var glyph = emoji[2];
            var glyphKey = glyph.replace(/️/g, "");
            var extra = (annotations[glyphKey] || "").replace(/️/g, "").replace(/ \| /g, " ");
            parsed.push([glyph, title, extra, category, (title + " " + extra).toLowerCase()]);
        }

        return parsed;
    }

    function emojiLoad(text) {
        var raw = String(text || "");
        var testAt = raw.indexOf("@@TEST@@");
        var cldrAt = raw.indexOf("@@CLDR@@");
        if (testAt < 0 || cldrAt < 0 || cldrAt < testAt) return;
        var parsed = emojiRows(raw.substring(testAt + 8, cldrAt),
                               emojiAnnotations(raw.substring(cldrAt + 8)));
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
        Quickshell.execDetached(["sh", "-c", 'printf %s "$1" | wl-copy', "sh", glyph]);
        if (clipAutoPaste) pasteSoon();
    }
}
