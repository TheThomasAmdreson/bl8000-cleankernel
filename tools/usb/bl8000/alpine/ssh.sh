#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# No private keys are packaged or written to persistent storage.
set -eu
d=/run/bl8000
key=$d/host_ed25519
[ -s "$d/authorized_keys" ] || exit 1
umask 077
case "${1-}" in
    prepare)
        # Independent of USB binding. Never block PID 1, ACM or the power
        # key while waiting for the kernel random generator.
        mkdir -p /run/sshd
        if [ ! -e "$key" ] && [ ! -e "$key.pub" ]; then
            ssh-keygen -q -t ed25519 -N '' -C bl8000 -f "$key"
        fi
        [ -s "$key" ] && [ -s "$key.pub" ] || exit 1
        chmod 644 "$key.pub"
        exec /usr/sbin/sshd -t -f /etc/ssh/sshd_config ;;
    serve)
        [ -s "$d/net" ] && [ -s "$key" ] && [ -s "$key.pub" ] || exit 1
        case "$(cat "$d/usb")" in ncm|ecm) ;; *) exit 1 ;; esac
        exec /usr/sbin/sshd -D -e -f /etc/ssh/sshd_config ;;
    *) exit 2 ;;
esac
