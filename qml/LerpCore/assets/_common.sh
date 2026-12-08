#!/bin/sh
# Shared helpers for LerpCore asset scripts (sourced, not executed directly).

state_get() {
    if [ -r "$STATE_FILE" ]; then
        val=$(awk -F= -v k="$1" '$1 == k { sub(/^[^=]*=/, ""); print; found=1 } END { if (!found) exit 1 }' "$STATE_FILE" 2>/dev/null || true)
        if [ -n "$val" ]; then
            printf '%s\n' "$val"
            return 0
        fi
    fi
    printf '%s\n' "$2"
}

state_set() {
    mkdir -p "$STATE_DIR"
    tmp="$STATE_FILE.tmp.$$"
    if [ -r "$STATE_FILE" ]; then
        awk -F= -v k="$1" '$1 != k { print }' "$STATE_FILE" > "$tmp" 2>/dev/null || : > "$tmp"
    else
        : > "$tmp"
    fi
    printf '%s=%s\n' "$1" "$2" >> "$tmp"
    mv -f "$tmp" "$STATE_FILE"
}

gs_ok() {
    command -v gsettings >/dev/null 2>&1 || return 1
    timeout 2 gsettings get "${1:-org.gnome.desktop.interface}" "${2:-cursor-blink}" >/dev/null 2>&1
}

json_escape() {
    printf '%s' "$1" | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' | tr -d '\r\n'
}

lua_str() {
    printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g'
}

shell_quote() {
    printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
}

lerp_runtime_dir() {
    if [ -n "${1:-}" ]; then
        printf '%s' "$1"
        return 0
    fi
    if [ -n "${XDG_RUNTIME_DIR:-}" ]; then
        printf '%s' "$XDG_RUNTIME_DIR"
        return 0
    fi
    _rd="${XDG_CACHE_HOME:-$HOME/.cache}/lerp/runtime"
    mkdir -p -- "$_rd" 2>/dev/null || true
    chmod 700 -- "$_rd" 2>/dev/null || true
    printf '%s' "$_rd"
}

hypr_json_bool() {
    _raw=$(cat)
    if command -v jq >/dev/null 2>&1; then
        printf '%s' "$_raw" | jq -r '
            if (.bool | type) == "boolean" then (if .bool then "true" else "false" end)
            elif (.int | type) == "number" then (if .int != 0 then "true" else "false" end)
            else empty end
        ' 2>/dev/null || true
        return 0
    fi
    _v=$(printf '%s\n' "$_raw" | sed -n 's/.*"bool"[[:space:]]*:[[:space:]]*\(true\|false\).*/\1/p' | head -n 1)
    if [ -n "$_v" ]; then
        printf '%s\n' "$_v"
        return 0
    fi
    _v=$(printf '%s\n' "$_raw" | sed -n 's/.*"int"[[:space:]]*:[[:space:]]*\(-\?[0-9][0-9]*\).*/\1/p' | head -n 1)
    case "$_v" in
        '') ;;
        0) printf 'false\n' ;;
        *) printf 'true\n' ;;
    esac
}

find_lerp_dev() {
    if [ -n "${LERP_DEV:-}" ]; then
        [ -x "$LERP_DEV" ] || return 1
        printf '%s\n' "$LERP_DEV"
        return 0
    fi
    if command -v lerp-dev >/dev/null 2>&1; then
        command -v lerp-dev
        return 0
    fi
    _here="${1:-${HERE:-}}"
    for _cand in \
        "${XDG_BIN_HOME:-$HOME/.local/bin}/lerp-dev" \
        "$HOME/.local/bin/lerp-dev" \
        "/opt/lerp/current/bin/lerp-dev" \
        "${LERP_DIR:+$LERP_DIR/build/tools/lerp-dev}" \
        "${_here:+$_here/../../../../lerp/build/tools/lerp-dev}" \
        "${_here:+$_here/../../../lerp/build/tools/lerp-dev}"; do
        if [ -n "$_cand" ] && [ -x "$_cand" ]; then
            printf '%s\n' "$_cand"
            return 0
        fi
    done
    return 1
}
