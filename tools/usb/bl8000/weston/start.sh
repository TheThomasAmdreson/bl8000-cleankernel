#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Manual only. No package installation, mounting, flashing or X server.
set -eu
umask 077
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
unset LD_LIBRARY_PATH LD_PRELOAD
dir=/run/bl8000-west
state=/sys/kernel/bl8000_display/status
stop() { echo "Weston: $*" >&2; exit 1; }

mode=display
if [ "$#" -gt 0 ]; then
    [ "$#" = 1 ] && [ "$1" = touch ] || stop 'Use start.sh [touch].'
    mode=touch
fi

[ "$(id -u)" = 0 ] || stop 'Use the trusted local ACM console.'
[ "$(uname -m)" = aarch64 ] || stop 'Expected ARM64.'
case "$(uname -r)" in
    4.19.191-bl8000-0.16|4.19.191-bl8000-0.16-iram) ;;
    *) stop 'Use the matching BL8000 0.16 build.' ;;
esac
[ "$(phone release)" = 0.16 ] || stop 'Different Alpine phone client.'
[ -d "$dir" ] && [ ! -L "$dir" ] || stop 'No private runtime directory.'
cd "$dir"
[ "$(stat -c '%u:%a' .)" = "0:700" ] || stop 'The runtime must be owned privately by root.'
sha256sum -c FILES.sha256 >verify.log || stop 'Runtime checksum mismatch.'
[ -c /dev/dri/card0 ] && [ -c /dev/fb0 ] || stop 'DRM or fbdev is unavailable.'
[ "$(cat /sys/class/graphics/fb0/name)" = bl8000-lk ] || stop 'Different framebuffer.'
[ "$(cat /sys/class/drm/card0-DSI-1/status)" = connected ] || stop 'Main DSI display is absent.'
[ "$(cat /sys/class/udc/usb0/state)" = configured ] || stop 'Keep the trusted ACM connection available.'
[ "$(cat /sys/class/backlight/bl8000/bl_power)" = 0 ] &&
    [ "$(cat /sys/class/backlight/bl8000/actual_brightness)" -gt 0 ] || stop 'Wake the main display first.'
[ ! -e /run/seatd.sock ] && [ ! -L /run/seatd.sock ] || stop 'A seat is already present.'
[ ! -e runtime/bl8000-test ] || stop 'A display socket is already present.'
case "$(cat "$state")" in
    "stage=active result=0 link=0 "*"kms_front=0 "*"preview=0 "*"first=1 "*) ;;
    *) stop 'Framebuffer is not ready or busy.' ;;
esac
. ./receipt.sh
kms_read_profile || stop 'Use phone kms path, irq and probe on the native image. Save phone display on failure.'
echo 'Quick KMS check before the Wayland session.'
phone kms flip || stop 'KMS flip did not complete. Save phone display.'
kms_before=$(kms_record) || stop 'Unexpected scanout state after the KMS check.'
if [ "$mode" = touch ]; then
    . ./touch-seat.sh
    . ./touch-proof.sh
    touch_started=no
    touch_step=preflight
    touch_kms=unconfirmed
    trap 'touch_finish "$?"' EXIT
    trap 'touch_step=interrupted; exit 130' INT TERM HUP
    touch_before=$(touch_sample) || stop 'Main input not idle, healthy and lit. Lift all fingers.'
    touch_prepare >/dev/null || stop 'Main touch input unavailable or udev already present.'
    [ ! -L client.log ] && [ ! -L session.log ] || stop 'Unsafe log target.'
    : >client.log
    touch_step=session
    touch_started=yes
    echo 'Wait for the grid, draw a line and lift your finger.'
fi
echo "Starting Weston in RAM. $profile $kms_before"
rc=0
env -i PATH="$PATH" HOME=/root TERM=vt100 /usr/bin/timeout -k 8 30 /bin/sh ./show.sh "$mode" "$profile" \
    </dev/null >session.log 2>&1 || rc=$?
if [ "$mode" = touch ]; then
    touch_step=kms
else
    tail -n 12 session.log
fi
echo "Weston exit status $rc"
printf '%s\n' "$(cat "$kms_state")"
printf '%s\n' "$(cat "$state")"
kms_returned || stop 'Display presentation or release not confirmed.'
case "$(cat "$state")" in
    "stage=active result=0 link=0 "*"kms_front=0 "*"kms_error=0 preview=0 "*) ;;
    *) stop 'DRM did not return to the expected state.' ;;
esac
[ ! -e /run/seatd.sock ] || stop 'Seat socket still present. Do not start a second session.'
if [ "$mode" = touch ]; then
    touch_kms=returned
    touch_step=complete
fi
[ "$rc" = 0 ] || stop 'Session incomplete. Check the receipt before another attempt.'
echo "Weston $profile returned the display. Confirm that tty1 is visible."
