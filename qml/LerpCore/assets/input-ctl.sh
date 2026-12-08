#!/bin/sh
# Input device helper (Hyprland input options, keyboard backlight, XKB layouts).
set -eu

cfg_home=${XDG_CONFIG_HOME:-$HOME/.config}
script_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
. "$script_dir/_common.sh"

hypr_live() {
    [ -n "${HYPRLAND_INSTANCE_SIGNATURE:-}" ] &&
        command -v hyprctl >/dev/null 2>&1
}

hypr_get() {
    hypr_live || return 1
    if [ "$2" = "bool" ]; then
        hyprctl getoption "$1" -j 2>/dev/null | hypr_json_bool
        return 0
    fi
    case "$2" in
        str)   pat='s/.*"str"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' ;;
        int)   pat='s/.*"int"[[:space:]]*:[[:space:]]*\(-\?[0-9][0-9]*\).*/\1/p' ;;
        float) pat='s/.*"float"[[:space:]]*:[[:space:]]*\(-\?[0-9.][0-9.]*\).*/\1/p' ;;
    esac
    hyprctl getoption "$1" -j 2>/dev/null | sed -n "$pat" | head -n1
}

hypr_apply_lua() {
    if ! hypr_live; then
        printf 'Hyprland session not running\n' >&2
        return 1
    fi
    hyprctl eval "$1" >/dev/null 2>&1 && return 0
    printf 'Failed to apply Hyprland input option\n' >&2
    return 1
}

read_lua_input_str() {
    for f in "$cfg_home/hypr/conf.d/99-local.lua" "$cfg_home/hypr/conf.d/60-input.lua"; do
        [ -r "$f" ] || continue
        v=$(sed -n "s/.*$1[[:space:]]*=[[:space:]]*\"\([^\"]*\)\".*/\1/p" "$f" | head -n1)
        if [ -n "$v" ]; then
            printf '%s' "$v"
            return 0
        fi
    done
    return 1
}

cmd_status() {
    hl="false"
    hypr_live && hl="true"

    kbd_avail="false"; kbd_dev=""; kbd_pct=0
    if command -v brightnessctl >/dev/null 2>&1; then
        line=$(brightnessctl -m --device='*kbd_backlight*' 2>/dev/null | head -n1 || true)
        if [ -n "$line" ]; then
            kbd_avail="true"
            kbd_dev=$(printf '%s' "$line" | cut -d, -f1)
            kbd_pct=$(printf '%s' "$line" | cut -d, -f4 | tr -dc '0-9')
            [ -n "$kbd_pct" ] || kbd_pct=0
        fi
    fi

    kb_layout=$(hypr_get "input:kb_layout" str 2>/dev/null || true)
    [ -n "$kb_layout" ] || kb_layout=$(read_lua_input_str "kb_layout" 2>/dev/null || true)
    if [ -z "$kb_layout" ] && command -v localectl >/dev/null 2>&1; then
        kb_layout=$(localectl status 2>/dev/null | sed -n 's/.*X11 Layout:[[:space:]]*\(.*\)/\1/p' | head -n1 || true)
    fi
    [ -n "$kb_layout" ] || kb_layout="us"

    kb_options=$(hypr_get "input:kb_options" str 2>/dev/null || true)
    [ -n "$kb_options" ] || kb_options=$(read_lua_input_str "kb_options" 2>/dev/null || true)

    left_handed="false"
    [ "$(hypr_get "input:left_handed" bool 2>/dev/null || true)" = "true" ] && left_handed="true"

    scroll_factor=$(hypr_get "input:scroll_factor" float 2>/dev/null || true)
    [ -n "$scroll_factor" ] || scroll_factor="1.0"

    accel_profile=$(hypr_get "input:accel_profile" str 2>/dev/null || true)
    [ -n "$accel_profile" ] || accel_profile=$(read_lua_input_str "accel_profile" 2>/dev/null || true)
    [ -n "$accel_profile" ] || accel_profile="flat"

    clickfinger="true"
    [ "$(hypr_get "input:touchpad:clickfinger_behavior" bool 2>/dev/null || true)" = "false" ] && clickfinger="false"

    tap_and_drag="true"
    [ "$(hypr_get "input:touchpad:tap-and-drag" bool 2>/dev/null || true)" = "false" ] && tap_and_drag="false"

    swipe_dist=$(hypr_get "gestures:workspace_swipe_distance" int 2>/dev/null || true)
    [ -n "$swipe_dist" ] || swipe_dist="700"

    swipe_enabled="true"
    if [ -r "$cfg_home/lerp/trackpad-swipe" ] && [ "$(tr -d ' \r\n' < "$cfg_home/lerp/trackpad-swipe")" = "false" ]; then
        swipe_enabled="false"
    fi

    kb_nav="true"
    if [ -r "$cfg_home/lerp/keyboard-nav" ] && [ "$(tr -d ' \r\n' < "$cfg_home/lerp/keyboard-nav")" = "false" ]; then
        kb_nav="false"
    fi

    printf '{"hyprland":%s,"kbdBacklight":{"available":%s,"device":"%s","percent":%s},"kbLayout":"%s","kbOptions":"%s","leftHanded":%s,"scrollFactor":%s,"accelProfile":"%s","clickfinger":%s,"tapAndDrag":%s,"swipeDistance":%s,"swipeEnabled":%s,"kbNav":%s}\n' \
        "$hl" \
        "$kbd_avail" "$(json_escape "$kbd_dev")" "$kbd_pct" \
        "$(json_escape "$kb_layout")" "$(json_escape "$kb_options")" \
        "$left_handed" "$scroll_factor" "$(json_escape "$accel_profile")" \
        "$clickfinger" "$tap_and_drag" "$swipe_dist" "$swipe_enabled" "$kb_nav"
}

