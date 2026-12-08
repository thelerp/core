import QtQuick
import Quickshell
import Quickshell.Wayland
import UI
import "."

Scope {
    id: scope

    property var descriptor: null
    property var pendingPayload: ""
    property bool pendingOpen: false
    property var rows: []
    property bool visible: false
    property real menuX: 0
    property real menuY: 0

    readonly property int menuWidth: 264
    readonly property int edgeMargin: Theme.space.sm
    readonly property int defaultTop: ((Settings.bar && Settings.bar.barHeight) ? Settings.bar.barHeight : 28) + Theme.space.xs + 2
    readonly property var activeScreen: DisplayService.primaryScreen()
    readonly property int screenWidth: (menuWinLoader.item && menuWinLoader.item.width > 0) ? menuWinLoader.item.width : (scope.activeScreen ? scope.activeScreen.width : 1920)
    readonly property int screenHeight: (menuWinLoader.item && menuWinLoader.item.height > 0) ? menuWinLoader.item.height : (scope.activeScreen ? scope.activeScreen.height : 1080)
    readonly property bool isOpen: scope.visible
    readonly property bool keepLoaded: !!(descriptor && descriptor.manifest && descriptor.manifest.keepLoaded === true)
    readonly property string logTag: "[plugin menu]"

    function call(method, arg) { return Plugins.surfaceCall(scope, loader.item, method, arg); }

    function refreshRows() {
        scope.rows = [];
        var entry = loader.item;
        if (!entry || typeof entry.menu !== "function") return;
        try {
            var r = entry.menu();
            if (scope.visible) scope.rows = Array.isArray(r) ? r : [];
        } catch (e) {
            console.warn(scope.logTag, scope.descriptor ? scope.descriptor.id : "", "menu() failed:", e);
        }
    }

    function open(payload) {
        pendingPayload = payload === undefined ? "" : payload;
        pendingOpen = true;
        visible = true;
        if (loader.item && scope.pendingOpen) scope.applyOpen();
    }

    function applyOpen() {
        if (!loader.item) return;
        scope.refreshRows();
        if (!scope.visible || !scope.pendingOpen) { scope.pendingOpen = false; return; }
        var pos = null;
        if (pendingPayload && typeof pendingPayload === "object") {
            pos = pendingPayload;
        } else if (typeof pendingPayload === "string" && pendingPayload.length > 0) {
            try { pos = JSON.parse(pendingPayload); } catch (e) {}
        }
        var maxX = Math.max(edgeMargin, screenWidth - menuWidth - edgeMargin);
        var maxY = Math.max(0, screenHeight - 48);
        var px = (pos && typeof pos.x === "number" && isFinite(pos.x)) ? pos.x : maxX;
        var py = (pos && typeof pos.y === "number" && isFinite(pos.y)) ? pos.y : defaultTop;
        scope.menuX = Math.max(edgeMargin, Math.min(maxX, Math.round(px)));
        scope.menuY = Math.max(0, Math.min(maxY, Math.round(py)));
        pendingOpen = false;
        visible = true;
        if (menuWinLoader.item) menuWinLoader.item.focusMenu();
    }

    function close() {
        pendingOpen = false;
        pendingPayload = "";
        visible = false;
        rows = [];
    }

    function runRow(index) {
        if (index < 0 || index >= rows.length) return;
        var row = rows[index];
        if (!row || row.separator === true || row.enabled === false) return;
        if (typeof row.run === "function") {
            try { row.run(); } catch (e) {
                console.warn(scope.logTag, scope.descriptor ? scope.descriptor.id : "", "row.run() failed:", e);
            }
        }
        scope.close();
    }

    Component.onCompleted: {
        if (descriptor) Plugins.registerMenu(descriptor.id, scope);
    }

    Component.onDestruction: if (descriptor) Plugins.unregisterMenu(descriptor.id, scope)

    PluginContext {
        id: ctx
        pluginId: scope.descriptor ? scope.descriptor.id : ""
        manifest: scope.descriptor ? scope.descriptor.manifest : null
        pluginDir: scope.descriptor ? (scope.descriptor.dir || scope.descriptor.pluginDir || "") : ""
        _firstParty: scope.descriptor ? scope.descriptor.trusted === true : false
        live: scope.visible
        surface: ({
            kind: "menu",
            location: "overlay",
            orientation: "vertical",
            thickness: scope.menuWidth,
            screen: scope.activeScreen ? String(scope.activeScreen.name || "") : "",
            instanceId: ""
        })
    }

    Loader {
        id: loader
        visible: false
        active: scope.keepLoaded || scope.visible
        source: scope.descriptor
            ? Plugins.entryUrlWithRev(scope.descriptor.id, scope.descriptor.menuEntryUrl || "")
            : ""

        onLoaded: {
            if (!item) return;
            try {
                item.ctx = ctx;
            } catch (e) {
                console.warn(scope.logTag, scope.descriptor ? scope.descriptor.id : "", "cannot take ctx:", e);
            }
            if (scope.pendingOpen && scope.visible) scope.applyOpen();
        }

        onStatusChanged: {
            if (status === Loader.Error) {
                var pid = scope.descriptor ? scope.descriptor.id : "";
                console.warn(scope.logTag, pid, "failed to load:", source);
                if (pid !== "")
                    Plugins.reportLoadError(pid, String(source));
            }
        }
    }

    Variants {
        model: scope.visible ? Quickshell.screens : []

        PanelWindow {
            required property var modelData
            screen: modelData
            anchors { left: true; right: true; top: true; bottom: true }
            color: "transparent"
            visible: true
            exclusionMode: ExclusionMode.Ignore
            exclusiveZone: 0
            WlrLayershell.namespace: "lerp-plugin-dismiss"
            WlrLayershell.layer: WlrLayer.Top
            WlrLayershell.keyboardFocus: WlrKeyboardFocus.None

            MouseArea {
                anchors.fill: parent
                acceptedButtons: Qt.AllButtons
                onPressed: scope.close()
            }
        }
    }

    LazyLoader {
        id: menuWinLoader
        active: scope.visible

        PanelWindow {
            id: win
            function focusMenu() { menuCard.forceActiveFocus(); }

            visible: true
            color: "transparent"
            screen: DisplayService.primaryScreen()

            anchors {
                left: true
                right: true
                top: true
                bottom: true
            }
            exclusionMode: ExclusionMode.Ignore

            WlrLayershell.namespace: "lerp-plugin-menu-" + (scope.descriptor ? scope.descriptor.id : "unknown")
            WlrLayershell.layer: WlrLayer.Overlay
            WlrLayershell.keyboardFocus: WlrKeyboardFocus.Exclusive

            mask: Region { item: menuCard }

            MouseArea {
                x: menuCard.x
                y: menuCard.y
                width: menuCard.width
                height: menuCard.height
                acceptedButtons: Qt.AllButtons
            }

            Card {
                id: menuCard
                x: scope.menuX
                y: scope.menuY
                width: scope.menuWidth
                padding: 6
                spacing: 0
                radius: Theme.radius.md
                focus: true
                Component.onCompleted: if (scope.visible) forceActiveFocus()
                Keys.onEscapePressed: scope.close()
                Accessible.role: Accessible.Menu

                Repeater {
                    model: scope.rows

                    delegate: Item {
                        id: rowItem
                        required property var modelData
                        required property int index

                        readonly property bool isSep: !!(modelData && modelData.separator === true)
                        readonly property bool rowEnabled: !(modelData && modelData.enabled === false)
                        readonly property bool hasSub: !!(modelData && modelData.subtitle && String(modelData.subtitle).length > 0)
                        readonly property bool hasIcon: !!(modelData && modelData.icon && String(modelData.icon).length > 0)
                        readonly property bool isChecked: !!(modelData && modelData.checked === true)
                        readonly property string rowLabel: (modelData && (modelData.label || modelData.title)) ? String(modelData.label || modelData.title) : ""

                        width: parent ? parent.width : scope.menuWidth - 12
                        height: isSep ? 9 : (hasSub ? 38 : 28)
                        opacity: isSep ? 1 : (rowEnabled ? 1 : 0.5)

                        Accessible.role: isSep ? Accessible.Separator : Accessible.MenuItem
                        Accessible.name: isSep ? "" : rowLabel
                        Accessible.checked: !isSep && isChecked

                        Rectangle {
                            visible: rowItem.isSep
                            anchors.verticalCenter: parent.verticalCenter
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.leftMargin: 6
                            anchors.rightMargin: 6
                            height: 1
                            color: Theme.colors.sep
                        }

                        Rectangle {
                            visible: !rowItem.isSep && rowItem.rowEnabled && rowMouse.containsMouse
                            anchors.fill: parent
                            radius: Theme.radius.sm || 6
                            color: Theme.colors.hover
                        }

                        Icon {
                            visible: !rowItem.isSep && rowItem.hasIcon
                            x: 8
                            anchors.verticalCenter: parent.verticalCenter
                            width: 16
                            height: 16
                            name: rowItem.hasIcon ? String(rowItem.modelData.icon) : ""
                        }

                        Column {
                            visible: !rowItem.isSep
                            anchors.verticalCenter: parent.verticalCenter
                            anchors.left: parent.left
                            anchors.right: checkMark.visible ? checkMark.left : parent.right
                            anchors.leftMargin: rowItem.hasIcon ? 30 : 8
                            anchors.rightMargin: 8
                            spacing: 1

                            Label {
                                width: parent.width
                                text: rowItem.rowLabel
                                elide: Text.ElideRight
                            }

                            Label {
                                visible: rowItem.hasSub
                                width: parent.width
                                text: rowItem.hasSub ? String(rowItem.modelData.subtitle) : ""
                                elide: Text.ElideRight
                                font.pixelSize: 11
                                opacity: 0.65
                            }
                        }

                        Label {
                            id: checkMark
                            visible: !rowItem.isSep && rowItem.isChecked
                            anchors.verticalCenter: parent.verticalCenter
                            anchors.right: parent.right
                            anchors.rightMargin: 8
                            text: "\u2713"
                            color: Theme.accent
                        }

                        MouseArea {
                            id: rowMouse
                            visible: !rowItem.isSep
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: rowItem.rowEnabled ? Qt.PointingHandCursor : Qt.ArrowCursor
                            onClicked: scope.runRow(rowItem.index)
                        }
                    }
                }

                Label {
                    visible: scope.rows.length === 0
                    width: parent ? parent.width : scope.menuWidth - 12
                    text: "No menu items"
                    horizontalAlignment: Text.AlignHCenter
                    font.pixelSize: 12
                    opacity: 0.65
                }
            }
        }
    }
}
