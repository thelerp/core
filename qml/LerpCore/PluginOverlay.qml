import QtQuick
import Quickshell
import Quickshell.Wayland
import "."

PanelWindow {
    id: win

    property var descriptor: null
    property var pendingPayload: ""
    property bool pendingOpen: false
    property bool closing: false
    property bool opening: false
    property bool closeNotified: false

    readonly property bool keepLoaded: !!(descriptor && descriptor.manifest && descriptor.manifest.keepLoaded === true)
    readonly property string logTag: "[overlay]"
    readonly property bool focusOnOpen: true

    visible: false
    color: "transparent"

    screen: DisplayService.primaryScreen()

    anchors {
        left: true
        right: true
        top: true
        bottom: true
    }
    exclusionMode: ExclusionMode.Ignore

    WlrLayershell.namespace: "lerp-plugin-overlay-" + (descriptor ? descriptor.id : "unknown")
    WlrLayershell.layer: WlrLayer.Overlay
    WlrLayershell.keyboardFocus: win.visible ? WlrKeyboardFocus.Exclusive : WlrKeyboardFocus.None

    function notifyOpen(payload) { Plugins.surfaceOpen(win, loader.item, payload); }
    function notifyClose() { Plugins.surfaceClose(win, loader.item); }
    function call(method, arg) { return Plugins.surfaceCall(win, loader.item, method, arg); }

    function open(payload) {
        pendingPayload = payload === undefined ? "" : payload;
        pendingOpen = true;
        win.closeNotified = false;
        visible = true;
        if (loader.item && pendingOpen) {
            pendingOpen = false;
            win.notifyOpen(win.pendingPayload);
        }
    }

    function close() {
        pendingOpen = false;
        pendingPayload = "";
        win.notifyClose();
        visible = false;
    }

    Component.onCompleted: {
        if (descriptor) Plugins.registerOverlay(descriptor.id, win);
    }

    Component.onDestruction: if (descriptor) Plugins.unregisterOverlay(descriptor.id, win)

    onVisibleChanged: if (!win.visible) {
        pendingOpen = false;
        pendingPayload = "";
        if (!win.closeNotified) win.notifyClose();
    }

    PluginContext {
        id: ctx
        pluginId: win.descriptor ? win.descriptor.id : ""
        manifest: win.descriptor ? win.descriptor.manifest : null
        pluginDir: win.descriptor ? (win.descriptor.dir || win.descriptor.pluginDir || "") : ""
        _firstParty: win.descriptor ? win.descriptor.trusted === true : false
        live: win.visible
        surface: ({
            kind: "overlay",
            location: "overlay",
            orientation: "horizontal",
            thickness: win.height,
            screen: win.screen ? String(win.screen.name || "") : "",
            instanceId: ""
        })
    }

    Loader {
        id: loader
        anchors.fill: parent
        active: win.keepLoaded || win.visible
        source: win.descriptor
            ? Plugins.entryUrlWithRev(win.descriptor.id, win.descriptor.overlayEntryUrl || "")
            : ""

        onLoaded: {
            if (!item) return;
            try {
                item.ctx = ctx;
            } catch (e) {
                console.warn(win.logTag, win.descriptor ? win.descriptor.id : "", "cannot take ctx:", e);
            }
            if (item.width !== undefined) item.width = Qt.binding(function() { return win.width; });
            if (item.height !== undefined) item.height = Qt.binding(function() { return win.height; });
            if (win.pendingOpen) {
                win.pendingOpen = false;
                win.notifyOpen(win.pendingPayload);
            }
        }

        onStatusChanged: {
            if (status === Loader.Error) {
                var pid = win.descriptor ? win.descriptor.id : "";
                console.warn(win.logTag, pid, "failed to load:", source);
                if (pid !== "")
                    Plugins.reportLoadError(pid, String(source));
            }
        }
    }
}
