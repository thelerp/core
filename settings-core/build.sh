#!/bin/sh
# Build the SettingsCore, LerpFiles, LerpPlugins, LerpSystem, and LerpSettingsBackend QML modules and, optionally, stage them for the shell.
#
#   settings-core/build.sh                     # build with the QtTest suites
#   settings-core/build.sh --clean             # remove build/ first
#   settings-core/build.sh --no-tests          # installer path
#   settings-core/build.sh --prefix DIR        # copy the QML modules to DIR
#   settings-core/build.sh --test              # run ctest after building
#   settings-core/build.sh --schema-dir DIR    # defaults.json/schema.json source
#
# The usual staging prefix is:
#   ${XDG_DATA_HOME:-$HOME/.local/share}/lerp/qml
# and the shell then needs QML_IMPORT_PATH set to that prefix.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
build_dir="$root/build"
prefix=""
schema_dir="${LERP_SCHEMA_DIR:-}"
clean=0
run_tests=0
build_tests=ON

while [ $# -gt 0 ]; do
    case "$1" in
        --clean) clean=1 ;;
        --no-tests) build_tests=OFF ;;
        --test) run_tests=1 ;;
        --prefix|--build-dir|--schema-dir)
            [ $# -ge 2 ] || { echo "build.sh: $1 needs a directory" >&2; exit 2; }
            case "$1" in
                --prefix) prefix=$2 ;;
                --build-dir) build_dir=$2 ;;
                --schema-dir) schema_dir=$2 ;;
            esac
            shift
            ;;
        -h|--help)
            sed -n '2,/^set -eu/p' "$0" | sed -n 's/^# \{0,1\}//p'
            exit 0
            ;;
        *)
            echo "build.sh: unknown argument: $1" >&2
            exit 2
            ;;
    esac
    shift
done

for tool in cmake ninja; do
    command -v "$tool" >/dev/null 2>&1 || { echo "build.sh: $tool not found" >&2; exit 1; }
done

if [ "$clean" = 1 ]; then
    rm -rf "$build_dir"
fi

# Fall back to the local checkout or installed LerpCore QML tree if --schema-dir is unset.
if [ -z "$schema_dir" ]; then
    for candidate in \
        "$root/../qml/LerpCore/settings/schema" \
        "${XDG_DATA_HOME:-$HOME/.local/share}/lerp/qml/LerpCore/settings/schema"; do
        if [ -f "$candidate/defaults.json" ]; then
            schema_dir=$candidate
            break
        fi
    done
fi
if [ -z "$schema_dir" ] || [ ! -f "$schema_dir/defaults.json" ]; then
    echo "build.sh: cannot find defaults.json/schema.json; pass --schema-dir DIR" >&2
    exit 1
fi

cpus=$(nproc)
jobs=${LERP_BUILD_JOBS:-$(( cpus > 4 ? cpus / 2 : 2 ))}
nice_cmd=""
command -v nice >/dev/null 2>&1 && nice_cmd="nice -n 19"
command -v ionice >/dev/null 2>&1 && nice_cmd="$nice_cmd ionice -c 3"

extra_cmake=""
if command -v ccache >/dev/null 2>&1; then
    extra_cmake="$extra_cmake -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache"
fi
if command -v mold >/dev/null 2>&1; then
    extra_cmake="$extra_cmake -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=mold -DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=mold"
fi

# shellcheck disable=SC2086
cmake -S "$root" -B "$build_dir" -G Ninja \
    -DCMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE:-RelWithDebInfo}" \
    -DSETTINGSCORE_BUILD_TESTS="$build_tests" \
    -DSETTINGSCORE_SCHEMA_DIR="$schema_dir" \
    $extra_cmake
# shellcheck disable=SC2086
$nice_cmd ninja -C "$build_dir" -j"$jobs" -l"${jobs}.0"

if [ "$run_tests" = 1 ] && [ "$build_tests" = ON ]; then
    ctest --test-dir "$build_dir" --output-on-failure
fi

if [ -n "$prefix" ]; then
    mkdir -p "$prefix"
    # Atomically swap each built QML module into $prefix.
    for module in SettingsCore LerpFiles LerpPlugins LerpSystem LerpSettingsBackend; do
        tmp="$prefix/.$module.tmp.$$"
        old="$prefix/.$module.old.$$"
        rm -rf "$tmp" "$old"
        cp -a "$build_dir/qml/$module" "$tmp"
        [ -e "$prefix/$module" ] && mv "$prefix/$module" "$old"
        if ! mv "$tmp" "$prefix/$module"; then
            [ -e "$old" ] && mv "$old" "$prefix/$module"
            echo "build.sh: could not stage $module into $prefix" >&2
            exit 1
        fi
        rm -rf "$old"
        printf '%s installed to %s\n' "$module" "$prefix/$module"
    done
fi

printf 'SettingsCore built in %s\n' "$build_dir"
