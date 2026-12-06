.pragma library
.import "Placement.js" as Placement

// Manifest validation and setting-value typing for the plugin host.
// Discovery calls validate() for every scanner row, so malformed values must not throw.

var HOST_API_VERSION = 1;

var KIND_ENTRY_POINT = {
    "bar-widget": "barWidget",
    "panel": "panel",
    "overlay": "overlay",
    "menu": "menu",
    "service": "service",
    "dock-item": "dockItem",
    "desktop-widget": "desktopWidget",
    "settings-page": "settingsPage",
    "command": "command",
    "ipc": "ipc",
    "theme": "theme",
    "control-tile": "controlTile",
    "search-provider": "searchProvider"
};

var TILE_SIZES = {
    "1x1": true,
    "2x1": true,
    "2x2": true
};

var KNOWN_CAPABILITIES = {
    "exec": true,
    "network": true,
    "files": true,
    "clipboard": true,
    "notifications": true,
    "capture": true,
    "audio": true,
    "bluetooth": true,
    "power": true,
    "hyprland": true,
    "settings-write": true,
    "ipc": true,
    "keybind": true
};

var SETTING_TYPES = {
    "bool": true,
    "enum": true,
    "int": true,
    "real": true,
    "color": true,
    "string": true
};

var SESSION_MODES = {
    "user": true,
    "lock": true,
    "greeter": true
};

var SECTION_NAMES = "left, centerBegin, center, centerEnd, rightBegin, right";

var hasOwn = Placement.hasOwn;
var isObject = Placement.isObject;

function isFiniteNumber(value) {
    return typeof value === "number" && isFinite(value);
}

function isPositiveInteger(value) {
    return isFiniteNumber(value) && value > 0 && Math.floor(value) === value;
}

function isNonEmptyString(value) {
    return typeof value === "string" && value !== "";
}

function isTrimmedNonEmptyString(value) {
    return typeof value === "string" && value.trim() !== "";
}

function canonicalSection(value) {
    return Placement.normalizeSection(value, null);
}

function isSafeEntryPath(value) {
    if (!isNonEmptyString(value) || value.charAt(0) === "/" || /^[a-z]+:/.test(value))
        return false;
    return value.split("/").indexOf("..") < 0;
}

function validateSettings(settings, errors) {
    if (!isObject(settings)) {
        errors.push("settings must be an object");
        return;
    }

    var schema = settings.schema;
    if (!Array.isArray(schema)) {
        errors.push("settings.schema must be an array");
        return;
    }

    var defaults = isObject(settings.defaults) ? settings.defaults : {};
    var seen = {};

    for (var i = 0; i < schema.length; i++) {
        var option = schema[i];
        var where = "settings.schema[" + i + "]";
        if (!isObject(option)) {
            errors.push(where + " must be an object");
            continue;
        }

        var key = option.key;
        var keyOk = isNonEmptyString(key);
        if (!keyOk) {
            errors.push(where + ".key must be a non-empty string");
        } else if (hasOwn(seen, "$" + key)) {
            errors.push("settings.schema has duplicate key: " + key);
        } else {
            seen["$" + key] = true;
        }

        var type = option.type;
        if (!hasOwn(SETTING_TYPES, type)) {
            errors.push(where + ".type must be one of bool, enum, int, real, color, string");
            continue;
        }

        if (type === "enum") {
            if (!Array.isArray(option.values) || option.values.length === 0) {
                errors.push(where + ".values must be a non-empty array");
            } else if (keyOk && hasOwn(defaults, key) && option.values.indexOf(defaults[key]) < 0) {
                errors.push(where + " default is not one of its enum values");
            }
        } else if (type === "int" || type === "real") {
            if (!isFiniteNumber(option.min) || !isFiniteNumber(option.max) || !(option.min < option.max))
                errors.push(where + " needs numeric min and max with min < max");
        }
        if (hasOwn(option, "secret") && typeof option.secret !== "boolean")
            errors.push(where + ".secret must be a boolean");
        if (hasOwn(option, "visibleWhen")) {
            if (!isObject(option.visibleWhen) || !isNonEmptyString(option.visibleWhen.key))
                errors.push(where + ".visibleWhen must be an object with a non-empty key");
        }
    }
}

