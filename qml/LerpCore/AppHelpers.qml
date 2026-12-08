pragma Singleton

import QtQuick
import Quickshell
import Quickshell.Io

// Stateless helpers for apps, desktop entries, icons and key chords.
QtObject {
    readonly property string logoPath: Paths.asset("lerp-logo.svg")
    readonly property string repoBin: Paths.fromFileUrl(Qt.resolvedUrl("../../bin")).replace(/\/$/, "")
    readonly property string soundDir: Paths.data("sounds/lerp")
    property var soundLast: ({})

    function sh(cmd) {
        Quickshell.execDetached(["sh", "-c", cmd]);
    }

    function playSound(name, vol) {
        if (Settings.system && Settings.system.uiSounds === false) return;
        var now = Date.now();
        var last = soundLast[name] || 0;
        if (now - last < 90) return;
        soundLast[name] = now;
        Quickshell.execDetached([
            "pw-play",
            "--volume=" + (vol === undefined ? 0.8 : vol),
            soundDir + "/" + name + ".wav"
        ]);
    }

    function toolCommand(name, args) {
        var finder = 'tool="$1"; repo="$2"; bin="$3"; shift 3; '
            + 'for candidate in "${LERP_BIN:-/nonexistent}/$tool" "$repo/$tool" "$bin" '
            + '"/usr/bin/$tool" "/usr/local/bin/$tool"; do '
            + 'if [ -x "$candidate" ]; then exec "$candidate" "$@"; fi; done; '
            + 'exec "$tool" "$@"';
        return ["sh", "-c", finder, "sh", name, repoBin, Paths.bin(name)].concat(args || []);
    }

    function runTool(name, args) {
        Quickshell.execDetached(toolCommand(name, args));
    }

    function lookup(appId) {
        if (!appId)
            return null;
        var entry = DesktopEntries.byId(appId);
        if (!entry && DesktopEntries.heuristicLookup)
            entry = DesktopEntries.heuristicLookup(appId);
        return entry;
    }

    function iconSrc(name, logicalPx) {
        var n = String(name || "");
        var px = logicalPx > 0 ? logicalPx : 20;
        var p = Icons.src(n, px);
        if (p !== "") return p;
        return Icons.src("application-x-executable", px);
    }

    // Kinds are checked in this order; a token matches when it is part of the app id.
    readonly property var appKindTokens: [
        { kind: "terminal", tokens: ["kitty", "alacritty", "foot", "wezterm", "ghostty",
                                     "konsole", "terminal", "xterm", "urxvt", "terminator",
                                     "tilix", "ptyxis"] },
        { kind: "browser", tokens: ["firefox", "chromium", "chrome", "brave", "zen-browser",
                                    "zen_browser", "vivaldi", "librewolf", "floorp", "waterfox",
                                    "opera", "epiphany", "falkon", "helium", "thorium",
                                    "microsoft-edge", "qutebrowser"] },
        { kind: "files", tokens: ["nautilus", "dolphin", "thunar", "nemo", "pcmanfm", "caja",
                                  "krusader"] },
        { kind: "editor", tokens: ["code", "codium", "cursor", "dev.zed", "kate", "gedit",
                                  "sublime", "geany", "neovide", "emacs", "jetbrains",
                                  "pycharm", "intellij", "clion", "webstorm"] }
    ]

    function appKind(id) {
        if (!id)
            return "";
        var value = id.toLowerCase();
        // Only the exact id is the browser; a substring test would also match "zenity".
        if (value === "zen")
            return "browser";
        for (var i = 0; i < appKindTokens.length; i++) {
            var tokens = appKindTokens[i].tokens;
            for (var t = 0; t < tokens.length; t++) {
                if (value.indexOf(tokens[t]) !== -1)
                    return appKindTokens[i].kind;
            }
        }
        return "";
    }

    function hasControlChars(s) {
        return /[\x00-\x1f\x7f]/.test(String(s || ""));
    }

    function luaEscape(s) {
        return String(s).replace(/\\/g, "\\\\").replace(/"/g, '\\"');
    }

    function regexEscape(s) {
        return String(s).replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
    }

    function normalizeAddress(raw, lower) {
        var s = (raw === undefined || raw === null) ? "" : String(raw).trim();
        if (!s) return "";
        if (lower) s = s.toLowerCase();
        if (s.indexOf("0x") !== 0 && s.indexOf("0X") !== 0) s = "0x" + s;
        return /^0x[0-9a-fA-F]+$/.test(s) ? s : "";
    }

    // The modifier name wtype expects for a key name given in lower case.
    function wtypeModifier(name) {
        if (name === "ctrl" || name === "control")
            return "ctrl";
        if (name === "super" || name === "win" || name === "cmd")
            return "logo";
        return name;
    }

    function keysCommand(mods, k, targetAddr) {
        var key = (k === undefined || k === null) ? "" : String(k).trim();
        if (!/^[A-Za-z0-9_-]+$/.test(key))
            return ["true"];

        var modList = Array.isArray(mods) ? mods : [];
        var validMods = [];
        var wtypeMods = [];
        var hyprMods = [];
        for (var i = 0; i < modList.length; i++) {
            var original = String(modList[i] || "").trim();
            if (!/^[A-Za-z0-9_]+$/.test(original))
                continue;
            validMods.push(original);
            wtypeMods.push(wtypeModifier(original.toLowerCase()));
            hyprMods.push(original.toUpperCase());
        }

        var wtypeArgs = [];
        for (i = 0; i < wtypeMods.length; i++)
            wtypeArgs.push("-M", wtypeMods[i]);
        wtypeArgs.push("-k", key);
        for (i = wtypeMods.length - 1; i >= 0; i--)
            wtypeArgs.push("-m", wtypeMods[i]);

        var ydotoolKey = validMods.length > 0 ? validMods.join("+") + "+" + key : key;
        var hyprJoined = hyprMods.join(" ");
        var rawAddr = (targetAddr === undefined || targetAddr === null) ? "" : String(targetAddr).trim();
        var addr = /^0x[0-9a-fA-F]+$/.test(rawAddr) ? rawAddr : "";
        var modsLua = luaEscape(hyprJoined);
        var keyLua = luaEscape(key);
        var activeArg = 'hl.dsp.send_shortcut({ mods = "' + modsLua + '", key = "' + keyLua + '" })';
        var sendArg = addr !== ""
            ? 'hl.dsp.send_shortcut({ mods = "' + modsLua + '", key = "' + keyLua + '", window = "address:' + luaEscape(addr) + '" })'
            : activeArg;

        // Without wtype or ydotool, hyprctl sends the chord to the target, then to the active window.
        var script = 'addr=$1; ykey=$2; sarg=$3; aarg=$4; shift 4; '
            + 'if [ -n "$addr" ]; then hyprctl dispatch "hl.dsp.focus({ window = \\"address:$addr\\" })" >/dev/null 2>&1; sleep 0.04; else sleep 0.03; fi; '
            + 'if command -v wtype >/dev/null 2>&1; then wtype "$@"; '
            + 'elif command -v ydotool >/dev/null 2>&1; then ydotool key "$ykey"; '
            + 'else hyprctl dispatch "$sarg" 2>/dev/null || hyprctl dispatch "$aarg" 2>/dev/null || true; fi';
        return ["sh", "-c", script, "sh", addr, ydotoolKey, sendArg, activeArg].concat(wtypeArgs);
    }
}
