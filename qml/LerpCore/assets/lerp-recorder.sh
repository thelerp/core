#!/bin/sh

HERE=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
# shellcheck source=_common.sh
. "$HERE/_common.sh"

is_recorder_pid() {
    case "${1:-}" in
        ''|*[!0-9]*) return 1 ;;
    esac
    case "$(cat "/proc/$1/comm" 2>/dev/null)" in
        wf-recorder|gpu-screen-reco*) return 0 ;;
    esac
    return 1
}

cmd_orphans() {
    { pgrep -x wf-recorder 2>/dev/null; pgrep -x gpu-screen-reco 2>/dev/null; } | while IFS= read -r pid; do
        [ -n "$pid" ] || continue
        parent=$(ps -o ppid= -p "$pid" 2>/dev/null | tr -d " ")
        name=$(ps -o comm= -p "$parent" 2>/dev/null | tr -d " ")
        case "$name" in systemd|init) kill -INT "$pid" 2>/dev/null ;; esac
    done
    exit 0
}

cmd_stop() {
    runtime=$(lerp_runtime_dir "${1:-}")
    pidfile="$runtime/lerp-recorder.pid"
    sent=0
    [ -f "$pidfile" ] && while IFS= read -r pid; do
        if is_recorder_pid "$pid" && kill -INT "$pid" 2>/dev/null; then
            sent=1
        fi
    done < "$pidfile"
    if [ "$sent" != 1 ]; then
        pkill -INT -x gpu-screen-reco 2>/dev/null || true
        pkill -INT -x wf-recorder 2>/dev/null || true
    fi
    exit 0
}

cmd_cleanup() {
    runtime=$(lerp_runtime_dir "${1:-}")
    multi=$2
    target=$3
    code=$4
    expected=$5
    log="$runtime/lerp-recorder.log"
    notify() { notify-send -a Lerp "$1" "$2"; }
    failure_body() {
        command -v gpu-screen-recorder >/dev/null 2>&1 || command -v wf-recorder >/dev/null 2>&1 || {
            printf '%s' "wf-recorder is not installed (install gpu-screen-recorder or wf-recorder)"
            return
        }
        tail_text=$(grep -v "^[[:space:]]*$" "$log" 2>/dev/null | tail -n 2)
        if [ -n "$tail_text" ]; then
            printf '%s' "$tail_text"
        else
            printf '%s' "The recorder exited before writing a file"
        fi
    }
    rm -f -- "$runtime/lerp-recorder.pid"
    if [ "$multi" = 1 ]; then
        saved=0
        for file in "$target"-*.mp4; do
            [ -s "$file" ] || continue
            notify "Screen Recording Saved" "$file"
            saved=$((saved + 1))
        done
        if [ "$saved" -lt "$expected" ] || [ "$code" -ne 0 ]; then
            notify "Screen Recording Failed" "$(failure_body)"
        fi
    elif [ -s "$target" ]; then
        notify "Screen Recording Saved" "$target"
    else
        notify "Screen Recording Failed" "$(failure_body)"
    fi
    exit 0
}

