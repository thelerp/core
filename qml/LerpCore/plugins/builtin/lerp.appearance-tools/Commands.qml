import QtQuick
import LerpCore

Item {
    id: entry
    property var ctx: null

    function commands() {
        return [
            { id: "animations", title: "Toggle animations", subtitle: "Turn window animations on or off", icon: "layers",
              run: () => AppHelpers.runTool("lerp-appearance", ["animations", "toggle"]) },
            { id: "reduce-motion", title: "Toggle reduce motion", subtitle: "Animations, blur and shadows together", icon: "contrast",
              run: () => AppHelpers.runTool("lerp-appearance", ["reduce-motion", "toggle"]) },
            { id: "blur", title: "Toggle blur", subtitle: "Window and surface blur", icon: "layers",
              run: () => AppHelpers.runTool("lerp-appearance", ["blur", "toggle"]) },
            { id: "shadows", title: "Toggle window shadows", subtitle: "Window drop shadows", icon: "layers",
              run: () => AppHelpers.runTool("lerp-appearance", ["shadows", "toggle"]) },
            { id: "gaps", title: "Toggle window gaps", subtitle: "No gaps and no borders, or the previous values", icon: "monitor",
              run: () => AppHelpers.runTool("lerp-appearance", ["gaps", "toggle"]) },
            { id: "corners-sharp", title: "Sharp window corners", subtitle: "Override the theme with square corners", icon: "monitor",
              run: () => AppHelpers.runTool("lerp-appearance", ["corners", "sharp"]) },
            { id: "corners-rounded", title: "Rounded window corners", subtitle: "6 px radius with rounding_power 3", icon: "monitor",
              run: () => AppHelpers.runTool("lerp-appearance", ["corners", "rounded"]) },
            { id: "corners-theme", title: "Restore theme corners", subtitle: "Return to the rounding saved before the override", icon: "return",
              run: () => AppHelpers.runTool("lerp-appearance", ["corners", "theme"]) },
            { id: "aspect", title: "Toggle single-window square aspect", subtitle: "Keep one tiled window from becoming very wide", icon: "monitor",
              run: () => AppHelpers.runTool("lerp-appearance", ["aspect", "toggle"]) }
        ];
    }
}