cmd_layouts_list() {
    evdev="/usr/share/X11/xkb/rules/evdev.lst"
    printf '['
    first=1
    if [ -r "$evdev" ]; then
        awk '
            /^! layout/ { f=1; next }
            /^! / { f=0 }
            f && NF >= 2 {
                code = $1
                sub(/^[[:space:]]*[^[:space:]]+[[:space:]]+/, "")
                gsub(/\\/, "\\\\")
                gsub(/"/, "\\\"")
                printf "%s{\"code\":\"%s\",\"name\":\"%s\"}", (n++ ? "," : ""), code, $0
            }
        ' "$evdev"
    elif command -v localectl >/dev/null 2>&1; then
        localectl list-x11-keymap-layouts 2>/dev/null | while IFS= read -r code; do
            [ -n "$code" ] || continue
            [ "$first" -eq 1 ] && first=0 || printf ','
            esc=$(json_escape "$code")
            printf '{"code":"%s","name":"%s"}' "$esc" "$esc"
        done
    else
        printf '{"code":"us","name":"English (US)"},{"code":"gb","name":"English (UK)"},{"code":"ara","name":"Arabic"},{"code":"de","name":"German"},{"code":"es","name":"Spanish"},{"code":"fr","name":"French"},{"code":"ru","name":"Russian"},{"code":"jp","name":"Japanese"}'
    fi
    printf ']\n'
}

cmd_kbd_backlight() {
    pct=$(printf '%s' "${1:-}" | tr -dc '0-9')
    [ -n "$pct" ] || { printf 'Invalid brightness\n' >&2; exit 2; }
    [ "$pct" -gt 100 ] && pct=100
    command -v brightnessctl >/dev/null 2>&1 || { printf 'brightnessctl not installed\n' >&2; exit 1; }
    brightnessctl -q --device='*kbd_backlight*' set "${pct}%"
}

