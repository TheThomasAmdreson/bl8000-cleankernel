#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the production preflight against a private, simulated device tree."""
from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
script = (here / 'start.sh').read_text()
assert 'phone kms flip || stop' in script
assert '/usr/bin/timeout -k 8 30 /bin/sh ./show.sh' in script
assert not any(x in (here / 'show.sh').read_text() for x in ('mount ', 'sudo ', 'apk ', 'reboot'))
for name in ('show.sh', 'start.sh', 'touch-seat.sh'):
    subprocess.run(['/bin/sh', '-n', here / name], check=True)

# The wrapper and all of its status checks are real. Replace only system
# paths and external commands. Do not query or launch a local compositor.
with tempfile.TemporaryDirectory() as tmp:
    test = Path(tmp)
    root = test / 'west'
    root.mkdir()
    status = root / 'state'
    base = 'stage=active result=0 link=0 panel=DJ kms_front=0 kms_copies=19 kms_error=0 preview=0 shows=2 match=1 first=1 deferred=1'
    source = script.replace('dir=/run/bl8000-west', 'dir="$MOCK"')
    source = source.replace('state=/sys/kernel/bl8000_display/status', 'state="$MOCK/state"')
    source = source.replace('[ -c /dev/dri/card0 ] && [ -c /dev/fb0 ]', '[ "$CARD" = ok ]')
    source = source.replace('/run/seatd.sock', '"$MOCK/seatd.sock"')
    assert '/dev/' not in source.replace('/dev/null', '')
    source = source.replace('set -eu', '''set -eu
id() { echo "$EUID_VALUE"; }
uname() {
    if [ "$1" = -r ]; then echo "$VERSION"; else echo aarch64; fi
}
stat() { echo 0:700; }
sha256sum() { [ "$SUM" = ok ]; }
cat() {
    case "$1" in
        */fb0/name) echo bl8000-lk ;;
        */card0-DSI-1/status) echo connected ;;
        */usb0/state) echo "$UDC" ;;
        */bl_power) echo 0 ;;
        */actual_brightness) echo "$PWM" ;;
        "$MOCK/state") /bin/cat "$1" ;;
        *) exit 99 ;;
    esac
}
phone() { [ "$1 $2" = "kms flip" ] && [ "$FLIP" = ok ]; }
env() {
    echo received > "$MOCK/called"
    case "$RESULT" in
        count) return 0 ;;
        hold) sed -e 's/front=0/front=1/g' -e 's/copies=19/copies=23/g' "$MOCK/state" > "$MOCK/temp" ;;
        fail) return 1 ;;
        *) sed 's/copies=19/copies=23/g' "$MOCK/state" > "$MOCK/temp" ;;
    esac
    mv "$MOCK/temp" "$MOCK/state"
}''', 1)
    called = root / 'called'
    for mode in ('ok', 'iram', 'lab', 'old', 'wrong', 'card', 'blank', 'busy', 'other', 'checksum', 'user',
                 'usb', 'flip', 'seat', 'count', 'hold', 'fail'):
        called.unlink(missing_ok=True)
        s = base.replace('preview=0', 'preview=1') if mode == 'busy' else base
        status.write_text(s.replace('stage=active', 'stage=shadow-only') if mode == 'other' else s)
        if mode == 'seat':
            (root / 'seatd.sock').touch()
        else:
            (root / 'seatd.sock').unlink(missing_ok=True)
        values = dict(MOCK=str(root), CARD='bad' if mode == 'card' else 'ok',
                      EUID_VALUE='2200' if mode == 'user' else '0',
                      VERSION='4.19.191-bl8000-0.13.2' if mode == 'old' else '6.1' if mode == 'wrong' else '4.19.191-bl8000-0.13.3' +
                      ('-iram' if mode == 'iram' else '-lab' if mode == 'lab' else ''),
                      UDC='absent' if mode == 'usb' else 'configured',
                      PWM='0' if mode == 'blank' else '96',
                      FLIP='bad' if mode == 'flip' else 'ok',
                      SUM='bad' if mode == 'checksum' else 'ok', RESULT=mode)
        proc = subprocess.run(['/bin/sh', '-s'], input=source, cwd=test, text=True,
                              capture_output=True, env=values)
        assert (proc.returncode == 0) == (mode in ('ok', 'iram')), (mode, proc.stderr)
        assert called.exists() == (mode in ('ok', 'iram', 'count', 'hold', 'fail')), mode
print("Weston preflight: matching build, privileges, busy outputs, time limit and return checks passed.")
