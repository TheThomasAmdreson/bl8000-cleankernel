#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Private helper. Launch via start.sh with a clean environment.
set -eu
umask 077
case "${1:-}" in
    lk) config=weston.ini ;;
    native) config=native.ini ;;
    *) exit 2 ;;
esac
root=/run/bl8000-west
cell=/run/bl8000-cell
cd "$root"
[ "$(id -u)" = 0 ] && [ -t 0 ] && [ -t 2 ] && [ -d /run/udev/data ] ||
    { echo 'Use start.sh from ACM.' >&2; exit 1; }
[ ! -e /run/seatd.sock ] && [ ! -L /run/seatd.sock ] || exit 1
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
export HOME="$root/home" XDG_RUNTIME_DIR="$root/runtime"
export XDG_CONFIG_HOME="$HOME" XDG_CACHE_HOME="$root/cache"
export XDG_DATA_DIRS="$root/share" XKB_CONFIG_ROOT="$root/share/xkb"
export FONTCONFIG_FILE="$root/fonts.conf" FONTCONFIG_PATH="$root"
export LIBINPUT_QUIRKS_DIR="$root/share/libinput"
export XCURSOR_PATH="$root/icons" XCURSOR_THEME=default XCURSOR_SIZE=24
export WESTON_DATA_DIR="$root/share/weston"
export LIBSEAT_BACKEND=seatd SEATD_VTBOUND=0
export WESTON_DISABLE_ATOMIC=1 WESTON_DISABLE_GBM_MODIFIERS=1
export WAYLAND_DISPLAY=bl8000-test
unset DISPLAY WAYLAND_SOCKET SEATD_SOCK LD_PRELOAD WAYLAND_DEBUG
mods=
for f in "$root"/modules/* "$root"/bin/weston-desktop-shell "$root"/bin/weston-keyboard; do
    mods="$mods${f##*/}=$f;"
done
export WESTON_MODULE_MAP="$mods"
mkdir -p "$HOME" "$XDG_RUNTIME_DIR" "$XDG_CACHE_HOME"
chmod 700 "$XDG_RUNTIME_DIR"
seat=
west=
log=$(mktemp "$cell/weston.XXXXXX")
stop_one() {
    [ -n "$1" ] || return 0
    kill -TERM "$1" 2>/dev/null || :
    n=0
    while kill -0 "$1" 2>/dev/null && [ "$n" -lt 18 ]; do
        sleep 0.1
        n=$((n+1))
    done
    if [ "$n" -eq 18 ]; then kill -KILL "$1" 2>/dev/null || :; fi
    wait "$1" 2>/dev/null || :
}
cleanup() {
    trap - EXIT
    trap '' INT TERM HUP
    stop_one "$west"
    stop_one "$seat"
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP
LD_LIBRARY_PATH="$root/lib" "$root/bin/seatd" -l info </dev/null >/dev/null 2>&1 &
seat=$!
i=0
until [ -S /run/seatd.sock ]; do
    kill -0 "$seat" 2>/dev/null && [ "$i" -lt 40 ] || exit 1
    sleep 0.1
    i=$((i+1))
done
LD_LIBRARY_PATH="$root/lib" "$root/bin/weston" --backend=drm --renderer=pixman --drm-device=card0 \
    --continue-without-input --socket="$WAYLAND_DISPLAY" --config="$root/$config" \
    --idle-time=0 --log="$log" </dev/null >/dev/null 2>&1 &
west=$!
i=0
until [ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ] &&
    grep -Fq 'BL8000 Ilitek main: device is a touch device' "$log"; do
    kill -0 "$west" 2>/dev/null && [ "$i" -lt 100 ] ||
        { echo "No Weston touchscreen. Check $log." >&2; exit 1; }
    sleep 0.1
    i=$((i+1))
done
sleep 1
kill -0 "$west"
# Keep the caller's real ACM descriptors for explicit fallback prompts.
# No client or phone output is redirected to the compositor log.
LD_LIBRARY_PATH="$root/lib" "$cell/bl8000-cell"
