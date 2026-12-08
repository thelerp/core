pragma Singleton
import QtQuick

QtObject {
    id: root

    property string fallbackId: "mac"
    property string variantsBaseUrl: ""
    readonly property string id: (Settings.appearance && Settings.appearance.variant) ? String(Settings.appearance.variant) : root.fallbackId
    readonly property bool mac: root.id === "mac"
    readonly property bool lerp: root.id === "lerp"

    property var pack: null
    property Component packComponent: null
    property string packId: ""
    property string loadError: ""
    readonly property bool fellBack: root.packId !== "" && root.packId !== root.id

    readonly property bool designPending: root.pack ? root.pack.designPending === true : root.lerp
    readonly property string name: (root.pack && root.pack.name) ? String(root.pack.name) : (root.id.length > 0 ? root.id.charAt(0).toUpperCase() + root.id.slice(1) : "")

    readonly property var tokens: (root.pack && root.pack.tokens) ? root.pack.tokens : ({})
    readonly property var chrome: root.tokens.chrome || ({})
    readonly property var defaults: root.tokens.defaults || ({})
    readonly property var surfaces: (root.pack && root.pack.surfaces) ? root.pack.surfaces : ({})

    function token(key, fallback) {
        var v = root.tokens[key];
        return v === undefined ? fallback : v;
    }

    function packUrl(variantId) {
        return root.variantsBaseUrl !== "" ? (root.variantsBaseUrl + "/" + variantId + "/Variant.qml") : Qt.resolvedUrl("../variants/" + variantId + "/Variant.qml");
    }

    function loadPack() {
        var wanted = root.id;
        var loadedId = wanted;
        var component = Qt.createComponent(root.packUrl(wanted));
        if (!component || component.status === Component.Error) {
            if (component) component.destroy();
            if (wanted === root.fallbackId) {
                root.loadError = "no variant pack for " + wanted;
                return;
            }
            loadedId = root.fallbackId;
            component = Qt.createComponent(root.packUrl(loadedId));
            if (!component || component.status === Component.Error) {
                if (component) component.destroy();
                root.loadError = "no variant pack for " + wanted + " or " + loadedId;
                return;
            }
        }
        // Instantiate first so a failed swap keeps the mounted pack intact.
        var object = component.createObject(root);
        if (!object) {
            component.destroy();
            root.loadError = "variant pack failed to instantiate: " + loadedId;
            return;
        }
        // Destroy the old Component too; dropping only the object leaks one per switch.
        if (root.pack) root.pack.destroy();
        if (root.packComponent) root.packComponent.destroy();
        root.packComponent = component;
        root.pack = object;
        root.packId = loadedId;
        root.loadError = "";
    }

    onIdChanged: root.loadPack()
    onFallbackIdChanged: root.loadPack()
    onVariantsBaseUrlChanged: root.loadPack()
    Component.onCompleted: root.loadPack()
}
