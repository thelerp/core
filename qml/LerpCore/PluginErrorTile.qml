import QtQuick

// Clickable bar indicator shown when a user plugin fails to load or is paused.
Rectangle {
    id: tile

    property string pluginId: ""
    property string errorText: ""

    implicitWidth: row.implicitWidth + 12
    implicitHeight: 22
    radius: 6
    color: "#33FF453A"
    border.width: 1
    border.color: "#88FF453A"

    Accessible.role: Accessible.StaticText
    Accessible.name: pluginId + ": " + (errorText || "plugin error")

    Row {
        id: row
        anchors.centerIn: parent
        spacing: 4

        Text {
            text: "!"
            color: "#FF6961"
            font.pixelSize: 11
            font.weight: Font.Bold
            anchors.verticalCenter: parent.verticalCenter
        }

        Text {
            text: {
                var parts = String(tile.pluginId || "plugin").split(".");
                return parts[parts.length - 1] || "plugin";
            }
            color: "#FFD1CE"
            font.pixelSize: 11
            anchors.verticalCenter: parent.verticalCenter
        }
    }

    MouseArea {
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: {
            if (typeof Plugins !== "undefined" && tile.pluginId !== "")
                Plugins.reloadPlugin(tile.pluginId);
        }
    }
}
