#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# No private keys are packaged or written to persistent storage.
set -eu
d=/run/bl8000
key=$d/host_ed25519
[ -s "$d/authorized_keys" ] && [ -s "$d/net" ] || exit 1
umask 077
mkdir -p /run/sshd
if [ ! -s "$key" ]; then
    # CRNG initialization may take minutes. Run outside PID 1 and ACM.
    ssh-keygen -q -t ed25519 -N '' -C bl8000 -f "$key"
fi
chmod 644 "$key.pub"
/usr/sbin/sshd -t -f /etc/ssh/sshd_config
exec /usr/sbin/sshd -D -e -f /etc/ssh/sshd_config
