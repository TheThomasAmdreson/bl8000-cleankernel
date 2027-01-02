#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Explicit, foreground-only launcher for the existing BL8000 mdev image.
# This file is intentionally separate from the automatic boot sequence.
set -eu
umask 077
export PATH=/sbin:/bin:/usr/sbin:/usr/bin
unset LD_PRELOAD LD_LIBRARY_PATH
cell=/run/bl8000-cell
west=/run/bl8000-west
state=/sys/kernel/bl8000_display/status
fail() { echo "Cell panel. $*" >&2; exit 1; }
[ "$#" = 0 ] && [ "$(id -u)" = 0 ] || fail 'Run start.sh manually as root over ACM.'
for fd in 0 1 2; do
    [ -t "$fd" ] && [ "$(readlink "/proc/$$/fd/$fd")" = /dev/ttyGS0 ] ||
        fail 'Use the foreground ACM console. No SSH, pipes, or log redirection.'
done
[ "$(uname -m)" = aarch64 ] || fail 'ARM64 only.'
case "$(uname -r)" in
    4.19.191-bl8000-0.16|4.19.191-bl8000-0.16-iram) ;;
    *) fail 'Use the matching BL8000 0.16 kernel.' ;;
esac
[ "$(/sbin/phone release)" = 0.16 ] || fail 'Use the matching Alpine phone client.'
grep -q '^tmpfs /run tmpfs ' /proc/mounts || fail 'No private RAM workspace.'
for dir in "$cell" "$west"; do
    [ -d "$dir" ] && [ ! -L "$dir" ] && [ "$(stat -c '%u:%a' "$dir")" = 0:700 ] ||
        fail 'Expected private runtime directories owned by root.'
    (cd "$dir" && sha256sum -c FILES.sha256 >/dev/null) || fail 'Checksum mismatch.'
done
cd "$west"
grep -Fq '4.19.191-bl8000-0.16' start.sh || fail 'Expected the 0.16 Weston kit.'
sha256sum -c - >/dev/null <<'LIBRARIES'
2dde4092c582fdcaa1e15efbada1c248ff0a2822cdb38561822b96f398821800  lib/libcairo.so.2
761afb058ca1c55ac39fb36ce5062dbd28331d5226c46ca2b470d76b038efdea  lib/libwayland-client.so.0
LIBRARIES
[ -c /dev/dri/card0 ] && [ -c /dev/fb0 ] || fail 'No DRM or fbdev.'
[ "$(cat /sys/class/graphics/fb0/name)" = bl8000-lk ] || fail 'Unexpected framebuffer.'
[ "$(cat /sys/class/drm/card0-DSI-1/status)" = connected ] || fail 'Main panel unavailable.'
[ "$(cat /sys/class/udc/usb0/state)" = configured ] || fail 'Keep trusted ACM connected.'
[ "$(cat /sys/class/backlight/bl8000/bl_power)" = 0 ] &&
    [ "$(cat /sys/class/backlight/bl8000/actual_brightness)" -gt 0 ] || fail 'Wake the main screen first.'
[ ! -e /run/seatd.sock ] && [ ! -L /run/seatd.sock ] || fail 'Seat busy.'
[ ! -e runtime/bl8000-test ] && [ ! -L runtime/bl8000-test ] || fail 'Display socket busy.'
case "$(cat "$state")" in
    "stage=active result=0 link=0 "*"kms_front=0 "*"preview=0 "*"first=1 "*) ;;
    *) fail 'The main display is busy or unavailable.' ;;
esac
. ./receipt.sh
kms_read_profile || fail 'Verify the main screen with Weston first.'
tty_state=$(stty -g) || fail 'TTY unavailable.'
. ./touch-seat.sh
cleanup() {
    trap - EXIT
    trap '' INT TERM HUP
    stty "$tty_state" || :
    touch_release || fail 'Check temporary touch metadata.'
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP
touch_prepare || fail 'Expected active main touch input, idle mdev seat.'
/sbin/phone kms flip || fail 'KMS flip failed.'
kms_before=$(kms_record) || fail 'Invalid display state.'
echo 'Starting the private touch panel. No PIN or automatic radio setup.'
echo 'Do not enter text in ACM without a prompt. Exiting does not hang up.'
rc=0
env -i PATH="$PATH" HOME=/root TERM=vt100 /usr/bin/timeout -k 10 2540 \
    /bin/sh "$cell/session.sh" "$profile" || rc=$?
cleanup
case "$(cat "$state")" in
    "stage=active result=0 link=0 "*"kms_front=0 "*"kms_error=0 preview=0 "*) ;;
    *) fail 'Check display state before another session.' ;;
esac
[ ! -e /run/seatd.sock ] || fail 'Seat socket still present.'
[ "$rc" = 0 ] || fail 'Session interrupted. Check status before repeating any operation.'
kms_returned || fail 'Missing scanout receipts. Save phone display.'
echo 'Panel closed. Confirm tty1 is visible. Network and calls were not stopped.'
