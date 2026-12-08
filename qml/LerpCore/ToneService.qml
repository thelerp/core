pragma Singleton
import QtQuick
import Quickshell
import Quickshell.Io
import LerpFiles
import "lib/ToneMap.js" as ToneMap

Scope {
    id: tone

    readonly property var barCfg: Settings.bar || {}
    readonly property bool darkMode: barCfg.darkMode !== false
    readonly property bool barEnabled: barCfg.barEnabled !== false
    readonly property bool autoContrast: barCfg.autoContrast !== false
    readonly property string barBackgroundMode: barCfg.barBackgroundMode || "transparent"
    readonly property string wallpaperPath: String(barCfg.wallpaperPath || "")
    readonly property string wallpaperVideo: String(barCfg.wallpaperVideo || "")

    readonly property string toneScript: Paths.asset("tone.sh")

    readonly property int minSampleAgeMs: 1500
    readonly property int staggerMs: 120
    readonly property int checkRetryMs: 60000
    readonly property int errorNotifyMs: 300000
    readonly property int cacheLimit: ToneMap.CACHE_LIMIT

    property int barTone: 0
    property int revision: 0
    property bool toolsOk: true
    property bool toolsChecked: false
    property string toolError: ""
    property int barH: 28
    property bool gaming: GamingService.gaming
    property var wallpaperAccent: null
    property var glassClients: null

    property var tones: ({})
    property var queue: []
    property string sampling: ""
    property string lastError: ""
    property double lastNotifyAt: 0
    property double lastLogAt: 0

    function toneFor(name) { return ToneMap.toneFor(tones, name); }
    function fallbackFor(name) { return ToneMap.fallbackFor(tones, name); }
    function mixedFor(name) { return ToneMap.mixedFor(tones, name); }

    function measureBar() { sampleScreens(); }

    // Auto contrast samples only when it is on, the bar is shown and the bar is not solid.
    function contrastWanted() {
        return autoContrast && barEnabled && barBackgroundMode !== "solid";
    }

    // The primary screen when it is known, otherwise the first listed screen.
    function defaultScreenName() {
        var primary = DisplayService.monitorPrimary;
        if (primary) return primary;
        var screen = DisplayService.primaryScreen();
        return screen ? ToneMap.nameOf(screen) : "";
    }

    function publishDefault() {
        barTone = toneFor(defaultScreenName());
    }

    function checkTools() {
        if (probe.running) return;
        if (!contrastWanted()) return;
        probe.command = ["sh", toneScript, "--check"];
        probe.running = true;
    }

    function report(msg) {
        var text = String(msg || "");
        var now = Date.now();
        if (lastError === text && lastLogAt > 0 && now - lastLogAt < errorNotifyMs) return;
        lastError = text;
        lastLogAt = now;
        console.warn("[tone] " + text);
    }

    function notifyUnavailable(msg) {
        var now = Date.now();
        if (lastNotifyAt > 0 && now - lastNotifyAt < errorNotifyMs) return;
        lastNotifyAt = now;
        NotificationService.post("Auto contrast unavailable", msg);
    }

    function markEveryScreen() {
        adoptTones(ToneMap.markAll(tones, currentScreenNames(), Date.now()));
        publishDefault();
    }

    function reset() {
        queue = [];
        sampling = "";
        adoptTones({});
        barTone = 0;
    }

    function staticWallpaperPath() {
        if (wallpaperVideo !== "") return "";
        var p = wallpaperPath.trim();
        if (p === "") return "";
        if (p.indexOf("file://") === 0) {
            p = p.slice(7);
            if (/^localhost\//i.test(p))
                p = p.slice(9);
            try { p = decodeURIComponent(p); }
            catch (e) {}
        }
        return p;
    }

    function imageHeightFraction(screen) {
        var rect = ToneMap.sampleRect(screen, barH);
        var sh = Number(screen && screen.height) || 0;
        if (sh <= 0) return 0.08;
        return Math.max(0.01, Math.min(1.0, rect.h / sh));
    }

    function trySampleWallpaper(name, screen) {
        var img = staticWallpaperPath();
        if (img === "" || typeof PathInfo === "undefined" || typeof PathInfo.sampleImageTone !== "function")
            return false;
        var reading = PathInfo.sampleImageTone(img, 0.0, imageHeightFraction(screen));
        if (!reading || reading.valid !== true)
            return false;
        adoptTones(ToneMap.record(tones, name, reading.value, reading.spread, Date.now(), darkMode));
        publishDefault();
        return true;
    }

    function sampleScreens(force) {
        if (!contrastWanted() || gaming) return;

        if (staticWallpaperPath() !== "") {
            var nativeScreens = currentScreens();
            adoptTones(ToneMap.prune(tones, currentScreenNames(), cacheLimit));

            var nativeDue = force
                ? ToneMap.screenNames(nativeScreens)
                : ToneMap.dueScreens(nativeScreens, tones, Date.now(), minSampleAgeMs);
            var fallbackDue = [];
            var anyNativeOk = false;
            for (var i = 0; i < nativeDue.length; i++) {
                var name = nativeDue[i];
                var screen = screenNamed(name);
                if (!screen) continue;
                if (trySampleWallpaper(name, screen))
                    anyNativeOk = true;
                else
                    fallbackDue.push(name);
            }
            if (anyNativeOk && fallbackDue.length === 0) {
                toolError = "";
                retryTimer.stop();
                return;
            }
            if (fallbackDue.length === 0)
                return;
            if (!toolsChecked) {
                checkTools();
                return;
            }
            if (!toolsOk) return;
            queue = uniqueNames(fallbackDue.concat(queue));
            pump();
            return;
        }

        if (!toolsChecked) {
            checkTools();
            return;
        }
        if (!toolsOk) return;

        var screens = currentScreens();
        adoptTones(ToneMap.prune(tones, currentScreenNames(), cacheLimit));

        var due = ToneMap.dueScreens(screens, tones, Date.now(), minSampleAgeMs);
        queue = uniqueNames(due.concat(queue));
        pump();
    }

    // Keeps the first copy of each name and drops the screen being sampled now.
    function uniqueNames(names) {
        var listed = Object.create(null);
        var unique = [];
        for (var i = 0; i < names.length; i++) {
            var name = names[i];
            if (!name || name === sampling || Object.prototype.hasOwnProperty.call(listed, name)) continue;
            listed[name] = true;
            unique.push(name);
        }
        return unique;
    }

    function screenNamed(name) {
        var screens = currentScreens();
        for (var i = 0; i < screens.length; i++) {
            if (ToneMap.nameOf(screens[i]) === name) return screens[i];
        }
        return null;
    }

    // Starts the first queued screen that is still listed; the rest stay queued.
    function pump() {
        if (sampler.running) return;
        var pending = queue.slice();
        while (pending.length > 0) {
            var name = pending.shift();
            var screen = name ? screenNamed(name) : null;
            if (!screen) continue;

            var rect = ToneMap.sampleRect(screen, barH);
            sampler.pendingName = name;
            sampling = name;
            sampler.command = ["sh", toneScript, "0.25", String(rect.x), String(rect.y), String(rect.w), String(rect.h)];
            sampler.running = true;
            break;
        }
        queue = pending;
    }

    function currentScreens() {
        return Quickshell.screens || [];
    }

    function currentScreenNames() {
        return ToneMap.screenNames(currentScreens());
    }

    function adoptTones(next) {
        tones = next;
        revision++;
    }

    function toolsDown(reason) {
        toolsChecked = true;
        toolsOk = false;
        toolError = reason;
        queue = [];
        retryTimer.restart();
    }

    function recordFailure(name, reason) {
        adoptTones(ToneMap.markFallback(tones, name || defaultScreenName(), Date.now()));
        publishDefault();
        report("screen " + (name || "?") + ": " + reason);
        notifyUnavailable("Could not measure the bar backdrop. The bar uses a solid background. " + reason);
    }

    // Turning the bar or auto contrast off clears the cache; turning it on re-samples.
    function applyToggle(on) {
        if (!on) {
            reset();
            return;
        }
        if (toolsChecked && !toolsOk) markEveryScreen();
        resampleTimer.restart();
    }

    Timer {
        id: resampleTimer
        interval: 350
        onTriggered: tone.sampleScreens()
    }

    Timer {
        id: staggerTimer
        interval: tone.staggerMs
        onTriggered: tone.pump()
    }

    Timer {
        id: retryTimer
        interval: tone.checkRetryMs
        onTriggered: {
            if (!tone.toolsChecked || tone.toolsOk) return;
            if (tone.barBackgroundMode !== "solid") tone.checkTools();
            retryTimer.restart();
        }
    }

    Process {
        id: probe
        stdout: StdioCollector {
            id: probeOut
        }
        stderr: StdioCollector {
            id: probeErr
        }
        onExited: function(code) {
            if (code === 0) {
                var recovered = tone.toolsChecked && !tone.toolsOk;
                tone.toolsChecked = true;
                tone.toolsOk = true;
                tone.toolError = "";
                retryTimer.stop();
                if (recovered) tone.report("tool probe recovered: " + probeOut.text.trim());
                tone.sampleScreens();
                return;
            }
            var reason = probeErr.text.trim() || probeOut.text.trim() || ("tone.sh --check exited " + code);
            tone.toolsDown(reason);
            tone.adoptTones(ToneMap.markAll({}, tone.currentScreenNames(), Date.now()));
            tone.barTone = 0;
            tone.report("tool probe failed: " + reason);
            tone.notifyUnavailable("Auto contrast is off: " + reason + ". The bar uses a solid background.");
        }
    }

    Process {
        id: sampler
        property string pendingName: ""
        stdout: StdioCollector {
            id: samplerOut
        }
        stderr: StdioCollector {
            id: samplerErr
        }
        onExited: function(code) {
            var name = sampler.pendingName;
            tone.sampling = "";
            if (!tone.contrastWanted()) {
                staggerTimer.stop();
                return;
            }

            if (code !== 0) {
                var reason = samplerErr.text.trim() || ("tone.sh exited " + code);
                tone.recordFailure(name, reason);
                if (code === 2 || code === 3) tone.toolsDown(reason);
            } else {
                var reading = ToneMap.parseReading(samplerOut.text);
                if (reading) {
                    tone.adoptTones(ToneMap.record(tone.tones, name, reading.value, reading.spread,
                                                   Date.now(), tone.darkMode));
                    tone.publishDefault();
                } else {
                    tone.recordFailure(name, "tone.sh returned no reading");
                }
            }
            staggerTimer.restart();
        }
    }

    Connections {
        target: Quickshell
        function onScreensChanged() {
            tone.adoptTones(ToneMap.prune(tone.tones, tone.currentScreenNames(), tone.cacheLimit));
            tone.publishDefault();
            if (tone.toolsChecked && !tone.toolsOk && tone.autoContrast && tone.barEnabled) tone.markEveryScreen();
            else resampleTimer.restart();
        }
    }

    Connections {
        target: DisplayService
        function onMonitorPrimaryChanged() { tone.publishDefault(); }
    }

    onBarHChanged: resampleTimer.restart()
    onDarkModeChanged: resampleTimer.restart()
    onBarBackgroundModeChanged: {
        if (barBackgroundMode !== "solid") resampleTimer.restart();
    }
    onWallpaperAccentChanged: resampleTimer.restart()
    onWallpaperPathChanged: {
        if (staticWallpaperPath() !== "") sampleScreens(true);
        else resampleTimer.restart();
    }
    onWallpaperVideoChanged: resampleTimer.restart()
    onGlassClientsChanged: resampleTimer.restart()
    onBarEnabledChanged: applyToggle(barEnabled)
    onAutoContrastChanged: applyToggle(autoContrast)

    Component.onCompleted: {
        if (staticWallpaperPath() !== "") sampleScreens();
        else checkTools();
    }
}
