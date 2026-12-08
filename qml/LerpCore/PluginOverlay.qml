import QtQuick
import Quickshell
import Quickshell.Hyprland
import Quickshell.Wayland
import "."

Scope {
    id: scope

    property var descriptor: null
    property var pendingPayload: ""
    property bool pendingOpen: false
    property bool closing: false
    property bool opening: false
    property bool closeNotified: false
    property bool visible: false

    property string latchedScreenName: ""

    readonly property bool keepLoaded: !!(descriptor && descriptor.manifest && descriptor.manifest.keepLoaded === true)
    readonly property string logTag: "[overlay]"
    readonly property bool focusOnOpen: true
    readonly property var activeScreen: {
        var screens = Quickshell.screens || [];
        if (scope.latchedScreenName !== "") {
            for (var i = 0; i < screens.length; i++) {
                if (screens[i] && screens[i].name === scope.latchedScreenName)
                    return screens[i];
            }
        }
        var fm = Hyprland.focusedMonitor;
        if (fm && fm.name) {
            for (var j = 0; j < screens.length; j++) {
                if (screens[j] && screens[j].name === fm.name)
                    return screens[j];
            }
        }
        return DisplayService.primaryScreen();
    }
    readonly property var entryItem: (overlayWinLoader.item && overlayWinLoader.item.entryLoader) ? overlayWinLoader.item.entryLoader.item : null

    function notifyOpen(payload, entry) {
        var target = entry !== undefined ? entry : scope.entryItem;
        Plugins.surfaceOpen(scope, target, payload);
    }
    function notifyClose() { Plugins.surfaceClose(scope, scope.entryItem); }
    function call(method, arg) { return Plugins.surfaceCall(scope, scope.entryItem, method, arg); }

    function open(payload) {
        var fm = Hyprland.focusedMonitor;
        latchedScreenName = (fm && fm.name) ? String(fm.name) : "";
        pendingPayload = payload === undefined ? "" : payload;
        pendingOpen = true;
        scope.closeNotified = false;
        visible = true;
        if (overlayWinLoader.item && overlayWinLoader.item.entryLoader
                && overlayWinLoader.item.entryLoader.status === Loader.Error) {
            scope.close();
            return;
        }
        if (scope.entryItem && pendingOpen) {
            pendingOpen = false;
            scope.notifyOpen(scope.pendingPayload);
        }
        if (overlayWinLoader.item) overlayWinLoader.item.focusOverlay();
    }

    function close() {
        pendingOpen = false;
        pendingPayload = "";
        latchedScreenName = "";
        scope.notifyClose();
        visible = false;
    }

    Component.onCompleted: {
        if (descriptor) Plugins.registerOverlay(descriptor.id, scope);
    }

    Component.onDestruction: if (descriptor) Plugins.unregisterOverlay(descriptor.id, scope)

    onVisibleChanged: if (!scope.visible) {
        pendingOpen = false;
        pendingPayload = "";
        latchedScreenName = "";
        if (!scope.closeNotified) scope.notifyClose();
    }

    PluginContext {
        id: ctx
        pluginId: scope.descriptor ? scope.descriptor.id : ""
        manifest: scope.descriptor ? scope.descriptor.manifest : null
        pluginDir: scope.descriptor ? (scope.descriptor.dir || scope.descriptor.pluginDir || "") : ""
        _firstParty: scope.descriptor ? scope.descriptor.trusted === true : false
        live: scope.visible
        surface: ({
            kind: "overlay",
            location: "overlay",
            orientation: "horizontal",
            thickness: overlayWinLoader.item ? overlayWinLoader.item.height : (scope.activeScreen ? scope.activeScreen.height : 1080),
            screen: scope.activeScreen ? String(scope.activeScreen.name || "") : "",
            instanceId: ""
        })
    }

    LazyLoader {
        id: overlayWinLoader
        active: scope.keepLoaded || scope.visible

        PanelWindow {
            id: win
            readonly property alias entryLoader: loader
            function focusOverlay() { overlayFocus.forceActiveFocus(); }

            visible: scope.visible
            color: "transparent"

            screen: scope.activeScreen

            anchors {
                left: true
                right: true
                top: true
                bottom: true
            }
            exclusionMode: ExclusionMode.Ignore

            WlrLayershell.namespace: "lerp-plugin-overlay-" + (scope.descriptor ? scope.descriptor.id : "unknown")
            WlrLayershell.layer: WlrLayer.Overlay
            WlrLayershell.keyboardFocus: (scope.visible && loader.status !== Loader.Error) ? WlrKeyboardFocus.Exclusive : WlrKeyboardFocus.None

            FocusScope {
                id: overlayFocus
                anchors.fill: parent
                focus: scope.visible
                Component.onCompleted: if (scope.visible) forceActiveFocus()
                Keys.onEscapePressed: scope.close()

                Loader {
                    id: loader
                    anchors.fill: parent
                    focus: true
                    active: scope.keepLoaded || scope.visible
                    source: scope.descriptor
                        ? Plugins.entryUrlWithRev(scope.descriptor.id, scope.descriptor.overlayEntryUrl || "")
                        : ""

                    onLoaded: {
                        if (!item) return;
                        try {
                            item.ctx = ctx;
                        } catch (e) {
                            console.warn(scope.logTag, scope.descriptor ? scope.descriptor.id : "", "cannot take ctx:", e);
                        }
                        if (item.width !== undefined) item.width = Qt.binding(function() { return win.width; });
                        if (item.height !== undefined) item.height = Qt.binding(function() { return win.height; });
                        if (scope.pendingOpen) {
                            scope.pendingOpen = false;
                            scope.notifyOpen(scope.pendingPayload, item);
                        }
                        if (scope.visible && !overlayFocus.activeFocus)
                            overlayFocus.forceActiveFocus();
                    }

                    onStatusChanged: {
                        if (status === Loader.Error) {
                            var pid = scope.descriptor ? scope.descriptor.id : "";
                            console.warn(scope.logTag, pid, "failed to load:", source);
                            if (pid !== "")
                                Plugins.reportLoadError(pid, String(source));
                            if (scope.visible)
                                Qt.callLater(scope.close);
                        }
                    }
                }
            }
        }
    }
}