function validateBarWidget(value, errors) {
    if (!isObject(value)) {
        errors.push("barWidget must be an object");
        return;
    }
    if (hasOwn(value, "displayName") && !isNonEmptyString(value.displayName))
        errors.push("barWidget.displayName must be a non-empty string");
    if (hasOwn(value, "category") && typeof value.category !== "string")
        errors.push("barWidget.category must be a string");
    if (hasOwn(value, "allowMultiple") && typeof value.allowMultiple !== "boolean")
        errors.push("barWidget.allowMultiple must be a boolean");
    if (hasOwn(value, "defaultSection") && canonicalSection(value.defaultSection) === null)
        errors.push("barWidget.defaultSection must be one of " + SECTION_NAMES);
    if (hasOwn(value, "defaultIndex") && !isFiniteNumber(value.defaultIndex))
        errors.push("barWidget.defaultIndex must be a number");
}

function validateDesktopWidget(value, errors) {
    if (!isObject(value)) {
        errors.push("desktopWidget must be an object");
        return;
    }
    var fields = ["x", "y", "width", "height"];
    for (var i = 0; i < fields.length; i++) {
        var field = fields[i];
        if (!hasOwn(value, field)) continue;
        if (!isFiniteNumber(value[field]))
            errors.push("desktopWidget." + field + " must be a number");
        else if ((field === "width" || field === "height") && value[field] <= 0)
            errors.push("desktopWidget." + field + " must be greater than zero");
    }
    if (hasOwn(value, "resizable") && typeof value.resizable !== "boolean")
        errors.push("desktopWidget.resizable must be a boolean");
    if (hasOwn(value, "draggable") && typeof value.draggable !== "boolean")
        errors.push("desktopWidget.draggable must be a boolean");
    var minFields = ["minWidth", "minHeight"];
    for (var m = 0; m < minFields.length; m++) {
        var mf = minFields[m];
        if (!hasOwn(value, mf)) continue;
        if (!isFiniteNumber(value[mf]))
            errors.push("desktopWidget." + mf + " must be a number");
        else if (value[mf] <= 0)
            errors.push("desktopWidget." + mf + " must be greater than zero");
    }
    if (hasOwn(value, "sizes")) {
        if (!Array.isArray(value.sizes)) {
            errors.push("desktopWidget.sizes must be an array");
        } else {
            for (var s = 0; s < value.sizes.length; s++) {
                if (typeof value.sizes[s] !== "string" || !hasOwn(TILE_SIZES, value.sizes[s]))
                    errors.push("desktopWidget.sizes[" + s + "] must be one of 1x1, 2x1, 2x2");
            }
        }
    }
}

function validateControlTile(value, errors) {
    if (!isObject(value)) {
        errors.push("controlTile must be an object");
        return;
    }
    if (hasOwn(value, "title") && !isNonEmptyString(value.title))
        errors.push("controlTile.title must be a non-empty string");
    if (hasOwn(value, "category") && typeof value.category !== "string")
        errors.push("controlTile.category must be a string");
    if (hasOwn(value, "size") && (typeof value.size !== "string" || !hasOwn(TILE_SIZES, value.size)))
        errors.push("controlTile.size must be one of 1x1, 2x1, 2x2");
    if (hasOwn(value, "defaultVisible") && typeof value.defaultVisible !== "boolean")
        errors.push("controlTile.defaultVisible must be a boolean");
}

function validateSearchProvider(value, errors) {
    if (!isObject(value)) {
        errors.push("searchProvider must be an object");
        return;
    }
    if (hasOwn(value, "prefix") && typeof value.prefix !== "string")
        errors.push("searchProvider.prefix must be a string");
    if (hasOwn(value, "minChars") && (!isFiniteNumber(value.minChars) || value.minChars < 0 || Math.floor(value.minChars) !== value.minChars))
        errors.push("searchProvider.minChars must be a non-negative integer");
    if (hasOwn(value, "priority") && !isFiniteNumber(value.priority))
        errors.push("searchProvider.priority must be a number");
}

