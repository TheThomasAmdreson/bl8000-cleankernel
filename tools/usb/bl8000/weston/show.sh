#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Invoked in a new session by the verified launcher, never by Alpine init.
set -eu
umask 077
root=/run/bl8000-west
cd "$root"
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
export LD_LIBRARY_PATH="$root/lib"
export HOME="$root/home" XDG_RUNTIME_DIR="$root/runtime"
export XDG_CONFIG_HOME="$root/home" XDG_CACHE_HOME="$root/cache"
export XDG_DATA_DIRS="$root/share" XKB_CONFIG_ROOT="$root/share/xkb"
export FONTCONFIG_FILE="$root/fonts.conf" FONTCONFIG_PATH="$root"
export LIBINPUT_QUIRKS_DIR="$root/share/libinput"
export XCURSOR_PATH="$root/icons" XCURSOR_THEME=default XCURSOR_SIZE=24
export WESTON_DATA_DIR="$root/share/weston"
export LIBSEAT_BACKEND=seatd SEATD_VTBOUND=0
export WESTON_DISABLE_ATOMIC=1 WESTON_DISABLE_GBM_MODIFIERS=1
unset DISPLAY WAYLAND_SOCKET WAYLAND_DISPLAY SEATD_SOCK LD_PRELOAD
mods=
for f in "$root"/modules/* "$root"/bin/weston-desktop-shell "$root"/bin/weston-keyboard; do
    mods="$mods${f##*/}=$f;"
done
export WESTON_MODULE_MAP="$mods"
export WAYLAND_DISPLAY=bl8000-test
mkdir -p "$HOME" "$XDG_RUNTIME_DIR" "$XDG_CACHE_HOME"
chmod 700 "$XDG_RUNTIME_DIR"
seat=
west=
client=
stop_process() {
    [ -n "$1" ] || return 0
    kill -TERM "$1" 2>/dev/null || :
    n=0
    while kill -0 "$1" 2>/dev/null && [ "$n" -lt 20 ]; do
        sleep 0.1
        n=$((n+1))
    done
    kill -KILL "$1" 2>/dev/null || :
    wait "$1" 2>/dev/null || :
}
cleanup() {
    trap - EXIT INT TERM HUP
    stop_process "$client"
    stop_process "$west"
    stop_process "$seat"
    echo 'SESSION-CLOSED'
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP
if [ -e /run/seatd.sock ] || [ -L /run/seatd.sock ]; then
    echo 'Refusing to replace an existing seat.'
    exit 1
fi
"$root/bin/seatd" -l info >"$root/seat.log" 2>&1 &
seat=$!
i=0
until [ -S /run/seatd.sock ]; do
    kill -0 "$seat" 2>/dev/null && [ "$i" -lt 40 ] || { cat seat.log; exit 1; }
    sleep 0.1
    i=$((i+1))
done
"$root/bin/weston" --backend=drm --renderer=pixman --drm-device=card0 \
    --continue-without-input --socket="$WAYLAND_DISPLAY" --config="$root/weston.ini" \
    --idle-time=0 --log="$root/weston.log" >"$root/stdio.log" 2>&1 &
west=$!
i=0
until [ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ]; do
    kill -0 "$west" 2>/dev/null && [ "$i" -lt 70 ] || { cat stdio.log weston.log seat.log; exit 1; }
    sleep 0.1
    i=$((i+1))
done
sleep 1
kill -0 "$west"
echo 'DESKTOP-START'
sleep 3
"$root/bin/weston-image" "$root/art/BL8000.png" >"$root/client.log" 2>&1 &
client=$!
sleep 1
kill -0 "$client" || { cat client.log;exit 1; }
echo 'CLIENT-START'
sleep 6
kill -0 "$client"
kill -0 "$west"
echo 'CLIENT-END'
stop_process "$client"
client=
sleep 2
echo 'DESKTOP-END'