cmd_record() {
    runtime=$(lerp_runtime_dir "${1:-}")
    target=$2
    outputs=$3
    audio=$4
    multi=$5
    pidfile="$runtime/lerp-recorder.pid"
    log="$runtime/lerp-recorder.log"
    mkdir -p -- "$runtime" 2>/dev/null || true
    folder=$(dirname -- "$target")
    mkdir -p -- "$folder" 2>/dev/null || { echo "Cannot create recording folder: $folder" >> "$log"; exit 1; }
    [ -w "$folder" ] || { echo "Cannot write to recording folder: $folder" >> "$log"; exit 1; }
    if [ -f "$pidfile" ]; then
        while IFS= read -r oldpid; do
            is_recorder_pid "$oldpid" && kill -INT "$oldpid" 2>/dev/null || true
        done < "$pidfile"
        sleep 0.6
        : > "$pidfile"
    fi

    gsr_ready() {
        command -v gpu-screen-recorder >/dev/null 2>&1 || return 1
        # Auto-selecting gpu-screen-recorder without CAP_SYS_ADMIN on gsr-kms-server
        # triggers a root password prompt on every recording; fall back to wf-recorder.
        _kms=$(command -v gsr-kms-server 2>/dev/null || printf '%s' /usr/bin/gsr-kms-server)
        [ -e "$_kms" ] || return 1
        if command -v getcap >/dev/null 2>&1; then
            case "$(getcap "$_kms" 2>/dev/null)" in *cap_sys_admin*) return 0 ;; esac
            return 1
        fi
        if command -v python3 >/dev/null 2>&1; then
            python3 -c 'import os,struct,sys; d=os.getxattr(sys.argv[1],"security.capability"); sys.exit(0 if len(d)>=8 and (struct.unpack_from("<II",d,0)[1]&(1<<21)) else 1)' "$_kms" 2>/dev/null
            return $?
        fi
        return 1
    }

    rec=""
    case "${LERP_RECORDER:-}" in
        wf-recorder) command -v wf-recorder >/dev/null 2>&1 && rec=wf ;;
        gpu-screen-recorder) command -v gpu-screen-recorder >/dev/null 2>&1 && rec=gsr ;;
        *)
            if gsr_ready; then rec=gsr
            elif command -v wf-recorder >/dev/null 2>&1; then rec=wf
            elif command -v gpu-screen-recorder >/dev/null 2>&1; then rec=gsr
            fi ;;
    esac
    [ -n "$rec" ] || { echo "wf-recorder is not installed (install gpu-screen-recorder or wf-recorder)" >> "$log"; exit 1; }

    has_setpriv=0
    command -v setpriv >/dev/null 2>&1 && has_setpriv=1

    stop_all() {
        [ -f "$pidfile" ] && while IFS= read -r s; do is_recorder_pid "$s" && kill -INT "$s" 2>/dev/null || true; done < "$pidfile"
        exit 130
    }
    run_bg() {
        if [ "$has_setpriv" = 1 ]; then
            setpriv --pdeathsig INT "$@" < /dev/null >> "$log" 2>&1 &
        else
            "$@" < /dev/null >> "$log" 2>&1 &
        fi
        echo "$!" >> "$pidfile"
    }
    run_fg() {
        if [ "$has_setpriv" = 1 ]; then
            exec setpriv --pdeathsig INT "$@" < /dev/null 2>> "$log"
        else
            exec "$@" < /dev/null 2>> "$log"
        fi
    }
    finish_multi() {
        if [ "$started" = 0 ]; then echo "No display is available to record" >> "$log"; exit 1; fi
        wait
        missing=0
        oldIFS=$IFS
        set -f
        IFS='
'
        for out in $outputs; do
            [ -n "$out" ] || continue
            [ -s "$target-$out.mp4" ] || missing=1
        done
        set +f
        IFS=$oldIFS
        if [ "$missing" = 1 ]; then echo "One or more displays did not produce a recording" >> "$log"; exit 1; fi
        exit 0
    }

    if [ "$rec" = gsr ]; then
        gsr_help=$(gpu-screen-recorder --help 2>&1 || true)
        case "$gsr_help" in *-fallback-cpu-encoding*) gsr_fb=1 ;; *) gsr_fb=0 ;; esac
        gsr_run() {
            _mode=$1; _mon=$2; _file=$3; _aud=$4
            set -- -w "$_mon" -f 60 -q very_high -o "$_file"
            [ "$gsr_fb" = 1 ] && set -- "$@" -fallback-cpu-encoding yes
            [ "$_aud" = 1 ] && set -- "$@" -a default_output
            if [ "$_mode" = bg ]; then
                run_bg gpu-screen-recorder "$@"
            else
                run_fg gpu-screen-recorder "$@"
            fi
        }
        if [ "$multi" = 1 ]; then
            : > "$log"
            trap stop_all INT TERM HUP
            started=0; first=1; oldIFS=$IFS
            set -f
            IFS='
