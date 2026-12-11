# SettingsCore (settings-core)

C++ QML modules for the Lerp desktop backend:

- `SettingsCore`: owns `$XDG_CONFIG_HOME/lerp/config.json` and per-monitor overlays (`SettingsStore`).
- `LerpFiles`: native MIME/icon/freedesktop thumbnail lookup (`PathInfo`), 768 px photo thumbnail cache (`Thumbnails`), watched desktop directory and file actions (`DesktopFiles`), user-dirs/username lookup (`XdgDirs`), freedesktop Trash (`Trash`), atomic file writes (`AtomicFile`), and themed icon PNG cache (`IconCache` + out-of-process `lerp-icon-cache`).
- `LerpPlugins`: asynchronous plugin manifest scanner (`PluginScanner`).
- `LerpSystem`: freedesktop color-scheme portal listener (`PortalSettings`), sysfs backlight watcher (`Brightness`), logind idle/sleep inhibitor (`SystemInhibitor`), and Hyprland IPC socket helper (`HyprlandRequest`).
- `LerpSettingsBackend`: Settings app backend bridges for network, firewall, power, accounts, printers, accessibility, updates, shortcuts, and system info.

Third-party notices live in [`THIRD_PARTY_NOTICES.md`](../THIRD_PARTY_NOTICES.md).

Build requirements: CMake 3.21+, Ninja, C++17 compiler, Qt 6.4+ Core/Gui/Qml/Network/DBus (plus QtTest when tests are enabled).

## Schema

Canonical defaults and validation rules live in `qml/LerpCore/settings/schema/{defaults,schema}.json` and are embedded at build time via `EmbeddedData.h.in`.

## Build

```sh
settings-core/build.sh --clean --test
settings-core/build.sh --no-tests --prefix "${XDG_DATA_HOME:-$HOME/.local/share}/lerp/qml"
```

`build.sh` discovers `qml/LerpCore/settings/schema` from the checkout or `${XDG_DATA_HOME:-$HOME/.local/share}/lerp/qml/LerpCore/settings/schema` (`--schema-dir DIR` overrides it). `--prefix DIR` stages `SettingsCore`, `LerpFiles`, `LerpPlugins`, `LerpSystem`, and `LerpSettingsBackend` with each backing library beside its QML plugin. Consumers add that directory to `QML_IMPORT_PATH`.

## Runtime rules

- Construction loads `config.json` synchronously. A missing file yields defaults and is not created; malformed JSON keeps defaults, records a `config.parse` diagnostic, pauses saves, and retries up to five times (plus on watcher events).
- Every section merges with `defaults.json`, validates/clamps against `schema.json`, and preserves unknown keys in a quarantine map.
- Writes debounce 450 ms, serialize with 2-space indentation, and commit atomically with `QSaveFile`. External edits merge with pending local changes; self-writes are ignored by byte comparison.
- `Brightness` watches `/sys/class/backlight` and the active device attributes via `QFileSystemWatcher` (50 ms coalesce) and also supports synchronous `refresh()`. `LERP_BACKLIGHT_ROOT` overrides the sysfs root for tests.
- Per-monitor overlays (`forScreen`, `setForScreen`) read and write `$XDG_CONFIG_HOME/lerp/monitors/<screen>/config.json`, forwarding global-only keys to the global store.

## Tests

`ctest --test-dir build` runs all 14 QtTest suites using temporary `XDG_CONFIG_HOME` / `XDG_DATA_HOME` directories without touching live user state.
