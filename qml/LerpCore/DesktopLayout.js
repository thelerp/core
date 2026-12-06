// Pure desktop grid geometry. No QML state, timers, processes, IPC or files.
// The QML adapter and the offscreen smoke both import this file.

var GRID_TOP = 44;
var GRID_BOTTOM = 24;
var GRID_SIDE = 20;

var PAD_WIDGETS = 6;
var PAD_BLOCKERS = 6;
var GAP_WIDGET = 8;
var GAP_DOCK = 4;
var PLACE_STEP = 24;

function nonEmptyString(value) {
    return typeof value === "string" && value !== "" ? value : null;
}

function primaryName(ctx) {
    if (!ctx) return "";
    var screens = ctx.screens || [];
    return nonEmptyString(ctx.widgets && ctx.widgets.primaryScreen)
        || nonEmptyString(ctx.primary)
        || nonEmptyString(screens[0] && screens[0].name)
        || "";
}

function screenMetrics(dock, name) {
    var overlay = null;
    if (dock && typeof dock.dockForScreen === "function")
        overlay = dock.dockForScreen(name || "");

    var sized = overlay && overlay.desktopIconSize !== undefined ? overlay : dock;
    var shown = overlay && overlay.desktopIcons !== undefined ? overlay : dock;
    var rawSize = sized ? sized.desktopIconSize : 64;
    var rawIcons = shown ? shown.desktopIcons : true;

    var iconSize = Math.max(32, Math.min(128, Math.round(rawSize || 64)));
    return {
        iconSize: iconSize,
        cellW: Math.max(108, iconSize + 48),
        cellH: iconSize + 52,
        enabled: rawIcons === true
    };
}

function positionKey(screenName, name) {
    return String(screenName) + "::" + String(name);
}

function rectanglesOverlap(x, y, width, height, r, gap) {
    if (!r) return false;
    var g = Number(gap) || 0;
    return x < r.x + r.width + g
        && x + width + g > r.x
        && y < r.y + r.height + g
        && y + height + g > r.y;
}

function widgetRects(ctx, screenName) {
    if (!ctx || !ctx.widgets || !ctx.widgets.model) return [];
    if (screenName !== primaryName(ctx)) return [];

    var model = ctx.widgets.model;
    var out = [];
    for (var i = 0; i < model.count; i++) {
        var entry = model.get(i);
        if (!entry) continue;
        if (entry.wscreen && entry.wscreen !== screenName) continue;
        var dims = ctx.widgets.dims(entry.wsize);
        out.push({ x: entry.wx, y: entry.wy, width: dims[0], height: dims[1] });
    }
    return out;
}

function dockRect(ctx, screenName, screenW, screenH) {
    var dock = ctx && ctx.dock;
    if (!dock || !dock.dockEnabled) return null;
    if (dock.monitor && dock.monitor !== screenName) return null;

    var width = Math.min(screenW, Math.max(440, dock.bgWidth || 540));
    var height = Math.max(76, dock.bgHeight || 88);
    return {
        x: (screenW - width) / 2,
        y: screenH - height - 10,
        width: width,
        height: height + 10
    };
}

function barBottom(ctx) {
    var bar = ctx && ctx.bar;
    return bar && bar.barEnabled ? bar.barH : 0;
}

function freeBottom(ctx, screenName, screenW, screenH, x0, x1) {
    var dock = dockRect(ctx, screenName, screenW, screenH);
    if (dock && x0 < dock.x + dock.width && x1 > dock.x) return dock.y;
    return screenH;
}

function paddedRect(r, amount) {
    return {
        x: r.x - amount,
        y: r.y - amount,
        width: r.width + amount * 2,
        height: r.height + amount * 2
    };
}

function widgetBlockers(rects) {
    return (rects || []).map(function (r) {
        return paddedRect(r, PAD_WIDGETS);
    });
}

