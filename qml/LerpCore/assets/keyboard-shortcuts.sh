#!/bin/sh
# Keyboard shortcuts manager: list | set | add | remove | restore.
# Persists to $XDG_CONFIG_HOME/lerp/shortcuts.{json,lua} and applies live via hyprctl eval.
set -eu

HERE=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
export LERP_ASSETS_DIR="$HERE"
exec python3 - "$@" <<'PY'
import json
import os
import subprocess
import sys
import tempfile
import time

CFG_HOME = os.environ.get("XDG_CONFIG_HOME") or os.path.join(os.path.expanduser("~"), ".config")
LERP_DIR = os.path.join(CFG_HOME, "lerp")
STATE_JSON = os.path.join(LERP_DIR, "shortcuts.json")
OUT_LUA = os.path.join(LERP_DIR, "shortcuts.lua")

_XDG_CFG = '(os.getenv("XDG_CONFIG_HOME") or ((os.getenv("HOME") or "") .. "/.config"))'
_XDG_DATA = '(os.getenv("XDG_DATA_HOME") or ((os.getenv("HOME") or "") .. "/.local/share"))'
_XDG_BIN = '(os.getenv("XDG_BIN_HOME") or ((os.getenv("HOME") or "") .. "/.local/bin"))'
_HERE = os.environ.get("LERP_ASSETS_DIR", "")
_INSTALLED_ASSETS = os.path.join(
    os.environ.get("XDG_DATA_HOME") or os.path.join(os.path.expanduser("~"), ".local", "share"),
    "lerp", "qml", "LerpCore", "assets",
)


def _b(sid, category, title, chord, lua, default_enabled=True):
    return {
        "id": sid,
        "category": category,
        "title": title,
        "defaultChord": chord,
        "defaultEnabled": default_enabled,
        "lua": lua,
    }


def _cfg_sh(rel, args=""):
    tail = f" {args}" if args else ""
    return f'hl.dsp.exec_cmd("sh \'" .. {_XDG_CFG} .. "/{rel}\'{tail}")'


def _asset_sh(name, args=""):
    tail = f" {args}" if args else ""
    if _HERE and os.path.isfile(os.path.join(_HERE, name)) and os.path.realpath(_HERE) != os.path.realpath(_INSTALLED_ASSETS):
        path = os.path.join(_HERE, name).replace("\\", "\\\\").replace('"', '\\"')
        return f'hl.dsp.exec_cmd("sh \'{path}\'{tail}")'
    return f'hl.dsp.exec_cmd("sh \'" .. {_XDG_DATA} .. "/lerp/qml/LerpCore/assets/{name}\'{tail}")'


