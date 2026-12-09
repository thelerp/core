#!/bin/sh
# Install or uninstall lerp-syshelper, its D-Bus system bus files, and its Polkit policy.
#
#   syshelper/install-syshelper.sh [options]
#
#   --dry-run            print actions without modifying the filesystem
#   --uninstall          remove installed lerp-syshelper files
#   --prefix DIR         installation prefix (default: /usr)
#   --build-dir DIR      CMake build directory containing lerp-syshelper (default: ../build)
#   -h, --help           show this help message
set -eu

script_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
default_build_dir=$(CDPATH='' cd -- "$script_dir/.." && pwd)/build

dry_run=0
uninstall=0
prefix="/usr"
build_dir="$default_build_dir"

usage() {
    sed -n '2,/^set -eu/p' "$0" | sed -n 's/^# \{0,1\}//p'
}

while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run)
            dry_run=1
            ;;
        --uninstall)
            uninstall=1
            ;;
        --prefix|--build-dir)
            [ $# -ge 2 ] || { echo "install-syshelper.sh: $1 needs a directory" >&2; exit 2; }
            [ -n "$2" ] || { echo "install-syshelper.sh: $1 cannot be empty" >&2; exit 2; }
            case "$1" in
                --prefix) prefix=$2 ;;
                --build-dir) build_dir=$2 ;;
            esac
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "install-syshelper.sh: unknown argument: $1" >&2
            exit 2
            ;;
    esac
    shift
done

case "$prefix" in
    /*) ;;
    *)
        echo "install-syshelper.sh: --prefix must be an absolute path" >&2
        exit 2
        ;;
esac
nl='
'
cr=$(printf '\r')
case "$prefix" in
    *"$nl"*|*"$cr"*)
        echo "install-syshelper.sh: --prefix must not contain newline characters" >&2
        exit 2
        ;;
esac

base="$prefix"
while [ "$base" != "/" ] && case "$base" in */) true ;; *) false ;; esac; do
    base=${base%/}
done
if [ "$base" = "/" ]; then
    base=""
fi

libexec_dir="$base/libexec"

bin_dest="$libexec_dir/lerp-syshelper"
datadir="$base/share"
dbus_conf_dest="$datadir/dbus-1/system.d/org.lerp.SysHelper.conf"
dbus_svc_dest="$datadir/dbus-1/system-services/org.lerp.SysHelper.service"
polkit_dest="$datadir/polkit-1/actions/org.lerp.syshelper.policy"

if [ "$dry_run" -eq 0 ] && [ "$(id -u)" -ne 0 ]; then
    echo "install-syshelper.sh: root privileges are required (re-run with sudo or pass --dry-run)" >&2
    exit 1
fi

run_cmd() {
    if [ "$dry_run" -eq 1 ]; then
        printf '[dry-run]'
        for arg in "$@"; do
            printf ' %s' "$arg"
        done
        printf '\n'
        return 0
    fi
    "$@"
}

safe_install() {
    mode=$1
    src=$2
    dest=$3
    if [ "$dry_run" -eq 1 ]; then
        printf '[dry-run] install -D -m %s %s %s\n' "$mode" "$src" "$dest"
        return 0
    fi
    dest_dir=$(dirname -- "$dest")
    install -d "$dest_dir"
    tmp=$(mktemp "${dest}.tmp.XXXXXX")
    if ! install -m "$mode" "$src" "$tmp" || ! mv -f "$tmp" "$dest"; then
        rm -f "$tmp"
        echo "install-syshelper.sh: failed to install $dest" >&2
        exit 1
    fi
}

reload_dbus() {
    [ "$base" = "/usr" ] || [ -z "$base" ] || return 0
    if command -v dbus-send >/dev/null 2>&1; then
        if [ "$dry_run" -eq 1 ]; then
            printf '[dry-run] dbus-send --system --type=method_call --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.ReloadConfig\n'
        else
            dbus-send --system --type=method_call --dest=org.freedesktop.DBus \
                /org/freedesktop/DBus org.freedesktop.DBus.ReloadConfig >/dev/null 2>&1 || true
        fi
    elif command -v busctl >/dev/null 2>&1; then
        if [ "$dry_run" -eq 1 ]; then
            printf '[dry-run] busctl --system call org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus ReloadConfig\n'
        else
            busctl --system call org.freedesktop.DBus /org/freedesktop/DBus \
                org.freedesktop.DBus ReloadConfig >/dev/null 2>&1 || true
        fi
    elif command -v systemctl >/dev/null 2>&1; then
        if [ "$dry_run" -eq 1 ]; then
            printf '[dry-run] systemctl reload dbus\n'
        else
            systemctl reload dbus >/dev/null 2>&1 || true
        fi
    fi
}

if [ "$uninstall" -eq 1 ]; then
    run_cmd rm -f "$bin_dest" "$dbus_conf_dest" "$dbus_svc_dest" "$polkit_dest"
    reload_dbus
    exit 0
fi

bin_src="$build_dir/lerp-syshelper"
conf_src="$script_dir/org.lerp.SysHelper.conf"
policy_src="$script_dir/org.lerp.syshelper.policy"
svc_in="$script_dir/org.lerp.SysHelper.service.in"

for req in "$bin_src" "$conf_src" "$policy_src" "$svc_in"; do
    if [ ! -f "$req" ]; then
        echo "install-syshelper.sh: missing required file: $req" >&2
        exit 1
    fi
done
if [ ! -x "$bin_src" ]; then
    echo "install-syshelper.sh: binary is not executable: $bin_src" >&2
    exit 1
fi

safe_install 755 "$bin_src" "$bin_dest"
safe_install 644 "$conf_src" "$dbus_conf_dest"
safe_install 644 "$policy_src" "$polkit_dest"

if [ "$dry_run" -eq 1 ]; then
    printf '[dry-run] install -D -m 644 <generated service Exec=%s> %s\n' "$bin_dest" "$dbus_svc_dest"
else
    tmp_svc=$(mktemp "${TMPDIR:-/tmp}/org.lerp.SysHelper.service.XXXXXX")
    trap 'rm -f "$tmp_svc"' EXIT INT TERM
    while IFS= read -r line || [ -n "$line" ]; do
        case "$line" in
            Exec=@LERP_SYSHELPER_EXEC@) printf 'Exec=%s\n' "$bin_dest" ;;
            *) printf '%s\n' "$line" ;;
        esac
    done < "$svc_in" > "$tmp_svc"
    safe_install 644 "$tmp_svc" "$dbus_svc_dest"
    rm -f "$tmp_svc"
    trap - EXIT INT TERM
fi

reload_dbus