function validateIdentity(manifest, errors, builtin) {
    if (manifest.schemaVersion !== 1) errors.push("schemaVersion must be 1");

    if (!isPositiveInteger(manifest.apiVersion)) {
        errors.push("apiVersion must be a positive integer");
    } else if (manifest.apiVersion > HOST_API_VERSION) {
        errors.push("apiVersion " + manifest.apiVersion + " is newer than the supported plugin API " + HOST_API_VERSION);
    }

    if (typeof manifest.id !== "string" || !/^[a-z0-9]+(\.[a-z0-9-]+)+$/.test(manifest.id)) {
        errors.push("id must match ^[a-z0-9]+(\\.[a-z0-9-]+)+$");
    } else if (builtin !== true && manifest.id.indexOf("lerp.") === 0) {
        errors.push("id " + manifest.id + " uses a reserved prefix");
    }

    if (!isTrimmedNonEmptyString(manifest.name)) errors.push("name must be a non-empty string");

    if (typeof manifest.version !== "string" || !/^[0-9]+\.[0-9]+\.[0-9]+$/.test(manifest.version))
        errors.push("version must match MAJOR.MINOR.PATCH");
}

function validateKinds(manifest, errors) {
    var kinds = manifest.kinds;
    if (!Array.isArray(kinds) || kinds.length === 0) {
        errors.push("kinds must be a non-empty array");
        return;
    }
    for (var i = 0; i < kinds.length; i++) {
        if (!hasOwn(KIND_ENTRY_POINT, kinds[i]))
            errors.push("unknown kind: " + String(kinds[i]));
    }
}

function validateEntryPoints(manifest, errors) {
    var entryPoints = manifest.entryPoints;
    if (!isObject(entryPoints)) {
        errors.push("entryPoints must be an object");
        return;
    }

    var entryKeys = Object.keys(entryPoints);
    for (var e = 0; e < entryKeys.length; e++) {
        if (!isSafeEntryPath(entryPoints[entryKeys[e]]))
            errors.push("entryPoints." + entryKeys[e] + " must be a safe relative path");
    }

    var kinds = manifest.kinds;
    if (!Array.isArray(kinds)) return;
    for (var k = 0; k < kinds.length; k++) {
        if (!hasOwn(KIND_ENTRY_POINT, kinds[k])) continue;
        var needed = KIND_ENTRY_POINT[kinds[k]];
        if (!hasOwn(entryPoints, needed))
            errors.push("missing entryPoints." + needed + " for kind " + kinds[k]);
    }
}

function validateFlags(manifest, errors) {
    var flags = ["keepLoaded", "required"];
    for (var i = 0; i < flags.length; i++) {
        if (hasOwn(manifest, flags[i]) && typeof manifest[flags[i]] !== "boolean")
            errors.push(flags[i] + " must be a boolean");
    }
}

function validateCapabilities(manifest, errors) {
    if (!hasOwn(manifest, "capabilities")) return;
    var capabilities = manifest.capabilities;
    if (!Array.isArray(capabilities)) {
        errors.push("capabilities must be an array");
        return;
    }
    for (var c = 0; c < capabilities.length; c++) {
        if (!hasOwn(KNOWN_CAPABILITIES, capabilities[c]))
            errors.push("unknown capability: " + String(capabilities[c]));
    }
}

function validateSessionModes(manifest, errors) {
    if (!hasOwn(manifest, "sessionModes")) return;
    var modes = manifest.sessionModes;
    if (!Array.isArray(modes) || modes.length === 0) {
        errors.push("sessionModes must be a non-empty array");
        return;
    }
    for (var i = 0; i < modes.length; i++) {
        if (typeof modes[i] !== "string" || !hasOwn(SESSION_MODES, modes[i]))
            errors.push("unknown sessionMode: " + String(modes[i]));
    }
}

