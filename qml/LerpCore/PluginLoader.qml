import QtQuick

// One reusable entry slot. The consuming surface picks the entry URL for its
// kind and may bind the loaded item to the slot size (fill mode).
Item {
    id: root

    property var descriptor: null
    property string entryUrl: root.descriptor ? (root.descriptor.entryUrl || "") : ""
    property bool fillItem: false
    property var host: null
    property var anchorScreen: null
    property string surfaceKind: "bar-widget"
    property string surfaceLocation: ""
    property string surfaceOrientation: "horizontal"
    property string instanceId: ""

    readonly property string pluginId: (root.descriptor && root.descriptor.id) || ""
    readonly property int pluginRev: typeof Plugins !== "undefined" ? Plugins.revisionFor(root.pluginId) : 0
    readonly property bool isUnhealthy: typeof Plugins !== "undefined" && Plugins.isUnhealthy(root.pluginId)
    readonly property bool loadFailed: loader.status === Loader.Error || root.isUnhealthy
    readonly property bool showErrorTile: !!root.descriptor && !root.descriptor.builtin && root.loadFailed
    readonly property bool ready: loader.status === Loader.Ready && !root.isUnhealthy
    visible: !!root.descriptor && (root.ready || root.showErrorTile)
    implicitWidth: root.showErrorTile
        ? errorTile.implicitWidth
        : (loader.item && loader.item.implicitWidth !== undefined ? loader.item.implicitWidth : 0)
    implicitHeight: root.showErrorTile
        ? errorTile.implicitHeight
        : (loader.item && loader.item.implicitHeight !== undefined ? loader.item.implicitHeight : 28)

    property bool _loadErrorLogged: false
    onPluginRevChanged: root._loadErrorLogged = false

    PluginContext {
        id: ctx
        pluginId: root.pluginId
        manifest: root.descriptor ? root.descriptor.manifest : null
        pluginDir: (root.descriptor && root.descriptor.dir) || ""
        _firstParty: root.descriptor ? root.descriptor.trusted === true : false
        host: root.descriptor && root.descriptor.trusted === true ? root.host : null
        _anchorItem: root
        _anchorScreen: root.anchorScreen
        live: root.visible
        surface: ({
            kind: root.surfaceKind,
            location: root.surfaceLocation,
            orientation: root.surfaceOrientation,
            thickness: root.surfaceOrientation === "vertical" ? root.width : root.height,
            screen: "",
            instanceId: root.instanceId
        })
    }

    Loader {
        id: loader
        active: !root.isUnhealthy && root.entryUrl !== ""
        source: typeof Plugins !== "undefined"
            ? Plugins.entryUrlWithRev(root.pluginId, root.entryUrl)
            : root.entryUrl
        onLoaded: {
            if (!item)
                return;
            try {
                item.ctx = ctx;
            } catch (error) {
                console.log("[loader] " + (root.descriptor ? root.descriptor.id : "?") + " cannot take ctx:", error);
            }
            if (root.fillItem) {
                if (item.width !== undefined)
                    item.width = Qt.binding(() => root.width);
                if (item.height !== undefined)
                    item.height = Qt.binding(() => root.height);
            }
        }
        onStatusChanged: {
            if (status === Loader.Error && !root._loadErrorLogged) {
                root._loadErrorLogged = true;
                var pid = root.descriptor ? root.descriptor.id : "?";
                console.log("[loader] " + pid + " failed to load " + root.entryUrl);
                if (typeof Plugins !== "undefined" && Plugins.reportLoadError)
                    Plugins.reportLoadError(pid, root.entryUrl);
            }
        }
    }

    PluginErrorTile {
        id: errorTile
        visible: root.showErrorTile
        anchors.verticalCenter: parent.verticalCenter
        pluginId: root.pluginId
        errorText: (root.descriptor && root.descriptor.error) || "failed to load"
    }
}
