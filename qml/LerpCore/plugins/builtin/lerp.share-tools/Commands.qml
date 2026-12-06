import QtQuick
import LerpCore

Item {
    id: entry
    property var ctx: null

    function commands() {
        return [
            { id: "region", title: "Share a screen region", subtitle: "Select an area and copy it as a PNG", icon: "photo",
              run: () => AppHelpers.runTool("lerp-share", ["screenshot", "region"]) },
            { id: "window", title: "Share the focused window", subtitle: "Copy a PNG of the active window", icon: "photo",
              run: () => AppHelpers.runTool("lerp-share", ["screenshot", "window"]) },
            { id: "screen", title: "Share the whole screen", subtitle: "Copy a PNG of the current output", icon: "monitor",
              run: () => AppHelpers.runTool("lerp-share", ["screenshot", "screen"]) },
            { id: "ocr", title: "Extract text from screen (OCR)", subtitle: "Select a region and copy recognized text", icon: "text",
              run: () => AppHelpers.runTool("lerp-capture", ["ocr"]) },
            { id: "color", title: "Pick color from screen", subtitle: "Sample a pixel and copy its hex code", icon: "eyedropper",
              run: () => AppHelpers.runTool("lerp-capture", ["color"]) },
            { id: "qr", title: "Scan QR code on screen", subtitle: "Select a QR code and copy its payload", icon: "qrcode",
              run: () => AppHelpers.runTool("lerp-capture", ["qr"]) }
        ];
    }
}
