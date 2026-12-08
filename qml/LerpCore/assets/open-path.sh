#!/bin/bash

notify_user() {
    if command -v notify-send >/dev/null 2>&1; then
        notify-send -a Lerp "$1" "$2"
    fi
}

open_with_system() {
    local p="$1"
    if command -v xdg-open >/dev/null 2>&1 && xdg-open "$p" >/dev/null 2>&1; then
        return 0
    fi
    if command -v gio >/dev/null 2>&1 && gio open "$p" >/dev/null 2>&1; then
        return 0
    fi
    return 1
}

target="$1"
if [ -z "$target" ]; then
    exit 1
fi

if [ ! -e "$target" ]; then
    notify_user "Can't open" "$target no longer exists"
    exit 1
fi

if [ -d "$target" ]; then
    if ! bash "$(dirname "$0")/open-folder.sh" "$target"; then
        notify_user "Can't open folder" "$target"
        exit 1
    fi
    exit 0
fi

case "${target,,}" in
    *.appimage)
        if [ -x "$target" ]; then
            if ! command -v fusermount3 >/dev/null 2>&1 && ! command -v fusermount >/dev/null 2>&1; then
                export APPIMAGE_EXTRACT_AND_RUN=1
            fi
            dir="$(dirname "$target")"
            base="$(basename "$target")"
            cd "$dir" || exit 1
            setsid "./$base" >/dev/null 2>&1 </dev/null &
            pid=$!
            sleep 0.5
            if ! kill -0 "$pid" 2>/dev/null && ! wait "$pid"; then
                notify_user "Can't run AppImage" "$target exited unexpectedly"
                exit 1
            fi
            exit 0
        fi
        if open_with_system "$target"; then
            exit 0
        fi
        notify_user "Can't run AppImage" "$target is not marked executable"
        exit 1
        ;;
    *.desktop)
        trusted=0
        if [ -x "$target" ]; then
            trusted=1
        elif command -v gio >/dev/null 2>&1 \
            && gio info -a metadata::trusted "$target" 2>/dev/null | grep -Eq 'metadata::trusted:[[:space:]]*true([[:space:]]|$)'; then
            trusted=1
        fi
        if [ "$trusted" -eq 1 ] && command -v gio >/dev/null 2>&1; then
            if gio launch "$target" >/dev/null 2>&1; then
                exit 0
            fi
            notify_user "Can't launch" "$target"
            exit 1
        fi
        ;;
esac

if open_with_system "$target"; then
    exit 0
fi

parent="$(dirname "$target")"
if open_with_system "$parent"; then
    notify_user "No app found for this file" "Opened its folder instead"
    exit 0
fi

notify_user "Can't open" "$target"
exit 1