BUILTINS = [
    _b("win.menubar", "Dock", "Show / Hide Menu Bar", "SUPER + SHIFT + B", 'hl.dsp.global("lerp:bar-toggle")'),
    _b("win.titlebars", "Dock", "Show / Hide Title Bars", "SUPER + SHIFT + W", f'hl.dsp.exec_cmd("sh \'" .. {_XDG_BIN} .. "/hypr-titlebars\'")'),
    _b("shell.wallpapers", "Dock", "Open Wallpaper Picker", "CTRL + ALT + W", 'hl.dsp.global("lerp:wallpapers")'),

    _b("disp.bright_down", "Display", "Decrease display brightness", "XF86MonBrightnessDown", 'hl.dsp.global("lerp:hardware-brightness-down")'),
    _b("disp.bright_up", "Display", "Increase display brightness", "XF86MonBrightnessUp", 'hl.dsp.global("lerp:hardware-brightness-up")'),

    _b("shell.switcher_next", "Mission Control", "Switch to Next App", "ALT + TAB", 'hl.dsp.global("lerp:switcher-next")'),
    _b("shell.switcher_prev", "Mission Control", "Switch to Previous App", "ALT + SHIFT + TAB", 'hl.dsp.global("lerp:switcher-prev")'),
    *[_b(f"ws.{i}", "Mission Control", f"Switch to Desktop {i}", f"SUPER + {i}", f"hl.dsp.focus({{ workspace = {i} }})") for i in range(1, 6)],
    _b("ws.special", "Mission Control", "Toggle Scratchpad Desktop", "SUPER + S", 'hl.dsp.workspace.toggle_special("magic")'),
    _b("ws.move_special", "Mission Control", "Move Window to Scratchpad", "SUPER + SHIFT + S", 'hl.dsp.window.move({ workspace = "special:magic" })'),

    _b("win.close", "Windows", "Close Window", "SUPER + W", "hl.dsp.window.close()"),
    _b("win.close_alt", "Windows", "Close Window (Alternate)", "SUPER + Q", "hl.dsp.window.close()"),
    _b("win.float", "Windows", "Toggle Floating Window", "SUPER + CTRL + T", 'hl.dsp.window.float({ action = "toggle" })'),
    _b("win.workspace_mode", "Windows", "Toggle Workspace Tiling", "SUPER + T", 'hl.dsp.exec_cmd("hyprctl eval \'hl.lerp.decor.toggle_workspace_mode()\'")'),
    _b("win.split", "Windows", "Toggle Split Direction", "SUPER + J", 'hl.dsp.layout("togglesplit")'),

    _b("app.terminal", "Keyboard", "Open Terminal", "SUPER + Return", 'hl.dsp.exec_cmd("sh -c \'for t in ${LERP_TERMINAL:-} kitty foot alacritty wezterm ghostty konsole; do [ -n \\"$t\\" ] && command -v \\"$t\\" >/dev/null 2>&1 && exec \\"$t\\"; done\'")'),
    _b("app.files", "Keyboard", "Open File Manager", "SUPER + E", 'hl.dsp.exec_cmd("sh -c \'xdg-open \\"$HOME\\"\'")'),
    _b("app.browser", "Keyboard", "Open Browser", "SUPER + B", 'hl.dsp.exec_cmd("sh -c \'for b in zen-browser zen firefox chromium google-chrome-stable brave; do command -v \\"$b\\" >/dev/null 2>&1 && exec \\"$b\\"; done\'")'),
    _b("app.settings", "Keyboard", "Open System Settings", "SUPER + comma", 'hl.dsp.global("lerp:settings")'),
    _b("shell.lock", "Keyboard", "Lock Screen", "SUPER + L", _cfg_sh("quickshell/LerpLock/lock-via-ipc.sh")),

    _b("shot.region", "Screenshots", "Copy picture of selected area to the clipboard", "PRINT", 'hl.dsp.global("lerp:screenshot-region")'),
    _b("shot.screen", "Screenshots", "Save picture of screen as a file", "SHIFT + PRINT", 'hl.dsp.exec_cmd("sh -c \'grim \\"${XDG_PICTURES_DIR:-$HOME/Pictures}/Screenshot-$(date +%Y%m%d-%H%M%S).png\\"\'")', False),

    _b("shell.spotlight", "Spotlight", "Show Spotlight search", "SUPER + Space", 'hl.dsp.global("lerp:spotlight")'),
    _b("shell.clipboard", "Spotlight", "Show Clipboard history", "SUPER + V", 'hl.dsp.global("lerp:clipboard")'),
    _b("shell.emoji", "Spotlight", "Show Emoji & Symbols", "SUPER + period", 'hl.dsp.global("lerp:emoji")'),

    _b("a11y.invert", "Accessibility", "Invert colours", "CTRL + ALT + SUPER + 8", _asset_sh("a11y-hypr.sh", "invert-toggle"), False),
    _b("a11y.zoom_toggle", "Accessibility", "Turn zoom on or off", "ALT + SUPER + 8", _asset_sh("a11y-hypr.sh", "zoom-toggle"), False),
    _b("a11y.zoom_in", "Accessibility", "Zoom in", "ALT + SUPER + equal", _asset_sh("a11y-hypr.sh", "zoom-step 0.5"), False),
    _b("a11y.zoom_out", "Accessibility", "Zoom out", "ALT + SUPER + minus", _asset_sh("a11y-hypr.sh", "zoom-step -0.5"), False),
]