function validateStartupCheck(manifest, errors) {
    if (!hasOwn(manifest, "startupCheck")) return;
    var check = manifest.startupCheck;
    if (typeof check === "string") {
        if (!isSafeEntryPath(check))
            errors.push("startupCheck must be a safe relative path");
        return;
    }
    if (!isObject(check)) {
        errors.push("startupCheck must be a relative path or an object");
        return;
    }
    if (hasOwn(check, "binaries")) {
        if (!Array.isArray(check.binaries)) {
            errors.push("startupCheck.binaries must be an array");
        } else {
            for (var i = 0; i < check.binaries.length; i++) {
                if (!isTrimmedNonEmptyString(check.binaries[i]))
                    errors.push("startupCheck.binaries[" + i + "] must be a non-empty string");
            }
        }
    }
}

function validateMetadata(manifest, errors) {
    if (hasOwn(manifest, "minLerpVersion")) {
        if (typeof manifest.minLerpVersion !== "string" || !/^[0-9]+\.[0-9]+\.[0-9]+$/.test(manifest.minLerpVersion))
            errors.push("minLerpVersion must match MAJOR.MINOR.PATCH");
    }
    if (hasOwn(manifest, "homepage")) {
        if (typeof manifest.homepage !== "string" || !/^https?:\/\/\S+$/.test(manifest.homepage))
            errors.push("homepage must be an http(s) URL");
    }
}

function validate(manifest, dir, builtin) {
    var errors = [];
    var warnings = [];

    if (!isObject(manifest)) {
        errors.push("manifest must be an object");
        return { ok: false, errors: errors, warnings: warnings };
    }

    validateIdentity(manifest, errors, builtin);
    validateKinds(manifest, errors);
    validateEntryPoints(manifest, errors);
    validateFlags(manifest, errors);
    validateCapabilities(manifest, errors);
    validateSessionModes(manifest, errors);
    validateStartupCheck(manifest, errors);
    validateMetadata(manifest, errors);

    if (hasOwn(manifest, "settings")) validateSettings(manifest.settings, errors);
    if (hasOwn(manifest, "barWidget")) validateBarWidget(manifest.barWidget, errors);
    if (hasOwn(manifest, "desktopWidget")) validateDesktopWidget(manifest.desktopWidget, errors);
    if (hasOwn(manifest, "controlTile")) validateControlTile(manifest.controlTile, errors);
    if (hasOwn(manifest, "searchProvider")) validateSearchProvider(manifest.searchProvider, errors);

    if (hasOwn(manifest, "dependencies") && manifest.dependencies !== null && typeof manifest.dependencies !== "object")
        warnings.push("dependencies should be an object");

    return { ok: errors.length === 0, errors: errors, warnings: warnings };
}

function settingType(manifest, key) {
    var settings = isObject(manifest) ? manifest.settings : null;
    if (!isObject(settings)) return "string";

    var defaults = settings.defaults;
    if (isObject(defaults) && hasOwn(defaults, key)) {
        var value = defaults[key];
        if (typeof value === "boolean") return "boolean";
        if (typeof value === "number") return "number";
        if (value !== null && value !== undefined) return "string";
    }

    var schema = settings.schema;
    if (Array.isArray(schema)) {
        for (var i = 0; i < schema.length; i++) {
            var option = schema[i];
            if (!isObject(option) || option.key !== key) continue;
            if (option.type === "bool") return "boolean";
            if (option.type === "int" || option.type === "real") return "number";
            return "string";
        }
    }
    return "string";
}

function numberOrUndefined(value) {
    try {
        var number = Number(value);
        return isFinite(number) ? number : undefined;
    } catch (e) {
        return undefined;
    }
}

function coerceSetting(manifest, key, value) {
    var type = settingType(manifest, key);
    if (type === "boolean") return value === true || value === "true" || value === "1";
    if (type === "number") {
        if (typeof value === "string" && value.trim() === "") return undefined;
        return numberOrUndefined(value);
    }
    return typeof value === "string" ? value : String(value);
}
