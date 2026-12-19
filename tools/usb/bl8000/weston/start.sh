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

[ "$(id -u)" = 0 ] || stop 'Use the trusted local ACM console.'
[ "$(uname -m)" = aarch64 ] || stop 'Expected ARM64.'
[ "$(uname -r)" = 4.19.191-bl8000-0.4.2 ] || stop 'Use the matching BL8000 0.4.2 build.'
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
echo 'Quick KMS check before the Wayland session.'
phone kms flip || stop 'KMS flip did not complete. Save phone display.'
copies() {
    # All fields are fixed sysfs tokens, never execute their contents.
    for field in $(cat "$state"); do
        case "$field" in kms_copies=*) echo "$field"; return 0 ;; esac
    done
    return 1
}
before=$(copies) || stop 'No frame counter.'
echo "Starting Weston in RAM. $before"
rc=0
env -i PATH="$PATH" HOME=/root TERM=vt100 /usr/bin/timeout -k 8 30 /bin/sh ./show.sh \
    </dev/null >session.log 2>&1 || rc=$?
tail -n 12 session.log
echo "Weston exit status $rc"
after=$(copies) || stop 'No frame counter after the session.'
printf '%s\n' "$(cat "$state")"
[ "$rc" = 0 ] && [ "$after" != "$before" ] || stop 'Check session.log, weston.log, seat.log and client.log.'
case "$(cat "$state")" in
    "stage=active result=0 link=0 "*"kms_front=0 "*"kms_error=0 preview=0 "*) ;;
    *) stop 'DRM did not return to the expected state.' ;;
esac
[ ! -e /run/seatd.sock ] || stop 'Seat socket still present. Do not start a second session.'
echo 'Frame counter increased and KMS was released. Confirm that tty1 is visible.'