function blockers(ctx, screenName, screenW, screenH) {
    var out = widgetBlockers(widgetRects(ctx, screenName));
    var dock = dockRect(ctx, screenName, screenW, screenH);
    if (dock) out.push(paddedRect(dock, PAD_BLOCKERS));
    return out;
}

function gridCells(screenW, screenH, metrics) {
    if (!metrics) return [];
    var cellW = metrics.cellW;
    var cellH = metrics.cellH;
    if (!isFinite(cellW) || !isFinite(cellH) || cellW <= 0 || cellH <= 0) return [];
    if (!isFinite(screenW) || !isFinite(screenH)) return [];

    var cols = Math.max(0, Math.floor((screenW - 2 * GRID_SIDE) / cellW));
    var rows = Math.max(0, Math.floor((screenH - GRID_TOP - GRID_BOTTOM) / cellH));
    var left = screenW - GRID_SIDE - cols * cellW;

    var out = [];
    for (var col = cols - 1; col >= 0; col--) {
        for (var row = 0; row < rows; row++)
            out.push({ x: left + col * cellW, y: GRID_TOP + row * cellH });
    }
    return out;
}

function cellRect(cell, metrics) {
    return { x: cell.x, y: cell.y, width: metrics.cellW, height: metrics.cellH };
}

function hitsWidgets(rects, metrics, x, y) {
    return rects.some(function (r) {
        return rectanglesOverlap(x, y, metrics.cellW, metrics.cellH, r, GAP_WIDGET);
    });
}

// The per-screen data a cell check needs. Build it once per layout pass.
function cellScope(ctx, screenName, screenW, screenH) {
    return {
        metrics: screenMetrics(ctx && ctx.dock, screenName),
        widgets: widgetRects(ctx, screenName),
        dock: dockRect(ctx, screenName, screenW, screenH)
    };
}

// Widget and Dock gaps use the screen's metrics; occupancy uses the caller's metrics.
function isFreeCell(scope, metrics, cell, occupied) {
    if (hitsWidgets(scope.widgets, scope.metrics, cell.x, cell.y)) return false;
    var own = scope.metrics;
    if (rectanglesOverlap(cell.x, cell.y, own.cellW, own.cellH, scope.dock, GAP_DOCK)) return false;
    return !(occupied || []).some(function (r) {
        return rectanglesOverlap(cell.x, cell.y, metrics.cellW, metrics.cellH, r, 0);
    });
}

function firstFreeCell(cells, scope, metrics, occupied) {
    for (var i = 0; i < cells.length; i++) {
        if (isFreeCell(scope, metrics, cells[i], occupied)) return cells[i];
    }
    return null;
}

function nearestCell(cells, scope, metrics, occupied, wantedX, wantedY) {
    if (isNaN(wantedX) || isNaN(wantedY)) return null;
    var best = null;
    var bestDistance = Infinity;
    for (var i = 0; i < cells.length; i++) {
        var cell = cells[i];
        if (!isFreeCell(scope, metrics, cell, occupied)) continue;
        var dx = cell.x - wantedX;
        var dy = cell.y - wantedY;
        var distance = dx * dx + dy * dy;
        if (best === null || distance < bestDistance) {
            best = cell;
            bestDistance = distance;
        }
    }
    return best;
}

function collidesWithWidget(ctx, x, y, screenName) {
    return hitsWidgets(widgetRects(ctx, screenName), screenMetrics(ctx && ctx.dock, screenName), x, y);
}

function collidesWithDock(ctx, x, y, screenName, screenW, screenH) {
    var metrics = screenMetrics(ctx && ctx.dock, screenName);
    var dock = dockRect(ctx, screenName, screenW, screenH);
    return rectanglesOverlap(x, y, metrics.cellW, metrics.cellH, dock, GAP_DOCK);
}

function isCellFree(ctx, metrics, cell, screenName, screenW, screenH, occupied) {
    return isFreeCell(cellScope(ctx, screenName, screenW, screenH), metrics, cell, occupied);
}

