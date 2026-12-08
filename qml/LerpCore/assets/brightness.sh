#!/bin/sh

usage() {
    printf 'Usage: %s {get|set <1-100>}\n' "$0" >&2
    exit 2
}

HERE=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
# shellcheck source=_common.sh
. "$HERE/_common.sh"

CACHE_DIR=$(lerp_runtime_dir)
CACHE="$CACHE_DIR/lerp-ddc-displays"

detect_ddc_displays() {
    if [ ! -s "$CACHE" ]; then
        mkdir -p -- "$CACHE_DIR" 2>/dev/null || return 1
        tmp=$(mktemp "$CACHE_DIR/.lerp-ddc-displays.XXXXXX" 2>/dev/null) || return 1
        if ddcutil detect --brief 2>/dev/null | awk '/^Display [0-9]+/ { print $2 }' > "$tmp"; then
            chmod 600 "$tmp" 2>/dev/null || true
            mv -f -- "$tmp" "$CACHE" || { rm -f -- "$tmp"; return 1; }
        else
            rm -f -- "$tmp"
            return 1
        fi
    fi
}

get_backlight_line() {
    if command -v brightnessctl >/dev/null 2>&1; then
        brightnessctl -m -c backlight 2>/dev/null | head -n 1
    fi
}

cmd_get() {
    bl_line=$(get_backlight_line)
    if [ -n "$bl_line" ]; then
        pct=$(printf '%s\n' "$bl_line" | awk -F, '
            {
                gsub(/%/, "", $4)
                if ($4 ~ /^[0-9]+$/) print $4
                else print 50
            }
        ')
        printf 'bl %s\n' "${pct:-50}"
        return 0
    fi

    if command -v ddcutil >/dev/null 2>&1; then
        detect_ddc_displays
        first_disp=$(head -n 1 "$CACHE" 2>/dev/null | tr -cd '0-9')
        if [ -n "$first_disp" ]; then
            vcp=$(ddcutil --display "$first_disp" getvcp 10 -t --sleep-multiplier .1 2>/dev/null)
            pct=$(printf '%s\n' "$vcp" | awk '
                $1 == "VCP" && $2 == "10" && $3 == "C" && $5 > 0 {
                    printf "%d\n", int($4 * 100 / $5)
                    exit
                }
            ')
            if [ -n "$pct" ]; then
                printf 'ddc %s\n' "$pct"
                return 0
            fi
        fi
        rm -f "$CACHE"
    fi

    printf 'none 50\n'
    return 0
}

cmd_set() {
    v=$(printf '%s' "$1" | tr -cd '0-9')
    [ -n "$v" ] || exit 1
    v=$(printf '%s' "$v" | sed 's/^0*//')
    [ -n "$v" ] || v=0
    if [ "$v" -lt 1 ]; then
        v=1
    elif [ "$v" -gt 100 ]; then
        v=100
    fi

    bl_line=$(get_backlight_line)
    if [ -n "$bl_line" ]; then
        brightnessctl -q -c backlight set "${v}%" >/dev/null 2>&1 || exit 1
        return 0
    fi

    if command -v ddcutil >/dev/null 2>&1; then
        detect_ddc_displays
        if [ ! -s "$CACHE" ]; then
            rm -f "$CACHE"
            exit 1
        fi
        pids=""
        while IFS= read -r raw_disp; do
            disp=$(printf '%s' "$raw_disp" | tr -cd '0-9')
            [ -n "$disp" ] || continue
            ddcutil --display "$disp" setvcp 10 "$v" --noverify --sleep-multiplier .1 >/dev/null 2>&1 &
            pids="$pids $!"
        done < "$CACHE"
        [ -n "$pids" ] || exit 1
        ok=0
        for pid in $pids; do
            if wait "$pid"; then
                ok=1
            fi
        done
        [ "$ok" -eq 1 ] && return 0
        exit 1
    fi

    exit 1
}

case "$1" in
    get)
        [ "$#" -eq 1 ] || usage
        cmd_get
        ;;
    set)
        [ "$#" -eq 2 ] || usage
        cmd_set "$2"
        ;;
    *)
        usage
        ;;
esac
