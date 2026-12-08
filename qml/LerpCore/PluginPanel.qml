import QtQuick
import Quickshell
import Quickshell.Wayland
import "."

// Hosts plugin `panel` entries as either a menu-bar popover (default when the
// plugin also provides a `bar-widget`) or a standalone frameless Window.
Scope {
    id: scope

    property var descriptor: null
    property var pendingPayload: ""
    property bool pendingOpen: false
    property bool visible: false
    property bool closing: false
    property bool opening: false
    property bool closeNotified: false
    property var anchorScreen: null
    property real anchorX: -1
    property int _openSeq: 0

    readonly property bool isOpen: scope.visible
    readonly property int wantedWidth: (descriptor && descriptor.manifest && descriptor.manifest.panel && descriptor.manifest.panel.width) || 420
    readonly property int wantedHeight: (descriptor && descriptor.manifest && descriptor.manifest.panel && descriptor.manifest.panel.height) || 320
    readonly property bool keepLoaded: !!(descriptor && descriptor.manifest && descriptor.manifest.keepLoaded === true)
    readonly property bool isPopover: {
        var m = descriptor ? descriptor.manifest : null;
        var p = m && m.panel ? m.panel : null;
        if (p && p.style === "window")
            return false;
        if (p && (p.style === "popover" || p.popover === true))
            return true;
        var kinds = m && Array.isArray(m.kinds) ? m.kinds : [];
        return kinds.indexOf("bar-widget") >= 0;
    }
    readonly property int barTop: ((Settings.bar && Settings.bar.barHeight) ? Settings.bar.barHeight : 28) + 6
    readonly property int edgeMargin: 10
    readonly property var activeScreen: scope.anchorScreen || DisplayService.primaryScreen()
    readonly property int screenWidth: (popoverWinLoader.item && popoverWinLoader.item.width > 0) ? popoverWinLoader.item.width : (scope.activeScreen ? scope.activeScreen.width : 1920)
    readonly property int screenHeight: (popoverWinLoader.item && popoverWinLoader.item.height > 0) ? popoverWinLoader.item.height : (scope.activeScreen ? scope.activeScreen.height : 1080)
    readonly property int popoverHeight: Math.max(160, Math.min(scope.wantedHeight, scope.screenHeight - scope.barTop - scope.edgeMargin))
    readonly property int popoverX: {
        var maxX = Math.max(scope.edgeMargin, scope.screenWidth - scope.wantedWidth - scope.edgeMargin);
        if (scope.anchorX >= 0) {
            var centered = Math.round(scope.anchorX - scope.wantedWidth / 2);
            return Math.max(scope.edgeMargin, Math.min(maxX, centered));
        }
        return maxX;
    }
    readonly property string logTag: "[panel]"
    readonly property var activeLoader: {
        var w = scope.isPopover ? popoverWinLoader.item : floatWinLoader.item;
        return w ? w.entryLoader : null;
    }

    function notifyOpen(payload, entry) {
        var target = entry !== undefined ? entry : (scope.activeLoader ? scope.activeLoader.item : null);
        Plugins.surfaceOpen(scope, target, payload);
    }
    function notifyClose() { Plugins.surfaceClose(scope, scope.activeLoader ? scope.activeLoader.item : null); }
    function call(method, arg) { return Plugins.surfaceCall(scope, scope.activeLoader ? scope.activeLoader.item : null, method, arg); }

    function applyAnchor(anchor) {
        if (anchor && typeof anchor === "object") {
            if (anchor.screen)
                scope.anchorScreen = anchor.screen;
            if (typeof anchor.x === "number" && isFinite(anchor.x))
                scope.anchorX = anchor.x;
        }
    }

    function open(payload, anchor) {
        scope._openSeq++;
        scope.applyAnchor(anchor);
        pendingPayload = payload === undefined ? "" : payload;
        pendingOpen = true;
        scope.closeNotified = false;
        if (scope.isPopover) {
            scope.visible = true;
            if (scope.activeLoader && scope.activeLoader.item && pendingOpen) {
                pendingOpen = false;
                scope.notifyOpen(pendingPayload);
            }
            if (popoverWinLoader.item) popoverWinLoader.item.focusBox();
        } else {
            scope.visible = true;
            var fw = floatWinLoader.item;
            if (fw) {
                fw.width = scope.wantedWidth;
                fw.height = scope.wantedHeight;
                sizeTimer.restart();
                fw.raise();
                fw.requestActivate();
            }
            if (scope.activeLoader && scope.activeLoader.item && pendingOpen) {
                pendingOpen = false;
                scope.notifyOpen(pendingPayload);
            }
        }
    }

    function toggle(payload, anchor) {
        if (scope.visible)
            scope.closePanel();
        else
            scope.open(payload, anchor);
    }

    function closePanel() {
        pendingOpen = false;
        pendingPayload = "";
        scope.notifyClose();
        scope.visible = false;
    }

    Component.onCompleted: {
        if (descriptor) Plugins.registerPanel(descriptor.id, scope);
    }

    Component.onDestruction: {
        if (descriptor) Plugins.unregisterPanel(descriptor.id, scope);
    }

    Timer {
        id: sizeTimer
        interval: 80
        onTriggered: {
            if (floatWinLoader.item) {
                floatWinLoader.item.width = scope.wantedWidth;
                floatWinLoader.item.height = scope.wantedHeight;
            }
        }
    }

    PluginContext {
        id: ctx
        pluginId: scope.descriptor ? scope.descriptor.id : ""
        manifest: scope.descriptor ? scope.descriptor.manifest : null
        pluginDir: scope.descriptor ? (scope.descriptor.dir || scope.descriptor.pluginDir || "") : ""
        _firstParty: scope.descriptor ? scope.descriptor.trusted === true : false
        live: scope.visible
        surface: ({
            kind: "panel",
            location: scope.isPopover ? "popover" : "floating",
            orientation: "horizontal",
            thickness: scope.isPopover ? scope.popoverHeight : scope.wantedHeight,
            screen: scope.activeScreen ? String(scope.activeScreen.name || "") : "",
            instanceId: ""
        })
    }

    function attachEntry(item, box) {
        if (!item) return;
        try {
            item.ctx = ctx;
        } catch (e) {
            console.warn(scope.logTag, scope.descriptor ? scope.descriptor.id : "", "cannot take ctx:", e);
        }
        if (item.width !== undefined) item.width = Qt.binding(function() { return box.width; });
        if (item.height !== undefined) item.height = Qt.binding(function() { return box.height; });
        if (scope.pendingOpen) {
            scope.pendingOpen = false;
            scope.notifyOpen(scope.pendingPayload, item);
        }
    }

    function reportLoadStatus(status, source) {
        if (status !== Loader.Error) return;
        var pid = scope.descriptor ? scope.descriptor.id : "";
        console.warn(scope.logTag, pid, "failed to load:", source);
        if (pid !== "" && typeof Plugins !== "undefined" && Plugins.reportLoadError)
            Plugins.reportLoadError(pid, String(source));
    }

    // Anchored menu-bar popover host.
    Variants {
        model: (scope.isPopover && scope.visible) ? Quickshell.screens : []

        PanelWindow {
            required property var modelData
            screen: modelData
            anchors { left: true; right: true; top: true; bottom: true }
            color: "transparent"
            visible: true
            exclusionMode: ExclusionMode.Ignore
            exclusiveZone: 0
            WlrLayershell.namespace: "lerp-plugin-panel-dismiss"
            WlrLayershell.layer: WlrLayer.Top
            WlrLayershell.keyboardFocus: WlrKeyboardFocus.None

            MouseArea {
                anchors.fill: parent
                acceptedButtons: Qt.AllButtons
                onPressed: scope.closePanel()
            }
        }
    }

    LazyLoader {
        id: popoverWinLoader
        active: scope.isPopover && (scope.keepLoaded || scope.visible)

        PanelWindow {
            id: popoverWin
            readonly property alias entryLoader: popoverLoader
            function focusBox() { popoverBox.forceActiveFocus(); }
            Component.onCompleted: if (scope.visible) popoverBox.forceActiveFocus()

            screen: scope.activeScreen
            anchors { left: true; right: true; top: true; bottom: true }
            color: "transparent"
            visible: scope.isPopover && scope.visible
            exclusionMode: ExclusionMode.Ignore
            exclusiveZone: 0
            WlrLayershell.namespace: "lerp-plugin-panel-" + (scope.descriptor ? scope.descriptor.id : "unknown")
            WlrLayershell.layer: WlrLayer.Overlay
            WlrLayershell.keyboardFocus: (scope.isPopover && scope.visible) ? WlrKeyboardFocus.Exclusive : WlrKeyboardFocus.None

            mask: Region { item: (scope.isPopover && scope.visible) ? popoverBox : null }

            FocusScope {
                id: popoverBox
                x: scope.popoverX
                y: scope.barTop
                width: scope.wantedWidth
                height: scope.popoverHeight
                focus: scope.isPopover && scope.visible
                Keys.onEscapePressed: scope.closePanel()

                Loader {
                    id: popoverLoader
                    anchors.fill: parent
                    focus: true
                    active: scope.isPopover && (scope.keepLoaded || scope.visible)
                    source: scope.descriptor
                        ? Plugins.entryUrlWithRev(scope.descriptor.id, scope.descriptor.panelEntryUrl || "")
                        : ""
                    onLoaded: scope.attachEntry(item, popoverBox)
                    onStatusChanged: scope.reportLoadStatus(status, source)
                }
            }
        }
    }

    // Standalone floating window host.
    LazyLoader {
        id: floatWinLoader
        active: !scope.isPopover && (scope.keepLoaded || scope.visible)

        Window {
            id: floatWin
            readonly property alias entryLoader: windowLoader
            Component.onCompleted: {
                if (scope.visible) {
                    width = scope.wantedWidth;
                    height = scope.wantedHeight;
                    sizeTimer.restart();
                    raise();
                    requestActivate();
                }
            }

            title: scope.descriptor ? scope.descriptor.name : "Plugin panel"
            visible: !scope.isPopover && scope.visible
            width: scope.wantedWidth
            height: scope.wantedHeight
            minimumWidth: scope.wantedWidth
            maximumWidth: scope.wantedWidth
            minimumHeight: scope.wantedHeight
            maximumHeight: scope.wantedHeight
            color: "transparent"
            flags: Qt.Window | Qt.FramelessWindowHint

            onClosing: {
                scope.pendingOpen = false;
                scope.pendingPayload = "";
                if (!scope.closeNotified) scope.notifyClose();
                var seq = scope._openSeq;
                Qt.callLater(function() {
                    if (scope._openSeq === seq) scope.visible = false;
                });
            }

            onVisibleChanged: {
                if (!floatWin.visible && !scope.isPopover && scope.visible) {
                    scope.pendingOpen = false;
                    scope.pendingPayload = "";
                    if (!scope.closeNotified) scope.notifyClose();
                    var seq = scope._openSeq;
                    Qt.callLater(function() {
                        if (scope._openSeq === seq) scope.visible = false;
                    });
                }
            }

            Loader {
                id: windowLoader
                anchors.fill: parent
                active: !scope.isPopover && (scope.keepLoaded || scope.visible)
                source: scope.descriptor
                    ? Plugins.entryUrlWithRev(scope.descriptor.id, scope.descriptor.panelEntryUrl || "")
                    : ""
                onLoaded: scope.attachEntry(item, floatWin)
                onStatusChanged: scope.reportLoadStatus(status, source)
            }
        }
    }
}
