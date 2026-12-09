#!/bin/sh
# Enforces LERP's native module split, lazy-dlopen boundary, zero Qt private ABI,
# and non-blocking async read discipline across builds and QML sources.
set -eu

build_dir=${1:?usage: arch-contract.sh BUILD_DIR CORE_DIR}
core_dir=${2:?usage: arch-contract.sh BUILD_DIR CORE_DIR}
mac_dir=${LERP_MAC_DIR:-$core_dir/../mac}

for bin in liblerpsystem.so liblerpsettingsbackend.so libsettingscore.so lerp-syshelper; do
    path="$build_dir/$bin"
    [ -e "$path" ] || { echo "arch-contract: missing $path" >&2; exit 1; }
    priv_syms=$(nm -D "$path" 2>/dev/null | grep 'Qt_6_PRIVATE_API' || true)
    if nm -D "$path" 2>/dev/null | grep -q '__ubsan_'; then
        # UBSan vptr checks emit typeinfo RTTI references for Qt Wayland interfaces.
        priv_syms=$(printf '%s\n' "$priv_syms" | grep -v '_ZTI' || true)
    fi
    if [ -n "$priv_syms" ]; then
        echo "arch-contract: forbidden Qt_6_PRIVATE_API symbol in $bin" >&2
        exit 1
    fi
done

for lib in liblerpsystem.so liblerpsettingsbackend.so; do
    if readelf -d "$build_dir/$lib" | grep -E 'NEEDED' \
        | grep -Eq 'libcups|libsane|libalpm|libflatpak|libavcodec|libavutil'; then
        echo "arch-contract: forbidden heavy optional DT_NEEDED in $lib" >&2
        exit 1
    fi
done

if grep -rnE '^\s*import\s+LerpSettingsBackend\b' "$core_dir/qml/LerpCore/" >/dev/null 2>&1; then
    echo "arch-contract: LerpCore must never import LerpSettingsBackend" >&2
    exit 1
fi

if [ -d "$mac_dir/config/quickshell/Mac" ]; then
    if grep -rnE '^\s*import\s+LerpSettingsBackend\b' "$mac_dir/config/quickshell/Mac/" >/dev/null 2>&1; then
        echo "arch-contract: 24/7 shell must never import LerpSettingsBackend" >&2
        exit 1
    fi
fi

if [ -d "$mac_dir/config/quickshell/LerpSettings" ]; then
    sync_reads=$(
        { grep -rnE '\b(NetworkBridge|SystemdBridge|AccountsBridge|SecurityBridge|PowerBridge|PrintersBridge|UDisks2Bridge|A11yBridge|ShortcutsBridge|SystemInfo)\.[A-Za-z0-9_]+\(' \
            "$mac_dir/config/quickshell/LerpSettings/" || true; } \
        | grep -vE '\.(refresh|cancelPending|subscribe|set|add|remove|delete|create|activate|renew|apply|restore|btSet|revoke|cancel|mount|unmount|unlock|lock|eject|powerOff|speak|saveSpeech|detectPaperSize)' || true
    )
    if [ -n "$sync_reads" ]; then
        echo "arch-contract: synchronous bridge read found in LerpSettings:" >&2
        printf '%s\n' "$sync_reads" >&2
        exit 1
    fi
fi

echo "arch-contract: ok"
