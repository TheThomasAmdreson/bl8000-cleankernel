#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# PID 1 starts this worker separately from the power key monitor.
set -u
base=/sys/kernel/config/usb_gadget
g=$base/bl8000
c=$g/configs/c.1
run=/run/bl8000
mode=$(cat /etc/bl8000/usb)
case "$mode" in
    ncm|ecm|acm) ;;
    *) mode=acm ;;
esac
log() { echo "BL8000 USB: $*" > /dev/kmsg; }
# In 4.19 ConfigFS treats each write as a complete attribute. The first
# BusyBox printf with a separate trailing LF left an empty serial string.
put() { printf '%s' "$2" > "$1"; }
link() { [ -L "$2" ] || ln -s "$1" "$2"; }
bind_udc() { put "$g/UDC" "$udc" && [ "$(cat "$g/UDC")" = "$udc" ]; }

# Don't grab a second controller or alter a pre-existing, bound configuration.
if [ -d /sys/class/udc/usb0 ]; then
    udc=usb0
else
    set -- /sys/class/udc/*
    [ "$#" = 1 ] && [ -d "$1" ] || exit 1
    udc=${1##*/}
fi
[ -d "$base" ] || mount -t configfs configfs /sys/kernel/config || exit 1

bind_net() {
    f=$g/functions/$mode.usb0
    # Match the IAD class codes of drivers/usb/gadget/legacy/multi.c.
    put "$g/idVendor" 0x1d6b && put "$g/idProduct" 0x0104 &&
    put "$g/bDeviceClass" 0xef && put "$g/bDeviceSubClass" 2 &&
    put "$g/bDeviceProtocol" 1 &&
    put "$c/strings/0x409/configuration" "ACM + $mode" &&
    mkdir "$f" &&
    put "$f/host_addr" 02:42:4c:80:00:01 &&
    put "$f/dev_addr" 02:42:4c:80:00:02 &&
    link "$f" "$c/$mode.usb0" &&
    bind_udc
}

bind_acm() {
    put "$g/idVendor" 0x0525 && put "$g/idProduct" 0xa4a7 &&
    put "$g/bDeviceClass" 0 && put "$g/bDeviceSubClass" 0 &&
    put "$g/bDeviceProtocol" 0 &&
    put "$c/strings/0x409/configuration" "CDC ACM console" &&
    bind_udc
}

if [ -r "$g/UDC" ] && [ -n "$(cat "$g/UDC")" ]; then
    # Finish a partial setup without interrupting an active console.
    [ "$(cat "$g/UDC")" = "$udc" ] && [ -L "$c/acm.gs0" ] || exit 1
    mode=acm
    for candidate in ncm ecm; do
        if [ -L "$c/$candidate.usb0" ]; then
            mode=$candidate
            f=$g/functions/$candidate.usb0
        fi
    done
else
    mkdir -p "$g/strings/0x409" "$c/strings/0x409" "$g/functions/acm.gs0" || exit 1
    serial=$g/strings/0x409/serialnumber
    put "$serial" BL8000LINUX || exit 1
    if [ "$(cat "$serial")" != BL8000LINUX ]; then
        log "USB identity unavailable, using ACM only"
        mode=acm
    fi
    put "$g/strings/0x409/manufacturer" Blackview || exit 1
    put "$g/strings/0x409/product" "BL8000 Alpine $(/sbin/phone release)" || exit 1
    link "$g/functions/acm.gs0" "$c/acm.gs0" || exit 1

    if [ "$mode" != acm ] && ! bind_net; then
        # A failed bind leaves UDC empty. Remove only our optional function.
        [ -z "$(cat "$g/UDC")" ] || exit 1
        if [ -L "$c/$mode.usb0" ]; then
            rm "$c/$mode.usb0" || exit 1
        fi
        if [ -d "$f" ]; then rmdir "$f" || exit 1; fi
        log "$mode bind failed, retrying ACM alone"
        mode=acm
    fi
    if [ "$mode" = acm ]; then bind_acm || exit 1; fi
    log "bound $mode on $udc"
fi
echo "$mode" > "$run/usb" || exit 1
mdev -s
[ -c /dev/ttyGS0 ] || { log 'ttyGS0 missing after mdev'; exit 1; }
if [ "$mode" = acm ]; then exit 0; fi

# The netdev is registered by the function bind, before SET_CONFIGURATION.
# Do not detach a working ACM console if interface configuration fails.
for attempt in 1 2 3 4 5; do
    nic=$(cat "$f/ifname")
    # Only the isolated IPv4 /30 belongs on the lab link. Enabling
    # cellular IPv6 must not accept a default route from the cable.
    case "$nic" in ''|*[!a-zA-Z0-9_-]*) sleep 1; continue ;; esac
    v6=/proc/sys/net/ipv6/conf/$nic/disable_ipv6
    if [ -e "$v6" ]; then
        echo 1 > "$v6" && [ "$(cat "$v6")" = 1 ] || { sleep 1; continue; }
    fi
    if [ -n "$nic" ] && [ -e "/sys/class/net/$nic" ] &&
        ip addr replace 192.168.77.2/30 dev "$nic" &&
        ip link set "$nic" up; then
        echo "$nic" > "$run/net" || exit 1
        log "$nic is up at 192.168.77.2/30"
        exit 0
    fi
    sleep 1
done
log "Ethernet setup failed, ACM remains active"
exit 1
