import QtQuick
import LerpCore

Item {
    id: entry
    property var ctx: null

    function commands() {
        return [
            { id: "pop", title: "Pop window out", subtitle: "Float, size, pin and centre the focused window", icon: "layers",
              run: () => AppHelpers.runTool("lerp-window", ["pop"]) },
            { id: "pop-large", title: "Pop window out large", subtitle: "1600 x 1000, centred and pinned", icon: "layers",
              run: () => AppHelpers.runTool("lerp-window", ["pop", "1600", "1000"]) },
            { id: "unpop", title: "Put window back", subtitle: "Undo a pop: unpin and tile a window this plugin floated", icon: "layers",
              run: () => AppHelpers.runTool("lerp-window", ["unpop"]) },
            { id: "minimize", title: "Minimize window", subtitle: "Minimize the focused window to the Dock", icon: "layers",
              run: () => AppHelpers.runTool("lerp-window", ["minimize"]) },
            { id: "restore-minimized", title: "Restore minimized windows", subtitle: "Restore all minimized windows", icon: "return",
              run: () => AppHelpers.runTool("lerp-window", ["restore-minimized"]) },
            { id: "show-minimized", title: "Show minimized windows", subtitle: "Restore minimized windows", icon: "layers",
              run: () => AppHelpers.runTool("lerp-window", ["show-minimized"]) },
            { id: "tiled-fullscreen", title: "Toggle tiled fullscreen", subtitle: "Fill the screen without covering the bar", icon: "monitor",
              run: () => AppHelpers.runTool("lerp-window", ["tiled-fullscreen"]) },
            { id: "transparency", title: "Toggle window transparency", subtitle: "Toggle the focused window's opaque property", icon: "layers",
              run: () => AppHelpers.runTool("lerp-window", ["transparency"]) },
            { id: "close-all", title: "Close all windows", subtitle: "Ask every client window to close", icon: "power",
              run: () => AppHelpers.runTool("lerp-window", ["close-all"]) }
        ];
    }
}
