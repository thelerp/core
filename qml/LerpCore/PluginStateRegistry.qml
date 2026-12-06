import QtQuick

// One runtime state store per plugin id for the process lifetime.
QtObject {
    id: root

    property var stores: Object.create(null)
    property var _refs: Object.create(null)
    property var _retired: Object.create(null)
    property int revision: 0
    property Component storeComponent: Component { PluginState {} }

    function get(id) {
        var pid = String(id || "");
        if (!pid)
            return null;

        if (Object.prototype.hasOwnProperty.call(stores, pid))
            return stores[pid];

        var store = storeComponent.createObject(root, { pluginId: pid });
        if (!store)
            return null;
        var updated = Object.assign(Object.create(null), stores);
        updated[pid] = store;
        stores = updated;
        root.revision++;
        return store;
    }

    function acquire(id) {
        var pid = String(id || "");
        if (!pid)
            return null;

        if (Object.prototype.hasOwnProperty.call(root._retired, pid))
            delete root._retired[pid];

        var store = root.get(pid);
        if (!store)
            return null;

        var count = Object.prototype.hasOwnProperty.call(root._refs, pid) ? root._refs[pid] : 0;
        root._refs[pid] = count + 1;
        return store;
    }

    function releaseHolder(id) {
        var pid = String(id || "");
        if (!pid || !Object.prototype.hasOwnProperty.call(root._refs, pid))
            return false;

        var next = root._refs[pid] - 1;
        if (next > 0) {
            root._refs[pid] = next;
            return true;
        }

        delete root._refs[pid];
        if (Object.prototype.hasOwnProperty.call(root._retired, pid)) {
            delete root._retired[pid];
            root.release(pid);
        }
        return true;
    }

    function release(id) {
        var pid = String(id || "");
        if (!pid || !Object.prototype.hasOwnProperty.call(stores, pid))
            return false;

        var store = stores[pid];
        if (typeof store.flush === "function")
            store.flush();

        if (Object.prototype.hasOwnProperty.call(root._refs, pid) && root._refs[pid] > 0) {
            root._retired[pid] = true;
            return false;
        }

        var updated = Object.assign(Object.create(null), stores);
        delete updated[pid];
        stores = updated;
        if (Object.prototype.hasOwnProperty.call(root._retired, pid))
            delete root._retired[pid];
        root.revision++;
        if (typeof store.destroy === "function")
            store.destroy();
        return true;
    }
}
