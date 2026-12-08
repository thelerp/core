pragma Singleton

import QtQuick
import Quickshell
import Quickshell.Hyprland
import LerpSystem

Scope {
    id: service

    property bool enabled: true
    property var layouts: []
    property int index: 0
    property string label: "EN"
    property string main: ""
    property int _devicesReqId: 0
    // Socket2 `capslock>>0|1` tracks global state across unfocused apps; falls back to CapsLock.
    property bool _capsSocket2Seen: false
    property bool _capsDevicesSeen: false
    property bool _capsState: false
    readonly property bool capsLock: (service._capsSocket2Seen || service._capsDevicesSeen)
        ? service._capsState
        : CapsLock.active
    readonly property bool capsLockAvailable: service._capsSocket2Seen || service._capsDevicesSeen || CapsLock.available

    readonly property var names: ({
        "us": "English (US)",
        "gb": "English (UK)",
        "ca": "Canadian",
        "au": "English (Australian)",
        "ie": "Irish",
        "in": "Indian",
        "ru": "Russian",
        "ua": "Ukrainian",
        "by": "Belarusian",
        "bg": "Bulgarian",
        "rs": "Serbian",
        "hr": "Croatian",
        "si": "Slovenian",
        "mk": "Macedonian",
        "de": "German",
        "at": "German (Austria)",
        "ch": "Swiss",
        "fr": "French",
        "be": "Belgian",
        "es": "Spanish",
        "latam": "Spanish (Latin American)",
        "it": "Italian",
        "pt": "Portuguese",
        "br": "Portuguese (Brazil)",
        "nl": "Dutch",
        "se": "Swedish",
        "no": "Norwegian",
        "dk": "Danish",
        "fi": "Finnish",
        "is": "Icelandic",
        "pl": "Polish",
        "cz": "Czech",
        "sk": "Slovak",
        "hu": "Hungarian",
        "ro": "Romanian",
        "gr": "Greek",
        "tr": "Turkish",
        "il": "Hebrew",
        "ara": "Arabic",
        "ir": "Persian",
        "pk": "Urdu",
        "bd": "Bangla",
        "th": "Thai",
        "vn": "Vietnamese",
        "jp": "Japanese",
        "kr": "Korean",
        "cn": "Chinese",
        "tw": "Taiwanese",
        "mn": "Mongolian",
        "ge": "Georgian",
        "am": "Armenian",
        "kz": "Kazakh",
        "ee": "Estonian",
        "lv": "Latvian",
        "lt": "Lithuanian"
    })

    readonly property var codeAliases: ({
        "english": "EN",
        "us": "US",
        "uk": "GB",
        "united kingdom": "GB",
        "swedish": "SV",
        "svenska": "SV",
        "se": "SV",
        "german": "DE",
        "deutsch": "DE",
        "de": "DE",
        "french": "FR",
        "français": "FR",
        "fr": "FR",
        "spanish": "ES",
        "español": "ES",
        "es": "ES",
        "italian": "IT",
        "italiano": "IT",
        "it": "IT",
        "portuguese": "PT",
        "português": "PT",
        "pt": "PT",
        "russian": "RU",
        "русский": "RU",
        "ru": "RU",
        "ukrainian": "UA",
        "українська": "UA",
        "ua": "UA",
        "polish": "PL",
        "polski": "PL",
        "pl": "PL",
        "dutch": "NL",
        "nederlands": "NL",
        "nl": "NL",
        "norwegian": "NO",
        "norsk": "NO",
        "no": "NO",
        "danish": "DA",
        "dansk": "DA",
        "dk": "DA",
        "finnish": "FI",
        "suomi": "FI",
        "fi": "FI",
        "japanese": "JA",
        "jp": "JA",
        "korean": "KO",
        "kr": "KO",
        "chinese": "ZH",
        "cn": "ZH",
        "arabic": "AR",
        "ara": "AR",
        "hebrew": "HE",
        "il": "HE",
        "turkish": "TR",
        "tr": "TR",
        "greek": "EL",
        "gr": "EL"
    })

    function own(object, key) {
        return Object.prototype.hasOwnProperty.call(object, key);
    }

    function shortLabel(code) {
        return String(code || "").slice(0, 2).toUpperCase();
    }

    function entriesFor(keyboard) {
        if (!keyboard || typeof keyboard !== "object") return [];
        if (typeof keyboard.layout !== "string") return [];
        var pieces = keyboard.layout.split(",");
        var entries = [];
        for (var i = 0; i < pieces.length; i++) {
            var code = pieces[i].trim();
            if (code.length === 0) continue;
            var name = own(service.names, code) ? service.names[code] : code.toUpperCase();
            entries.push({ code: code, name: name });
        }
        return entries;
    }

    function resolveActive(active, position, entries) {
        if (Number.isInteger(position) && position >= 0 && position < entries.length) {
            return { index: position, label: shortLabel(entries[position].code) };
        }

        var needle = String(active || "").toLowerCase().trim();
        if (needle.length === 0) return null;

        for (var i = 0; i < entries.length; i++) {
            var entry = entries[i];
            if (String(entry.name).toLowerCase() === needle
                    || String(entry.code).toLowerCase() === needle)
                return { index: i, label: shortLabel(entry.code) };
        }

        for (var j = 0; j < entries.length; j++) {
            var first = String(entries[j].name).toLowerCase().split(/\s+/)[0];
            if (first.length === 0) continue;
            if (needle.indexOf(first) === 0 || first.indexOf(needle) === 0)
                return { index: j, label: shortLabel(entries[j].code) };
        }

        var words = String(active).toLowerCase().split(/[\s,()_-]+/);
        for (var k = 0; k < words.length; k++) {
            if (words[k].length > 0 && own(service.codeAliases, words[k]))
                return { label: service.codeAliases[words[k]] };
        }
        var ascii = String(active).replace(/[^A-Za-z]/g, "");
        return { label: ascii.length > 0 ? ascii.slice(0, 2).toUpperCase() : "??" };
    }

    function setActive(name, idx) {
        var resolved = resolveActive(name, idx, layouts);
        if (!resolved) return;
        if (resolved.index !== undefined) index = resolved.index;
        label = resolved.label;
    }

    // The keyboard Hyprland flags as main, else the first one.
    function mainKeyboard(keyboards) {
        for (var i = 0; i < keyboards.length; i++) {
            if (keyboards[i] && keyboards[i].main) return keyboards[i];
        }
        return keyboards[0];
    }

    function applyDevices(text) {
        var devices = JSON.parse(text);
        var keyboards = devices && Array.isArray(devices.keyboards) ? devices.keyboards : [];
        if (keyboards.length === 0) return;

        var chosen = mainKeyboard(keyboards);
        var entries = entriesFor(chosen);
        if (entries.length <= 1) {
            for (var j = 0; j < keyboards.length; j++) {
                var candidate = entriesFor(keyboards[j]);
                if (candidate.length > entries.length) {
                    chosen = keyboards[j];
                    entries = candidate;
                }
            }
        }

        main = chosen ? String(chosen.name || "") : "";
        layouts = entries;
        setActive(chosen ? String(chosen.active_keymap || "") : "",
                  chosen ? chosen.active_layout_index : undefined);
        if (chosen && typeof chosen.capsLock === "boolean") {
            service._capsDevicesSeen = true;
            if (!service._capsSocket2Seen)
                service._capsState = chosen.capsLock;
        }
    }

    function refresh() {
        if (service._devicesReqId > 0)
            HyprlandRequest.cancel(service._devicesReqId);
        service._devicesReqId = HyprlandRequest.requestAsync(Hyprland.requestSocketPath, "j/devices");
    }

    function switchTo(position) {
        var count = layouts.length;
        if (count < 2) return;
        var target = Number(position);
        if (!isFinite(target)) target = 0;
        var normalised = ((target % count) + count) % count;
        index = normalised;
        label = shortLabel(layouts[normalised].code);
        HyprlandRequest.requestAsync(Hyprland.requestSocketPath, "switchxkblayout all " + normalised);
        reconcile.restart();
    }

    function cycle(step) {
        var delta = Number(step === undefined || step === null ? 1 : step);
        switchTo(index + (isFinite(delta) ? delta : 1));
    }

    Connections {
        target: HyprlandRequest
        function onFinished(requestId, reply, ok) {
            if (requestId !== service._devicesReqId) return;
            service._devicesReqId = 0;
            if (!ok) return;
            try {
                service.applyDevices(reply);
            } catch (error) {}
        }
    }

    Timer {
        id: reconcile
        interval: 120
        onTriggered: service.refresh()
    }

    Connections {
        target: CapsLock
        function onActiveChanged() {
            if (!service._capsSocket2Seen)
                service._capsState = CapsLock.active;
        }
    }

    Connections {
        target: Hyprland

        function onRawEvent(event) {
            if (!event) return;
            if (event.name === "activelayout") {
                var data = String(event.data || "");
                var comma = data.indexOf(",");
                if (comma < 0) return;
                service.setActive(data.slice(comma + 1).trim());
                reconcile.restart();
            } else if (event.name === "capslock") {
                var raw = String(event.data || "").trim();
                if (raw === "1" || raw === "0") {
                    service._capsSocket2Seen = true;
                    service._capsState = (raw === "1");
                }
            } else if (event.name === "configreloaded") {
                service.refresh();
            }
        }
    }

    Component.onCompleted: refresh()
}