function computeLayout(ctx, items, places, screenName, screenW, screenH) {
    var scope = cellScope(ctx, screenName, screenW, screenH);
    var metrics = scope.metrics;
    var cells = gridCells(screenW, screenH, metrics);

    var result = {};
    var occupied = [];
    for (var i = 0; i < items.length; i++) {
        var name = items[i].name;
        var wanted = places[positionKey(screenName, name)];

        var chosen = null;
        if (!wanted) {
            chosen = firstFreeCell(cells, scope, metrics, occupied);
        } else {
            var wantedX = Number(wanted.x);
            if (wantedX < 0) wantedX = screenW + wantedX;
            chosen = nearestCell(cells, scope, metrics, occupied, wantedX, Number(wanted.y));
        }

        result[name] = chosen;
        if (chosen) occupied.push(cellRect(chosen, metrics));
    }
    return result;
}

function nearestFreePlace(ctx, name, screenName, x, y, screenW, screenH, layout) {
    var scope = cellScope(ctx, screenName, screenW, screenH);
    var metrics = scope.metrics;
    var cells = gridCells(screenW, screenH, metrics);

    var occupied = [];
    for (var key in layout || {}) {
        var place = layout[key];
        if (key !== name && place) occupied.push(cellRect(place, metrics));
    }
    return nearestCell(cells, scope, metrics, occupied, Number(x), Number(y));
}

function placeNear(w, h, px, py, ctx, screenName, screenW, screenH) {
    var x0 = 8;
    var x1 = Math.max(8, screenW - w - 8);
    var y0 = barBottom(ctx) + 8;
    var y1 = Math.max(y0, screenH - 8 - h);

    var x = Math.min(Math.max(px, x0), x1);
    var y = Math.min(Math.max(py, y0), y1);
    var rects = blockers(ctx, screenName, screenW, screenH);

    function overlapAt(cx, cy) {
        var sum = 0;
        for (var i = 0; i < rects.length; i++) {
            var r = rects[i];
            var overlapX = Math.min(cx + w, r.x + r.width) - Math.max(cx, r.x);
            var overlapY = Math.min(cy + h, r.y + r.height) - Math.max(cy, r.y);
            if (overlapX <= 0 || overlapY <= 0) continue;
            sum += overlapX * overlapY;
        }
        return sum;
    }

    function scoreAt(cx, cy) {
        var dx = cx - px;
        var dy = cy - py;
        return overlapAt(cx, cy) * 1000 + dx * dx + dy * dy;
    }

    var best = { x: x, y: y, score: scoreAt(x, y) };
    if (overlapAt(x, y) === 0) return best;

    // The 24 px scan can miss the clamped point, which wins ties as the nearest in-bounds point.
    for (var gx = x0; gx <= x1; gx += PLACE_STEP) {
        for (var gy = y0; gy <= y1; gy += PLACE_STEP) {
            var score = scoreAt(gx, gy);
            if (score < best.score) best = { x: gx, y: gy, score: score };
        }
    }
    return best;
}

function pointOverWidget(rects, x, y) {
    return (rects || []).some(function (r) {
        return x >= r.x && x <= r.x + r.width && y >= r.y && y <= r.y + r.height;
    });
}

if (typeof module !== "undefined" && module.exports) {
    module.exports = {
        GRID_TOP: GRID_TOP,
        GRID_BOTTOM: GRID_BOTTOM,
        GRID_SIDE: GRID_SIDE,
        screenMetrics: screenMetrics,
        positionKey: positionKey,
        primaryName: primaryName,
        rectanglesOverlap: rectanglesOverlap,
        widgetRects: widgetRects,
        dockRect: dockRect,
        barBottom: barBottom,
        freeBottom: freeBottom,
        widgetBlockers: widgetBlockers,
        blockers: blockers,
        placeNear: placeNear,
        collidesWithWidget: collidesWithWidget,
        collidesWithDock: collidesWithDock,
        gridCells: gridCells,
        isCellFree: isCellFree,
        computeLayout: computeLayout,
        nearestFreePlace: nearestFreePlace,
        pointOverWidget: pointOverWidget
    };
}
