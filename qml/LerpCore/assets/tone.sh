#!/bin/sh
# Measure "<brightness> <spread>" (0..1) of a screen region for auto-contrast.
# Usage: tone.sh SCALE X Y W H [IX IY IW IH] | tone.sh --check
# Exit codes: 1=temp file, 2=grim missing, 3=grim/reader error, 4=args, 5=parse.
fail() {
    code=$1; shift
    echo "tone: $*" >&2
    exit "$code"
}

tone_dev() {
    if [ -n "${LERP_DEV:-}" ] && [ -x "$LERP_DEV" ]; then
        printf '%s' "$LERP_DEV"
        return 0
    fi
    if command -v lerp-dev >/dev/null 2>&1; then
        command -v lerp-dev
        return 0
    fi
    if [ -n "${LERP_DIR:-}" ] && [ -x "$LERP_DIR/build/tools/lerp-dev" ]; then
        printf '%s' "$LERP_DIR/build/tools/lerp-dev"
        return 0
    fi
    return 1
}

if [ "${1:-}" = "--check" ]; then
    command -v grim >/dev/null 2>&1 || fail 2 "grim is not installed (auto-contrast needs grim)"
    if command -v magick >/dev/null 2>&1; then
        echo "ok grim=1 image=magick"
        exit 0
    fi
    tone_dev >/dev/null 2>&1 || fail 3 "no image reader: install ImageMagick 7 (magick)"
    echo "ok grim=1 image=lerp-dev"
    exit 0
fi

t=$(mktemp "${XDG_RUNTIME_DIR:-${TMPDIR:-/tmp}}/lerp-tone.XXXXXX") || fail 1 "could not create a temporary file"
e="$t.err"
trap 'rm -f "$t" "$e"' EXIT
s=${1:-0.1}; X=$2; Y=$3; W=$4; H=$5
[ -n "$W" ] && [ -n "$H" ] || fail 4 "usage: tone.sh SCALE X Y W H [IX IY IW IH]"
command -v grim >/dev/null 2>&1 || fail 2 "grim is not installed (auto-contrast needs grim)"
if ! grim -t ppm -s "$s" -g "$X,$Y ${W}x$H" "$t" 2>"$e"; then
    msg=$(tail -n 1 "$e" 2>/dev/null)
    fail 3 "grim failed to capture the bar strip${msg:+: $msg}"
fi

if command -v magick >/dev/null 2>&1; then
    L='0.2126*mean.r+0.7152*mean.g+0.0722*mean.b'
    D='0.2126*standard_deviation.r+0.7152*standard_deviation.g+0.0722*standard_deviation.b'
    # Median filter keeps thin bar text from skewing background brightness.
    mo=$(magick "$t" -statistic Median 3x3 -format "%[fx:$L]" info: 2>/dev/null) || fail 5 "ImageMagick could not read the capture"
    sd=$(magick "$t" -format "%[fx:$D]" info: 2>/dev/null) || fail 5 "ImageMagick could not read the capture"
    # Exclude the open panel's inner rect so its own glass does not feed back.
    if [ -n "$9" ] && [ "$8" -gt 0 ] 2>/dev/null; then
        iw=$(magick "$t" -format '%w %h' info: 2>/dev/null)
        geo=$(awk -v iw="$iw" -v X="$X" -v Y="$Y" -v W="$W" -v H="$H" -v ix="$6" -v iy="$7" -v w="$8" -v h="$9" 'BEGIN {
            split(iw, a, " "); rx = a[1] / W; ry = a[2] / H;
            cx = int((ix - X) * rx); cy = int((iy - Y) * ry); cw = int(w * rx); ch = int(h * ry);
            if (cx < 0) { cw += cx; cx = 0 } if (cy < 0) { ch += cy; cy = 0 }
            if (cx + cw > a[1]) cw = a[1] - cx; if (cy + ch > a[2]) ch = a[2] - cy;
            print cw, ch, cx, cy, a[1], a[2] }')
        set -- $geo
        if [ "$1" -gt 0 ] 2>/dev/null && [ "$2" -gt 0 ] 2>/dev/null; then
            mi=$(magick "$t" -crop "${1}x${2}+${3}+${4}" +repage -statistic Median 3x3 -format "%[fx:$L]" info: 2>/dev/null)
            mo=$(awk -v mo="$mo" -v mi="$mi" -v a="$1" -v b="$2" -v W="$5" -v H="$6" 'BEGIN {
                tot = W * H; inn = a * b; if (tot - inn < tot * 0.08 || mi == "") { print mo; exit }
                print (mo * tot - mi * inn) / (tot - inn) }')
        fi
    fi
    echo "$mo $sd"
    exit 0
fi

dev=$(tone_dev) || fail 3 "no image reader: install ImageMagick 7 (magick)"
shift
"$dev" tone "$t" "$@" || fail 5 "the image reader could not parse the capture (exit $?)"
