#!/bin/sh
# Hyprland accessibility helper; applies live via hyprctl eval/setcursor and
# persists to $XDG_STATE_HOME/lerp/a11y.env for 85-accessibility.lua.
set -eu

HERE=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/_common.sh"

STATE_DIR="${XDG_STATE_HOME:-$HOME/.local/state}/lerp"
STATE_FILE="$STATE_DIR/a11y.env"

hypr_ok() {
    command -v hyprctl >/dev/null 2>&1 || return 1
    [ -n "${HYPRLAND_INSTANCE_SIGNATURE:-}" ] || return 1
    timeout 2 hyprctl -j getoption cursor:zoom_factor >/dev/null 2>&1
}

hypr_eval() {
    timeout 2 hyprctl eval "$1" >/dev/null 2>&1
}

hypr_opt() {
    timeout 2 hyprctl -j getoption "$1" 2>/dev/null || true
}

json_field() {
    if command -v jq >/dev/null 2>&1; then
        jq -r ".$1 // empty" 2>/dev/null || true
    else
        sed -n "s/.*\"$1\"[[:space:]]*:[[:space:]]*\"\?\([^\",}]*\)\"\?.*/\1/p" | head -n 1
    fi
}

json_bool_01() {
    case "$(hypr_json_bool)" in
        true) printf '1\n' ;;
        false) printf '0\n' ;;
    esac
}

cmd_status() {
    zoom_kbd=$(state_get zoom_kbd 0)
    zoom_scroll=$(state_get zoom_scroll 0)
    zoom_mod=$(state_get zoom_mod CTRL)
    invert_mode=$(state_get invert_mode smart)
    invert_state=$(state_get invert 0)
    borders_state=$(state_get show_borders 0)

    cursor_size=24
    cursor_theme=Adwaita
    if command -v gsettings >/dev/null 2>&1; then
        cs=$(timeout 2 gsettings get org.gnome.desktop.interface cursor-size 2>/dev/null | tr -d "' " || true)
        case "$cs" in ''|*[!0-9]*) ;; *) cursor_size=$cs ;; esac
        ct=$(timeout 2 gsettings get org.gnome.desktop.interface cursor-theme 2>/dev/null | tr -d "'" || true)
        [ -n "$ct" ] && cursor_theme=$ct
    fi

    if hypr_ok; then
        zf=$(hypr_opt cursor:zoom_factor | json_field float)
        [ -n "$zf" ] || zf=1.0
        zr=$(hypr_opt cursor:zoom_rigid | json_bool_01)
        [ -n "$zr" ] || zr=0
        sh_path=$(hypr_opt decoration:screen_shader | json_field str)
        bs=$(hypr_opt general:border_size | json_field int)
        [ -n "$bs" ] || bs=1
        case "$sh_path" in
            *a11y-invert-smart.glsl) invert_state=1; invert_mode=smart ;;
            *a11y-invert.glsl) invert_state=1; invert_mode=classic ;;
            ""|"[[EMPTY]]") invert_state=0 ;;
        esac
        if [ "$bs" -ge 2 ] 2>/dev/null; then borders_state=1; else borders_state=0; fi
        hypr=1
    else
        hypr=0
        zf=1.0
        zr=$(state_get zoom_rigid 0)
        sh_path=""
        bs=1
    fi

    cat <<EOF
hypr=$hypr
zoom=$zf
zoom_rigid=$zr
shader=$sh_path
border_size=$bs
zoom_kbd=$zoom_kbd
zoom_scroll=$zoom_scroll
zoom_mod=$zoom_mod
invert=$invert_state
invert_mode=$invert_mode
show_borders=$borders_state
cursor_size=$cursor_size
cursor_theme=$cursor_theme
EOF
}

cmd_zoom_set() {
    val=$(awk -v v="${1:-1.0}" 'BEGIN { if (v < 1.0) v = 1.0; if (v > 8.0) v = 8.0; printf "%.2f", v }')
    hypr_ok || exit 1
    hypr_eval "hl.config({ cursor = { zoom_factor = $val } })"
}

cmd_zoom_step() {
    hypr_ok || exit 1
    cur=$(hypr_opt cursor:zoom_factor | json_field float)
    next=$(awk -v c="${cur:-1.0}" -v d="${1:-0.25}" 'BEGIN { n = c + d; if (n < 1.0) n = 1.0; if (n > 8.0) n = 8.0; printf "%.2f", n }')
    hypr_eval "hl.config({ cursor = { zoom_factor = $next } })"
}

cmd_zoom_toggle() {
    hypr_ok || exit 1
    cur=$(hypr_opt cursor:zoom_factor | json_field float)
    next=$(awk -v c="${cur:-1.0}" 'BEGIN { printf (c > 1.05 ? "1.00" : "2.00") }')
    hypr_eval "hl.config({ cursor = { zoom_factor = $next } })"
}

cmd_zoom_rigid() {
    on=${1:-0}
    [ "$on" = "1" ] && b=true || b=false
    state_set zoom_rigid "$on"
    if hypr_ok; then
        hypr_eval "hl.config({ cursor = { zoom_rigid = $b } })"
    fi
}