'
            for out in $outputs; do
                [ -n "$out" ] || continue
                gsr_run bg "$out" "$target-$out.mp4" "$([ "$audio" = 1 ] && [ "$first" = 1 ] && echo 1 || echo 0)"
                started=1; first=0
            done
            set +f
            IFS=$oldIFS
            finish_multi
        fi
        mon=$(printf '%s\n' "$outputs" | sed -n '1p')
        [ -n "$mon" ] || mon=screen
        gsr_run fg "$mon" "$target" "$audio"
    fi

    help=$(wf-recorder --help 2>&1 || true)
    case "$help" in *--framerate*) framerate=1 ;; *) framerate=0 ;; esac
    case "$help" in *--audio*) audio_ok=1 ;; *) audio_ok=0 ;; esac
    enc=sw
    vaapi_dev=""
    encs=""
    if command -v ffmpeg >/dev/null 2>&1; then
        encs=$(ffmpeg -hide_banner -encoders 2>/dev/null || true)
        if [ "${LERP_RECORDER_SW:-}" != 1 ]; then
            case "$encs" in *" h264_nvenc "*)
                if [ -e /dev/nvidia0 ] \
                   && ffmpeg -v error -hide_banner -f lavfi -i color=black:s=256x256:d=0.04 \
                        -c:v h264_nvenc -frames:v 1 -f null - >/dev/null 2>&1; then
                    enc=nvenc
                fi ;;
            esac
            if [ "$enc" = sw ]; then
                case "$encs" in *" h264_vaapi "*)
                    for dev in /dev/dri/renderD*; do
                        [ -r "$dev" ] || continue
                        if ffmpeg -v error -hide_banner -init_hw_device "vaapi=va:$dev" \
                             -f lavfi -i color=black:s=256x256:d=0.04 -vf format=nv12,hwupload \
                             -c:v h264_vaapi -frames:v 1 -f null - >/dev/null 2>&1; then
                            enc=vaapi
                            vaapi_dev=$dev
                            break
                        fi
                    done ;;
                esac
            fi
        fi
    elif command -v python3 >/dev/null 2>&1; then
        # Distros like openSUSE may ship wf-recorder linked to libavcodec without the ffmpeg CLI
        # and without libx264; query its linked libavcodec directly so we pick a working encoder.
        _wfbin=$(command -v wf-recorder 2>/dev/null || true)
        _lav=$(ldd "$_wfbin" 2>/dev/null | awk '/libavcodec[.]so/{print $1; exit}')
        if [ -n "$_lav" ]; then
            encs=$(python3 -c 'import ctypes,sys
av=ctypes.CDLL(sys.argv[1])
class C(ctypes.Structure): _fields_=[("n",ctypes.c_char_p),("l",ctypes.c_char_p),("t",ctypes.c_int)]
av.av_codec_iterate.argtypes=[ctypes.POINTER(ctypes.c_void_p)]
av.av_codec_iterate.restype=ctypes.POINTER(C)
av.av_codec_is_encoder.argtypes=[ctypes.POINTER(C)]
av.av_codec_is_encoder.restype=ctypes.c_int
op=ctypes.c_void_p(0); out=[]
while True:
    c=av.av_codec_iterate(ctypes.byref(op))
    if not c: break
    if c.contents.t==0 and av.av_codec_is_encoder(c): out.append(c.contents.n.decode())
print(" "+" ".join(out)+" ")' "$_lav" 2>/dev/null || true)
        fi
    fi
    if [ "$enc" = sw ] && [ -n "$encs" ]; then
        case "$encs" in
            *" libx264 "*) enc=sw ;;
            *" libopenh264 "*) enc=openh264 ;;
            *" libvpx-vp9 "*) enc=vp9 ;;
            *" mpeg4 "*) enc=mpeg4 ;;
        esac
    fi
    wf_run() {
        _mode=$1; _file=$2; _out=$3; _aud=$4
        case "$enc" in
            nvenc) set -- -f "$_file" -c h264_nvenc -p preset=p4 -p rc=vbr -p cq=20 -x yuv420p ;;
            vaapi) set -- -f "$_file" -c h264_vaapi -d "$vaapi_dev" -p qp=20 ;;
            openh264) set -- -f "$_file" -c libopenh264 -p b=8M -x yuv420p ;;
            vp9) set -- -f "$_file" -c libvpx-vp9 -p deadline=realtime -p cpu-used=8 -x yuv420p ;;
            mpeg4) set -- -f "$_file" -c mpeg4 -p b=8M -x yuv420p ;;
            *) set -- -f "$_file" -p preset=veryfast -p crf=20 ;;
        esac
        [ -n "$_out" ] && set -- "$@" -o "$_out"
        [ "$framerate" = 1 ] && set -- "$@" -r 60
        [ "$_aud" = 1 ] && [ "$audio_ok" = 1 ] && set -- "$@" --audio
        if [ "$_mode" = bg ]; then
            run_bg wf-recorder "$@"
        else
            run_fg wf-recorder "$@"
        fi
    }
    if [ "$multi" = 1 ]; then
        : > "$log"
        trap stop_all INT TERM HUP
        started=0; first=1; oldIFS=$IFS
        set -f
        IFS='
'
        for out in $outputs; do
            [ -n "$out" ] || continue
            wf_run bg "$target-$out.mp4" "$out" "$([ "$audio" = 1 ] && [ "$first" = 1 ] && echo 1 || echo 0)"
            started=1; first=0
        done
        set +f
        IFS=$oldIFS
        finish_multi
    fi
    first=$(printf '%s\n' "$outputs" | sed -n '1p')
    wf_run fg "$target" "$first" "$audio"
}

case "${1:-}" in
    orphans) shift; cmd_orphans "$@" ;;
    record) shift; cmd_record "$@" ;;
    stop) shift; cmd_stop "$@" ;;
    cleanup) shift; cmd_cleanup "$@" ;;
    *)
        printf 'Usage: %s {orphans|record|stop|cleanup} ...\n' "$0" >&2
        exit 2
        ;;
esac
