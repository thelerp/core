.pragma library

// Bar placement rules shared by the registry, the Settings app and the IPC
// facade. When a list is rewritten, malformed rows are kept as they are.

var SECTIONS = {
    left: "left",
    right: "right",
    rightbegin: "rightBegin",
    "right-begin": "rightBegin",
    tray: "rightBegin",
    center: "center",
    centre: "center",
    centerbegin: "centerBegin",
    centrebegin: "centerBegin",
    "center-begin": "centerBegin",
    "centre-begin": "centerBegin",
    centerend: "centerEnd",
    centreend: "centerEnd",
    "center-end": "centerEnd",
    "centre-end": "centerEnd"
};

function hasOwn(value, key) {
    return Object.prototype.hasOwnProperty.call(value, key);
}

function isObject(value) {
    return value !== null && typeof value === "object" && !Array.isArray(value);
}

function normalizeSection(value, fallback) {
    var result = fallback === undefined ? null : fallback;
    if (typeof value !== "string")
        return result;
    var key = value.trim().toLowerCase();
    if (key === "")
        return result;
    key = key.replace(/[\s_]+/g, "");
    return hasOwn(SECTIONS, key) ? SECTIONS[key] : result;
}

function normalizeIndex(value) {
    if (typeof value !== "number" || !isFinite(value))
        return 0;
    var rounded = Math.round(value);
    return rounded === 0 ? 0 : rounded;
}

function placementFor(placements, id) {
    if (!Array.isArray(placements))
        return null;
    for (var i = 0; i < placements.length; i++) {
        var entry = placements[i];
        if (!isObject(entry) || entry.id !== id)
            continue;
        var section = normalizeSection(entry.section, null);
        if (section === null)
            continue;
        return { section: section, index: normalizeIndex(entry.index) };
    }
    return null;
}

function effectiveFor(placements, id, fallback, defaultIndex) {
    var placement = placementFor(placements, id);
    if (placement !== null)
        return placement;
    return { section: normalizeSection(fallback, "right"), index: normalizeIndex(defaultIndex) };
}

function resolve(placements, descriptors, defaults, defaultIndices) {
    var explicit = {};
    if (Array.isArray(placements)) {
        for (var p = 0; p < placements.length; p++) {
            var entry = placements[p];
            if (!isObject(entry) || typeof entry.id !== "string" || entry.id === "")
                continue;
            var tag = "$" + entry.id;
            if (hasOwn(explicit, tag))
                continue;
            var section = normalizeSection(entry.section, null);
            if (section === null)
                continue;
            explicit[tag] = { section: section, index: normalizeIndex(entry.index) };
        }
    }

    var fallbackSections = isObject(defaults) ? defaults : {};
    var fallbackIndices = isObject(defaultIndices) ? defaultIndices : {};
    var result = [];
    var seen = {};
    if (Array.isArray(descriptors)) {
        for (var d = 0; d < descriptors.length; d++) {
            var descriptor = descriptors[d];
            if (!isObject(descriptor) || typeof descriptor.id !== "string" || descriptor.id === "")
                continue;
            var id = descriptor.id;
            var key = "$" + id;
            if (hasOwn(seen, key))
                continue;
            seen[key] = true;

            var chosen = explicit[key];
            var fallbackSection = hasOwn(fallbackSections, id) ? fallbackSections[id] : undefined;
            var fallbackIndex = hasOwn(fallbackIndices, id) ? fallbackIndices[id] : 0;
            result.push({
                id: id,
                descriptor: descriptor,
                section: chosen ? chosen.section : normalizeSection(fallbackSection, "right"),
                index: chosen ? chosen.index : normalizeIndex(fallbackIndex)
            });
        }
    }

    result.sort(function (a, b) {
        if (a.index !== b.index)
            return a.index - b.index;
        if (a.id < b.id)
            return -1;
        if (a.id > b.id)
            return 1;
        return 0;
    });
    return result;
}

function forSection(resolved, section) {
    var wanted = normalizeSection(section, null);
    if (wanted === null || !Array.isArray(resolved))
        return [];
    return resolved.filter(function (entry) { return entry.section === wanted; })
        .map(function (entry) { return entry.descriptor; });
}

function setPlacement(placements, id, section, index) {
    var source = Array.isArray(placements) ? placements : [];
    var pid = id === undefined || id === null ? "" : String(id);
    var wanted = normalizeSection(section, null);
    if (pid === "" || wanted === null)
        return { ok: false, placements: source.slice() };

    var row = { id: pid, section: wanted, index: normalizeIndex(index) };
    var result = [];
    var placed = false;
    for (var i = 0; i < source.length; i++) {
        var entry = source[i];
        if (!isObject(entry) || entry.id !== pid) {
            result.push(entry);
        } else if (!placed) {
            result.push(row);
            placed = true;
        }
    }
    if (!placed)
        result.push(row);

    return { ok: true, placements: result, section: row.section, index: row.index };
}