cmd_zoom_binds() {
    kbd=${1:-0}; scroll=${2:-0}; mod=${3:-CTRL}
    case "$mod" in CTRL|ALT|SUPER) ;; *) mod=CTRL ;; esac
    old_mod=$(state_get zoom_mod CTRL)
    state_set zoom_kbd "$kbd"
    state_set zoom_scroll "$scroll"
    state_set zoom_mod "$mod"

    hypr_ok || return 0
    for b in "ALT + SUPER + 8" "ALT + SUPER + equal" "ALT + SUPER + minus"; do
        hypr_eval "hl.unbind(\"$b\")" || true
    done
    for m in "$old_mod" CTRL ALT SUPER; do
        hypr_eval "hl.unbind(\"$m + mouse_up\")" || true
        hypr_eval "hl.unbind(\"$m + mouse_down\")" || true
    done
    helper_esc=$(lua_str "$(shell_quote "$HERE/a11y-hypr.sh")")
    if [ "$kbd" = "1" ]; then
        hypr_eval "hl.bind(\"ALT + SUPER + 8\", hl.dsp.exec_cmd(\"sh $helper_esc zoom-toggle\"))" || true
        hypr_eval "hl.bind(\"ALT + SUPER + equal\", hl.dsp.exec_cmd(\"sh $helper_esc zoom-step 0.5\"))" || true
        hypr_eval "hl.bind(\"ALT + SUPER + minus\", hl.dsp.exec_cmd(\"sh $helper_esc zoom-step -0.5\"))" || true
    fi
    if [ "$scroll" = "1" ]; then
        hypr_eval "hl.bind(\"$mod + mouse_up\", hl.dsp.exec_cmd(\"sh $helper_esc zoom-step 0.25\"))" || true
        hypr_eval "hl.bind(\"$mod + mouse_down\", hl.dsp.exec_cmd(\"sh $helper_esc zoom-step -0.25\"))" || true
    fi
}

cmd_shader_set() {
    case "${1:-off}" in
        smart) state_set invert 1; state_set invert_mode smart; shader="$HERE/a11y-invert-smart.glsl" ;;
        classic) state_set invert 1; state_set invert_mode classic; shader="$HERE/a11y-invert.glsl" ;;
        off) state_set invert 0; shader="" ;;
        *) exit 2 ;;
    esac
    if hypr_ok; then
        shader_esc=$(lua_str "$shader")
        hypr_eval "hl.config({ decoration = { screen_shader = \"$shader_esc\" } })"
    fi
}

cmd_invert_toggle() {
    if [ "$(state_get invert 0)" = "1" ]; then
        cmd_shader_set off
    else
        mode=$(state_get invert_mode smart)
        case "$mode" in smart|classic) ;; *) mode=smart ;; esac
        cmd_shader_set "$mode"
    fi
}

cmd_borders_set() {
    on=${1:-0}
    state_set show_borders "$on"
    hypr_ok || return 0
    if [ "$on" = "1" ]; then
        hypr_eval 'hl.config({ general = { border_size = 2, ["col.active_border"] = "rgba(ffffffcc)", ["col.inactive_border"] = "rgba(ffffff55)" } })' || true
    else
        hypr_eval 'hl.config({ general = { border_size = 1, ["col.active_border"] = "rgba(ffffff2a)", ["col.inactive_border"] = "rgba(ffffff1c)" } })' || true
    fi
}

cmd_cursor_size() {
    size=${1:-24}
    case "$size" in ''|*[!0-9]*) exit 2 ;; esac
    [ "$size" -lt 16 ] && size=16
    [ "$size" -gt 96 ] && size=96
    theme=Adwaita
    if command -v gsettings >/dev/null 2>&1; then
        timeout 2 gsettings set org.gnome.desktop.interface cursor-size "$size" >/dev/null 2>&1 || true
        ct=$(timeout 2 gsettings get org.gnome.desktop.interface cursor-theme 2>/dev/null | tr -d "'" || true)
        [ -n "$ct" ] && theme=$ct
    fi
    hypr_ok && timeout 2 hyprctl setcursor "$theme" "$size" >/dev/null 2>&1 || true
}

case "${1:-status}" in
    status) cmd_status ;;
    zoom-set) shift; cmd_zoom_set "${1:-1.0}" ;;
    zoom-step) shift; cmd_zoom_step "${1:-0.25}" ;;
    zoom-toggle) cmd_zoom_toggle ;;
    zoom-rigid) shift; cmd_zoom_rigid "${1:-0}" ;;
    zoom-binds) shift; cmd_zoom_binds "${1:-0}" "${2:-0}" "${3:-CTRL}" ;;
    shader-set) shift; cmd_shader_set "${1:-off}" ;;
    invert-toggle) cmd_invert_toggle ;;
    borders-set) shift; cmd_borders_set "${1:-0}" ;;
    cursor-size) shift; cmd_cursor_size "${1:-24}" ;;
    *) exit 2 ;;
esac
