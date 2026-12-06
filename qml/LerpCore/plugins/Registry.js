.pragma library
.import "Placement.js" as Placement

// Pure registry rules. The host passes descriptors and the saved plugins
// section, then applies the result.

var hasOwn = Placement.hasOwn;
var isObject = Placement.isObject;

function isNonEmptyString(value) {
    return typeof value === "string" && value !== "";
}

function uniqueStrings(values) {
    var result = [];
    var seen = {};
    if (!Array.isArray(values))
        return result;
    for (var i = 0; i < values.length; i++) {
        var value = values[i];
        if (!isNonEmptyString(value) || hasOwn(seen, "$" + value))
            continue;
        seen["$" + value] = true;
        result.push(value);
    }
    return result;
}

function normalizeState(state) {
    var source = isObject(state) ? state : {};
    return {
        enabled: uniqueStrings(source.enabled),
        disabled: uniqueStrings(source.disabled)
    };
}

function without(values, id) {
    return values.filter(function (value) { return value !== id; });
}

// Built-ins are on unless their manifest sets defaultEnabled to false.
function onByDefault(descriptor) {
    return descriptor.builtin === true &&
        !(isObject(descriptor.manifest) && descriptor.manifest.defaultEnabled === false);
}

function isEnabled(descriptor, state) {
    if (!isObject(descriptor) || descriptor.error !== "")
        return false;
    if (descriptor.required === true)
        return true;
    if (!isNonEmptyString(descriptor.id))
        return false;

    var current = normalizeState(state);
    if (onByDefault(descriptor))
        return current.disabled.indexOf(descriptor.id) < 0;
    return current.enabled.indexOf(descriptor.id) >= 0;
}

function setEnabledState(state, descriptor, on) {
    var current = normalizeState(state);
    if (!isObject(descriptor) || !isNonEmptyString(descriptor.id))
        return current;

    var id = descriptor.id;
    current.enabled = without(current.enabled, id);
    current.disabled = without(current.disabled, id);

    if (descriptor.required === true)
        return current;
    if (onByDefault(descriptor)) {
        if (on === false)
            current.disabled.push(id);
    } else if (on === true) {
        current.enabled.push(id);
    }
    return current;
}

// Higher rank wins a duplicate id. User plugins beat built-ins; valid beats invalid.
function rank(descriptor) {
    var valid = descriptor.error === "";
    if (descriptor.builtin !== true)
        return valid ? 3 : 1;
    return valid ? 2 : 0;
}

function warningList(value) {
    return Array.isArray(value) ? value.slice() : [];
}

function resolveDuplicates(descriptors) {
    var source = Array.isArray(descriptors) ? descriptors : [];
    var plugins = [];
    var groups = {};
    var losers = [];

    for (var i = 0; i < source.length; i++) {
        var descriptor = source[i];
        if (!isObject(descriptor))
            continue;
        if (!isNonEmptyString(descriptor.id)) {
            plugins.push(descriptor);
            continue;
        }

        var key = "$" + descriptor.id;
        if (!hasOwn(groups, key)) {
            groups[key] = {
                id: descriptor.id,
                slot: plugins.length,
                winner: descriptor,
                warnings: warningList(descriptor.warnings)
            };
            plugins.push(descriptor);
            continue;
        }

        var group = groups[key];
        if (rank(descriptor) > rank(group.winner)) {
            losers.push({ group: group, descriptor: group.winner });
            group.winner = descriptor;
            group.warnings = group.warnings.concat(warningList(descriptor.warnings));
            plugins[group.slot] = descriptor;
        } else {
            losers.push({ group: group, descriptor: descriptor });
        }
    }

    var duplicates = [];
    for (var l = 0; l < losers.length; l++) {
        var entry = losers[l].group;
        var loser = losers[l].descriptor;
        var warning = "plugin id " + entry.id + " is also provided by " + String(loser.dir) +
            "; keeping " + String(entry.winner.dir);
        entry.warnings.push(warning);
        entry.winner.warnings = entry.warnings;
        duplicates.push({
            id: entry.id,
            dir: loser.dir,
            winner: entry.winner.dir,
            warning: warning
        });
    }

    return { plugins: plugins, duplicates: duplicates };
}

function resolveTrust(descriptors, trustedClones) {
    var list = Array.isArray(descriptors) ? descriptors : [];
    var builtinIds = {};
    for (var i = 0; i < list.length; i++) {
        if (isObject(list[i]) && list[i].builtin === true && isNonEmptyString(list[i].id))
            builtinIds["$" + list[i].id] = true;
    }

    var allowedClones = {};
    if (Array.isArray(trustedClones)) {
        for (var t = 0; t < trustedClones.length; t++) {
            if (isNonEmptyString(trustedClones[t]))
                allowedClones["$" + trustedClones[t]] = true;
        }
    }

    for (var j = 0; j < list.length; j++) {
        var item = list[j];
        if (!isObject(item))
            continue;
        if (item.builtin === true) {
            item.trusted = true;
            continue;
        }
        var source = isObject(item.manifest) ? item.manifest.clonedFrom : "";
        item.trusted = isNonEmptyString(item.id)
            && hasOwn(allowedClones, "$" + item.id)
            && isNonEmptyString(source)
            && hasOwn(builtinIds, "$" + source);
    }
    return list;
}
