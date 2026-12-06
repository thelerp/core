import QtQuick
import Quickshell
import Quickshell.Wayland
import UI
import "."

PanelWindow {
    id: win

    property var descriptor: null
    property var pendingPayload: ""
    property bool pendingOpen: false
    property var rows: []

    readonly property int menuWidth: 264
    readonly property int edgeMargin: Theme.space.sm
    readonly property int defaultTop: ((Settings.bar && Settings.bar.barHeight) ? Settings.bar.barHeight : 28) + Theme.space.xs + 2
    readonly property int screenWidth: win.width > 0 ? win.width : (win.screen ? win.screen.width : 1920)
    readonly property int screenHeight: win.height > 0 ? win.height : (win.screen ? win.screen.height : 1080)
    readonly property bool isOpen: win.visible
    readonly property bool keepLoaded: !!(descriptor && descriptor.manifest && descriptor.manifest.keepLoaded === true)
    readonly property string logTag: "[plugin menu]"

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

    WlrLayershell.namespace: "lerp-plugin-menu-" + (descriptor ? descriptor.id : "unknown")
    WlrLayershell.layer: WlrLayer.Overlay
    WlrLayershell.keyboardFocus: win.visible ? WlrKeyboardFocus.Exclusive : WlrKeyboardFocus.None

    mask: Region { item: win.visible ? menuCard : null }

    function call(method, arg) { return Plugins.surfaceCall(win, loader.item, method, arg); }

    function refreshRows() {
        win.rows = [];
        var entry = loader.item;
        if (!entry || typeof entry.menu !== "function") return;
        try {
            var r = entry.menu();
            if (win.visible) win.rows = Array.isArray(r) ? r : [];
        } catch (e) {
            console.warn(win.logTag, win.descriptor ? win.descriptor.id : "", "menu() failed:", e);
        }
    }

    function open(payload) {
        pendingPayload = payload === undefined ? "" : payload;
        pendingOpen = true;
        visible = true;
        if (loader.item && win.pendingOpen) win.applyOpen();
    }

    function applyOpen() {
        if (!loader.item) return;
        win.refreshRows();
        if (!win.visible || !win.pendingOpen) { win.pendingOpen = false; return; }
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
        menuCard.x = Math.max(edgeMargin, Math.min(maxX, Math.round(px)));
        menuCard.y = Math.max(0, Math.min(maxY, Math.round(py)));
        pendingOpen = false;
        visible = true;
        menuCard.forceActiveFocus();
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
                console.warn(win.logTag, win.descriptor ? win.descriptor.id : "", "row.run() failed:", e);
            }
        }
        win.close();
    }

    Component.onCompleted: {
        if (descriptor) Plugins.registerMenu(descriptor.id, win);
    }

    Component.onDestruction: if (descriptor) Plugins.unregisterMenu(descriptor.id, win)

    PluginContext {
        id: ctx
        pluginId: win.descriptor ? win.descriptor.id : ""
        manifest: win.descriptor ? win.descriptor.manifest : null
        pluginDir: win.descriptor ? (win.descriptor.dir || win.descriptor.pluginDir || "") : ""
        _firstParty: win.descriptor ? win.descriptor.trusted === true : false
        live: win.visible
        surface: ({
            kind: "menu",
            location: "overlay",
            orientation: "vertical",
            thickness: win.menuWidth,
            screen: win.screen ? String(win.screen.name || "") : "",
            instanceId: ""
        })
    }

    Loader {
        id: loader
        visible: false
        active: win.keepLoaded || win.visible
        source: win.descriptor
            ? Plugins.entryUrlWithRev(win.descriptor.id, win.descriptor.menuEntryUrl || "")
            : ""

        onLoaded: {
            if (!item) return;
            try {
                item.ctx = ctx;
            } catch (e) {
                console.warn(win.logTag, win.descriptor ? win.descriptor.id : "", "cannot take ctx:", e);
            }
            if (win.pendingOpen && win.visible) win.applyOpen();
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

    PanelWindow {
        screen: win.screen
        anchors { left: true; right: true; top: true; bottom: true }
        color: "transparent"
        visible: win.visible
        exclusionMode: ExclusionMode.Ignore
        exclusiveZone: 0
        WlrLayershell.namespace: "lerp-plugin-dismiss"
        WlrLayershell.layer: WlrLayer.Top
        WlrLayershell.keyboardFocus: WlrKeyboardFocus.None

        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.AllButtons
            onPressed: win.close()
        }
    }

    MouseArea {
        x: menuCard.x
        y: menuCard.y
        width: menuCard.width
        height: menuCard.height
        acceptedButtons: Qt.AllButtons
    }

    Card {
        id: menuCard
        width: win.menuWidth
        padding: 6
        spacing: 0
        radius: Theme.radius.md
        focus: true
        Keys.onEscapePressed: win.close()
        Accessible.role: Accessible.Menu

        Repeater {
            model: win.rows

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

                width: parent ? parent.width : win.menuWidth - 12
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
                    onClicked: win.runRow(rowItem.index)
                }
            }
        }

        Label {
            visible: win.rows.length === 0
            width: parent ? parent.width : win.menuWidth - 12
            text: "No menu items"
            horizontalAlignment: Text.AlignHCenter
            font.pixelSize: 12
            opacity: 0.65
        }
    }
}