BUILTIN_BY_ID = {b["id"]: b for b in BUILTINS}


def lua_str(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"').replace("\n", " ").replace("\r", "") + '"'


def load_state():
    try:
        with open(STATE_JSON, "r", encoding="utf-8") as f:
            data = json.load(f)
        if not isinstance(data, dict):
            return {"overrides": {}, "custom": []}
        ov = data.get("overrides")
        cu = data.get("custom")
        return {
            "overrides": ov if isinstance(ov, dict) else {},
            "custom": cu if isinstance(cu, list) else [],
        }
    except Exception:
        return {"overrides": {}, "custom": []}


def atomic_write(path, content):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix=".shortcuts.", dir=os.path.dirname(path))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(content)
        os.replace(tmp, path)
    except Exception:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def write_state_and_lua(state):
    atomic_write(STATE_JSON, json.dumps(state, indent=2) + "\n")
    lines = [
        "-- Generated by Lerp Settings -> Keyboard -> Keyboard Shortcuts.",
        "-- Do not edit by hand; changes here are managed via shortcuts.json.",
    ]
    overrides = state["overrides"]
    for b in BUILTINS:
        ov = overrides.get(b["id"])
        if not ov:
            continue
        enabled = ov.get("enabled", b["defaultEnabled"]) is not False
        chord = str(ov.get("chord", b["defaultChord"])).strip()
        if chord != b["defaultChord"] or not enabled:
            lines.append(f"pcall(hl.unbind, {lua_str(b['defaultChord'])})")
        if enabled and chord:
            lines.append(f"pcall(hl.unbind, {lua_str(chord)})")
            lines.append(f"hl.bind({lua_str(chord)}, {b['lua']})")
    for c in state["custom"]:
        enabled = c.get("enabled", True) is not False
        chord = str(c.get("chord", "")).strip()
        cmd = str(c.get("command", "")).strip()
        if enabled and chord and cmd:
            lines.append(f"pcall(hl.unbind, {lua_str(chord)})")
            lines.append(f"hl.bind({lua_str(chord)}, hl.dsp.exec_cmd({lua_str(cmd)}))")
    atomic_write(OUT_LUA, "\n".join(lines) + "\n")


def hypr_eval(code):
    if not code or not os.environ.get("HYPRLAND_INSTANCE_SIGNATURE"):
        return
    try:
        subprocess.run(
            ["hyprctl", "eval", code],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=2,
            check=False,
        )
    except Exception:
        pass


def rebind_live(old_chord, new_chord, lua_action, enabled):
    live = []
    if old_chord:
        live.append(f"pcall(hl.unbind, {lua_str(old_chord)})")
    if enabled and new_chord and lua_action:
        live.append(f"pcall(hl.unbind, {lua_str(new_chord)})")
        live.append(f"hl.bind({lua_str(new_chord)}, {lua_action})")
    hypr_eval("; ".join(live))


def build_list(state):
    out = []
    overrides = state["overrides"]
    for b in BUILTINS:
        ov = overrides.get(b["id"]) or {}
        def_en = b["defaultEnabled"]
        enabled = ov.get("enabled", def_en) is not False
        chord = str(ov.get("chord", b["defaultChord"])).strip()
        out.append({
            "id": b["id"],
            "category": b["category"],
            "title": b["title"],
            "action": b["title"],
            "defaultChord": b["defaultChord"],
            "chord": chord,
            "enabled": enabled,
            "modified": (chord != b["defaultChord"]) or (enabled != def_en),
            "custom": False,
            "command": "",
        })
    for c in state["custom"]:
        cid = str(c.get("id", "")).strip()
        if not cid:
            continue
        title = str(c.get("title", "Custom Shortcut")).strip() or "Custom Shortcut"
        chord = str(c.get("chord", "")).strip()
        out.append({
            "id": cid,
            "category": "App Shortcuts",
            "title": title,
            "action": title,
            "defaultChord": chord,
            "chord": chord,
            "enabled": c.get("enabled", True) is not False,
            "modified": False,
            "custom": True,
            "command": str(c.get("command", "")).strip(),
        })
    return out


