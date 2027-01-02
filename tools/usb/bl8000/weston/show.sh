#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Invoked in a new session by the verified launcher, never by Alpine init.
set -eu
umask 077
mode=${1:-display}
case "$mode" in display|touch) ;; *) exit 2 ;; esac
[ "$#" -le 2 ] || exit 2
case "${2:-lk}" in
    native) config=native.ini ;;
    lk) config=weston.ini ;;
    *) exit 2 ;;
esac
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
unset DISPLAY WAYLAND_SOCKET WAYLAND_DISPLAY WAYLAND_DEBUG SEATD_SOCK LD_PRELOAD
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
# BusyBox ash defers TERM traps while waiting on foreground sleep.
# Give the cleanup trap time to reap all three children before timeout -k.
pause_for() {
    ticks=$((4 * $1))
    while [ "$ticks" -gt 0 ]; do
        sleep 0.25
        ticks=$((ticks-1))
        [ -z "$west" ] || kill -0 "$west"
        [ -z "$client" ] || kill -0 "$client"
    done
}
stop_process() {
    [ -n "$1" ] || return 0
    kill -TERM "$1" 2>/dev/null || :
    n=0
    while kill -0 "$1" 2>/dev/null && [ "$n" -lt 15 ]; do
        sleep 0.1
        n=$((n+1))
    done
    if [ "$n" -eq 15 ]; then kill -KILL "$1" 2>/dev/null || :; fi
    wait "$1" 2>/dev/null || :
}
cleanup() {
    trap - EXIT
    trap '' INT TERM HUP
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
log="$root/weston.log"
if [ "$mode" = touch ]; then
    log=$(mktemp "$root/weston-touch.XXXXXX")
    echo "Touch session log $log"
fi
"$root/bin/weston" --backend=drm --renderer=pixman --drm-device=card0 \
    --continue-without-input --socket="$WAYLAND_DISPLAY" --config="$root/$config" \
    --idle-time=0 --log="$log" >"$root/stdio.log" 2>&1 &
west=$!
i=0
until [ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ]; do
    kill -0 "$west" 2>/dev/null && [ "$i" -lt 70 ] || { cat stdio.log "$log" seat.log; exit 1; }
    sleep 0.1
    i=$((i+1))
done
pause_for 1
kill -0 "$west"
echo 'DESKTOP-START'
pause_for 3
if [ "$mode" = touch ]; then
    grep -Fq 'BL8000 Ilitek main: device is a touch device' "$log" ||
        { echo 'No libinput main touch device.'; exit 1; }
    echo 'TOUCH-SEAT-READY'
    . ./touch-proof.sh
    "$root/bin/bl8000-touch" >"$root/client.log" 2>/dev/null &
    client=$!
else
    "$root/bin/weston-image" "$root/art/BL8000.png" >"$root/client.log" 2>&1 &
    client=$!
fi
sleep 1
kill -0 "$client" || { cat client.log;exit 1; }
echo 'CLIENT-START'
if [ "$mode" = touch ]; then
    # The touch program owns a bounded window and reports only aggregate
    # Wayland counters. SIGTERM is a failed trial, never a synthetic lift.
    result=0
    wait "$client" || result=$?
    client=
    aggregate=$(touch_client_record) || { echo 'No complete touch receipt.'; exit 1; }
    echo "$aggregate"
    if [ "$result" != 0 ]; then
        echo 'CLIENT-INCOMPLETE'
        exit 1
    fi
else
    pause_for 6
    kill -0 "$client"
    stop_process "$client"
    client=
fi
kill -0 "$west"
echo 'CLIENT-END'
pause_for 2
echo 'DESKTOP-END'