cmd_set_layout() {
    val="${1:-}"
    case "$val" in
        ''|*[!a-zA-Z0-9_,+-]*) printf 'Invalid keyboard layout value\n' >&2; exit 2 ;;
    esac
    hypr_apply_lua "hl.config({ input = { kb_layout = \"$val\" } })"
}

cmd_set_options() {
    val="${1:-}"
    case "$val" in
        *[!a-zA-Z0-9_,:+-]*) printf 'Invalid XKB options value\n' >&2; exit 2 ;;
    esac
    hypr_apply_lua "hl.config({ input = { kb_options = \"$val\" } })"
}

cmd_set_mouse() {
    key="${1:-}"; val="${2:-}"
    case "$key" in
        left_handed)
            case "$val" in
                true|false) hypr_apply_lua "hl.config({ input = { left_handed = $val } })" ;;
                *) exit 2 ;;
            esac
            ;;
        scroll_factor)
            case "$val" in ''|*[!0-9.]*) exit 2 ;; esac
            hypr_apply_lua "hl.config({ input = { scroll_factor = $val } })"
            ;;
        accel_profile)
            case "$val" in
                flat|adaptive|"") hypr_apply_lua "hl.config({ input = { accel_profile = \"$val\" } })" ;;
                *) exit 2 ;;
            esac
            ;;
        *) exit 2 ;;
    esac
}

cmd_set_touchpad() {
    key="${1:-}"; val="${2:-}"
    case "$key" in
        clickfinger_behavior)
            case "$val" in
                true|false) hypr_apply_lua "hl.config({ input = { touchpad = { clickfinger_behavior = $val } } })" ;;
                *) exit 2 ;;
            esac
            ;;
        tap_and_drag)
            case "$val" in
                true|false) hypr_apply_lua "hl.config({ input = { touchpad = { tap_and_drag = $val } } })" ;;
                *) exit 2 ;;
            esac
            ;;
        workspace_swipe_distance)
            case "$val" in ''|*[!0-9]*) exit 2 ;; esac
            hypr_apply_lua "hl.config({ gestures = { workspace_swipe_distance = $val } })"
            ;;
        workspace_swipe)
            mkdir -p "$cfg_home/lerp"
            case "$val" in
                true)
                    printf 'true\n' > "$cfg_home/lerp/trackpad-swipe"
                    hypr_apply_lua 'hl.gesture({ fingers = 3, direction = "horizontal", action = "workspace" })' || true
                    ;;
                false)
                    printf 'false\n' > "$cfg_home/lerp/trackpad-swipe"
                    hypr_apply_lua 'hl.config({ gestures = { workspace_swipe_distance = 99999 } })' || true
                    ;;
                *) exit 2 ;;
            esac
            ;;
        *) exit 2 ;;
    esac
}

cmd_set_kbnav() {
    val="${1:-}"
    case "$val" in
        true|false)
            mkdir -p "$cfg_home/lerp"
            printf '%s\n' "$val" > "$cfg_home/lerp/keyboard-nav"
            if command -v gsettings >/dev/null 2>&1; then
                gsettings set org.gnome.desktop.interface toolkit-accessibility "$val" 2>/dev/null || true
            fi
            ;;
        *) exit 2 ;;
    esac
}

case "${1:-}" in
    status) cmd_status ;;
    layouts-list) cmd_layouts_list ;;
    kbd-backlight) cmd_kbd_backlight "${2:-}" ;;
    set-layout) cmd_set_layout "${2:-}" ;;
    set-options) cmd_set_options "${2:-}" ;;
    set-mouse) cmd_set_mouse "${2:-}" "${3:-}" ;;
    set-touchpad) cmd_set_touchpad "${2:-}" "${3:-}" ;;
    set-kbnav) cmd_set_kbnav "${2:-}" ;;
    *)
        printf 'usage: %s status|layouts-list|kbd-backlight|set-layout|set-options|set-mouse|set-touchpad|set-kbnav\n' "$0" >&2
        exit 2
        ;;
esac