def main():
    args = sys.argv[1:]
    cmd = args[0] if args else "list"
    state = load_state()

    if cmd == "list":
        print(json.dumps(build_list(state)))
        return

    if cmd == "set":
        if len(args) < 4:
            sys.exit("usage: set <id> <chord> <enabled>")
        sid, new_chord = args[1], args[2].strip()
        new_enabled = args[3].lower() in ("1", "true", "yes", "on")

        if sid in BUILTIN_BY_ID:
            b = BUILTIN_BY_ID[sid]
            prev = state["overrides"].get(sid) or {}
            old_chord = str(prev.get("chord", b["defaultChord"])).strip()
            if new_chord == b["defaultChord"] and new_enabled == b["defaultEnabled"]:
                state["overrides"].pop(sid, None)
            else:
                state["overrides"][sid] = {"chord": new_chord, "enabled": new_enabled}
            write_state_and_lua(state)
            rebind_live(old_chord, new_chord, b["lua"], new_enabled)
        else:
            for c in state["custom"]:
                if c.get("id") == sid:
                    old_chord = str(c.get("chord", "")).strip()
                    c["chord"] = new_chord
                    c["enabled"] = new_enabled
                    write_state_and_lua(state)
                    action = f"hl.dsp.exec_cmd({lua_str(c['command'])})" if c.get("command") else ""
                    rebind_live(old_chord, new_chord, action, new_enabled)
                    break
        print(json.dumps(build_list(state)))
        return

    if cmd == "add":
        if len(args) < 4:
            sys.exit("usage: add <title> <chord> <command>")
        title, chord, exec_cmd = args[1].strip(), args[2].strip(), args[3].strip()
        if not title or not exec_cmd:
            sys.exit("title and command are required")
        state["custom"].append({
            "id": f"custom.{int(time.time() * 1000)}",
            "title": title,
            "chord": chord,
            "command": exec_cmd,
            "enabled": True,
        })
        write_state_and_lua(state)
        rebind_live("", chord, f"hl.dsp.exec_cmd({lua_str(exec_cmd)})", True)
        print(json.dumps(build_list(state)))
        return

    if cmd == "remove":
        if len(args) < 2:
            sys.exit("usage: remove <id>")
        sid = args[1]
        kept, removed_chord = [], ""
        for c in state["custom"]:
            if c.get("id") == sid:
                removed_chord = str(c.get("chord", "")).strip()
            else:
                kept.append(c)
        state["custom"] = kept
        write_state_and_lua(state)
        if removed_chord:
            hypr_eval(f"pcall(hl.unbind, {lua_str(removed_chord)})")
        print(json.dumps(build_list(state)))
        return

    if cmd == "restore":
        live = []
        for sid, ov in list(state["overrides"].items()):
            b = BUILTIN_BY_ID.get(sid)
            if not b:
                continue
            old_chord = str(ov.get("chord", b["defaultChord"])).strip()
            if old_chord and old_chord != b["defaultChord"]:
                live.append(f"pcall(hl.unbind, {lua_str(old_chord)})")
            live.append(f"pcall(hl.unbind, {lua_str(b['defaultChord'])})")
            if b["defaultEnabled"]:
                live.append(f"hl.bind({lua_str(b['defaultChord'])}, {b['lua']})")
        state["overrides"] = {}
        write_state_and_lua(state)
        hypr_eval("; ".join(live))
        print(json.dumps(build_list(state)))
        return

    sys.exit(f"unknown command: {cmd}")


if __name__ == "__main__":
    main()
PY
