#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Sourced by the verified launcher before timeout. Only for the RAM-only
# Alpine mdev profile. Never open an input device or alter an existing DB.
touch_db=
touch_entry=
touch_number=
touch_event=
touch_release() {
    if [ -n "$touch_entry" ] && [ -f "$touch_entry" ] &&
       [ ! -L "$touch_entry" ] && [ -n "$touch_number" ] &&
       [ "$(stat -c '%d:%i' "$touch_entry")" = "$touch_number" ]; then
        rm -f "$touch_entry" || return 1
    fi
    if [ -n "$touch_db" ]; then
        [ ! -d "$touch_db/data" ] || rmdir "$touch_db/data" || return 1
        rmdir "$touch_db" || return 1
    fi
    touch_db=
    touch_entry=
    touch_number=
}
touch_prepare() {
    # The touch controller must already be running. Do not start it here.
    case "$(cat /sys/kernel/bl8000_touch/state)" in
        "running=1 step=running error=0 lit=1 "*) ;;
        *) echo "Use phone touch start and phone touch test first." >&2; return 1 ;;
    esac
    touch_event=
    for item in /sys/class/input/event*; do
        [ -f "$item/device/name" ] || continue
        [ "$(cat "$item/device/name")" = 'BL8000 Ilitek main' ] || continue
        [ -z "$touch_event" ] || return 1
        [ "$(cat "$item/device/id/bustype")" = 001c ] || return 1
        [ "$(cat "$item/device/phys")" = bl8000-spi1/input0 ] || return 1
        touch_event=${item##*/}
        case "$touch_event" in event[0-9]|event[0-9][0-9]) ;; *) return 1 ;; esac
        node=/dev/input/"$touch_event"
        [ -c "$node" ] && [ ! -L "$node" ] || return 1
        [ "$(stat -c '%u:%a' "$node")" = 0:600 ] || return 1
        pair=$(cat "$item/dev") || return 1
        case "$pair" in 13:[0-9]|13:[0-9][0-9]|13:[0-9][0-9][0-9]) ;; *) return 1 ;; esac
        minor=${pair#13:}
        [ "$(stat -c '%t:%T' "$node")" = "$(printf 'd:%x' "$minor")" ] || return 1
    done
    [ -n "$touch_event" ] || return 1
    [ "$(stat -c '%u:%a' /run)" = 0:755 ] && [ ! -L /run ] || return 1
    # mkdir is exclusive. Refuse even a stale directory or dangling symlink.
    mkdir -m 700 /run/udev || return 1
    touch_db=/run/udev
    mkdir -m 700 "$touch_db/data" || return 1
    touch_entry="$touch_db/data/c$pair"
    : >"$touch_entry" || return 1
    touch_number=$(stat -c '%d:%i' "$touch_entry") || return 1
    # eudev 3.2.14. Only this verified char device receives input tags.
    printf '%s\n' 'I:1' 'E:ID_INPUT=1' 'E:ID_INPUT_TOUCHSCREEN=1' \
        'E:ID_BUS=spi' 'E:ID_SEAT=seat0' 'E:ID_PATH=platform-bl8000-spi1' >"$touch_entry" || return 1
    printf 'Temporary main touchscreen for libinput: %s (%s)\n' "$touch_event" "$pair"
}
