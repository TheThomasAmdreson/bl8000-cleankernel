#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Private worker. The trusted foreground supervisor owns the GPU and locks.
set -eu
umask 077
[ "$#" = 1 ] && [ "${BL_GL_SESSION:-}" = verified ] || exit 2
case "$1" in probe|weston) ;; *) exit 2 ;; esac
g=/run/bl8000-gl
w=/run/bl8000-west
cd "$g"
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
export LD_LIBRARY_PATH="$g/lib:$w/lib"
export BL8000_KBASE=0.16 EGL_PLATFORM=drm GBM_BACKEND=dri GBM_BACKENDS_PATH="$g/lib/gbm"
export HOME="$g/home" XDG_RUNTIME_DIR="$g/runtime" XDG_CONFIG_HOME="$g/home" XDG_CACHE_HOME="$g/cache"
mkdir -p "$HOME" "$XDG_RUNTIME_DIR" "$XDG_CACHE_HOME"
chmod 700 "$XDG_RUNTIME_DIR"
if [ "$1" = probe ]; then
    exec "$g/bin/bl8000-egl"
fi

mkdir -p "$w/cache"
export XDG_DATA_DIRS="$w/share" XKB_CONFIG_ROOT="$w/share/xkb"
export FONTCONFIG_FILE="$w/fonts.conf" FONTCONFIG_PATH="$w"
export LIBINPUT_QUIRKS_DIR="$w/share/libinput"
export XCURSOR_PATH="$w/icons" XCURSOR_THEME=default XCURSOR_SIZE=24
export WESTON_DATA_DIR="$w/share/weston"
export LIBSEAT_BACKEND=seatd SEATD_VTBOUND=0
export WESTON_DISABLE_ATOMIC=1 WESTON_DISABLE_GBM_MODIFIERS=1
export WAYLAND_DISPLAY=bl8000-gl
mods="gl-renderer.so=$g/modules/gl-renderer.so;"
for f in "$w"/modules/* "$w"/bin/weston-desktop-shell "$w"/bin/weston-keyboard; do
    mods="$mods${f##*/}=$f;"
done
export WESTON_MODULE_MAP="$mods"
seat=
west=
client=
pause_for() {
    n=$((4 * $1))
    while [ "$n" -gt 0 ]; do
        sleep 0.25
        n=$((n-1))
        [ -z "$seat" ] || kill -0 "$seat"
        [ -z "$west" ] || kill -0 "$west"
        [ -z "$client" ] || kill -0 "$client"
    done
}
stop_child() {
    [ -n "$1" ] || return 0
    kill -TERM "$1" 2>/dev/null || :
    n=0
    while kill -0 "$1" 2>/dev/null && [ "$n" -lt 18 ]; do
        sleep 0.1
        n=$((n+1))
    done
    if [ "$n" -eq 18 ] && kill -0 "$1" 2>/dev/null; then
        kill -KILL "$1" 2>/dev/null || :
        forced=1
    fi
    wait "$1" 2>/dev/null || :
}
forced=0
finish() {
    rc=$?
    trap - EXIT
    trap '' HUP TERM INT
    stop_child "$client"
    stop_child "$west"
    stop_child "$seat"
    printf 'gl_session=closed result=%s forced=%s\n' "$rc" "$forced"
    [ "$forced" = 0 ] || exit 1
    exit "$rc"
}
trap finish EXIT
trap 'exit 130' HUP TERM INT
[ ! -e /run/seatd.sock ] && [ ! -L /run/seatd.sock ] && [ ! -e "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ]
"$w/bin/seatd" -l info >seat.log 2>&1 &
seat=$!
i=0
until [ -S /run/seatd.sock ]; do
    kill -0 "$seat" && [ "$i" -lt 40 ] || exit 1
    sleep 0.1
    i=$((i+1))
done
: >weston.log
"$w/bin/weston" --backend=drm --renderer=gl --drm-device=card0 \
    --continue-without-input --socket="$WAYLAND_DISPLAY" --config="$g/gl.ini" \
    --idle-time=0 --log="$g/weston.log" &
west=$!
i=0
until [ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ]; do
    kill -0 "$west" && [ "$i" -lt 75 ] || exit 1
    sleep 0.1
    i=$((i+1))
done
pause_for 2
echo gl_desktop=started
"$g/bin/bl8000-frames" >client.log 2>&1 &
client=$!
rc=0
wait "$client" || rc=$?
client=
[ "$rc" = 0 ] && grep -qx 'gl_client=complete commits=8 callbacks=8' client.log || exit 1
echo 'gl_client=complete commits=8 callbacks=8'
pause_for 2
echo gl_desktop=done
