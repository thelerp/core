#!/bin/sh
# Keyboard shortcuts manager: list | set | add | remove | restore.
# Persists to $XDG_CONFIG_HOME/lerp/shortcuts.{json,lua} and applies live via hyprctl eval.
set -eu

HERE=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
# shellcheck source=_common.sh
. "$HERE/_common.sh"

export LERP_ASSETS_DIR="$HERE"
_dev=$(find_lerp_dev "$HERE") || {
    printf '%s\n' "keyboard-shortcuts: lerp-dev not found (run tools/build-dev.sh or install.sh)" >&2
    exit 1
}
exec "$_dev" shortcuts "$@"
