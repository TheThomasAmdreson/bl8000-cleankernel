#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Isolated fake sysfs. Ensure the temporary input database never replaces an existing one."""
from pathlib import Path
import tempfile
import subprocess
import os

here = Path(__file__).parent
body = (here / 'touch-seat.sh').read_text()
assert 'phone touch start' not in '\n'.join(x for x in body.splitlines() if 'echo ' not in x)
assert 'rm -rf' not in body
body = (body.replace('/sys/', '"$TMP"/sys/').replace('/run', '"$TMP"/run')
        .replace('/dev/input/', '"$TMP"/dev/input/').replace('[ -c "$node" ]', '[ -f "$node" ]'))
mock = r'''set -eu
umask 077
stat() {
    case "$2" in
      '%u:%a') if [ "$3" = "$TMP/run" ]; then echo 0:755; else echo "$PERMS"; fi ;;
      '%d:%i') ls -i "$3" | awk '{print $1}' ;;
      '%t:%T') echo "$DEV" ;;
      *) exit 20 ;;
    esac
}
'''
test = r'''
trap 'touch_release' EXIT
touch_prepare || exit 7
[ "$touch_event" = event3 ]
[ "$(wc -l <"$TMP/run/udev/data/c13:67")" -eq 6 ]
grep -qx E:ID_INPUT_TOUCHSCREEN=1 "$TMP/run/udev/data/c13:67"
[ "$MODE" != interrupt ] || exit 130
touch_release
'''
for mode in ('ok', 'unrelated', 'busy', 'other', 'bus', 'phys', 'number', 'node',
             'perms', 'link', 'duplicate', 'interrupt', 'badminor'):
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp)
        item = base / 'sys/class/input/event3'
        (item / 'device/id').mkdir(parents=True)
        (base / 'sys/kernel/bl8000_touch').mkdir(parents=True)
        (base / 'sys/kernel/bl8000_touch/state').write_text(
            'running=0 step=off error=0 lit=1 x\n' if mode=='unrelated' else
            'running=1 step=running error=0 lit=1 x\n')
        (item / 'device/name').write_text(('mtk-kpd' if mode=='other' else 'BL8000 Ilitek main')+'\n')
        (item / 'device/phys').write_text(('dummy' if mode=='phys' else 'bl8000-spi1/input0')+'\n')
        (item / 'device/id/bustype').write_text(('0003' if mode=='bus' else '001c')+'\n')
        (item / 'dev').write_text(('13:67/../../' if mode=='badminor' else '13:67')+'\n')
        (base / 'dev/input').mkdir(parents=True)
        if mode!='node':
            (base / 'dev/input/event3').touch()
        if mode=='duplicate':
            (item.parent/'event5').symlink_to(item)
        (base/'run').mkdir()
        db = base/'run/udev'
        if mode=='busy':
            db.mkdir()
            (db/'keep').write_text('existing\n')
        if mode=='link':
            db.symlink_to(base/'run/missing')
        result = subprocess.run(['/bin/sh','-s'], input=mock+body+test, text=True, capture_output=True,
            env=dict(os.environ, TMP=tmp, MODE=mode, PERMS='0:666' if mode=='perms' else '0:600',
                     DEV='d:44' if mode=='number' else 'd:43'))
        assert result.returncode == (0 if mode=='ok' else 130 if mode=='interrupt' else 7), (mode,result)
        if mode=='busy':
            assert (db/'keep').read_text()=='existing\n'
        elif mode=='link':
            assert db.is_symlink()
        else:
            assert not db.exists()
print("Touch seat: verified match, existing DB, links, wrong devices, interruption cleanup passed.")
