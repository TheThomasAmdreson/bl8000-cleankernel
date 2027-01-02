#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the production preflight against a private, simulated device tree."""
from pathlib import Path
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
script = (here / 'start.sh').read_text()
assert 'phone kms flip || stop' in script
assert '/usr/bin/timeout -k 8 30 /bin/sh ./show.sh' in script
assert not any(x in (here / 'show.sh').read_text() for x in ('mount ', 'sudo ', 'apk ', 'reboot'))
for name in ('show.sh', 'start.sh', 'touch-seat.sh', 'receipt.sh', 'touch-proof.sh'):
    subprocess.run(['/bin/sh', '-n', here / name], check=True)

# The wrapper and all of its status checks are real. Replace only system
# paths and external commands. Do not query or launch a local compositor.
with tempfile.TemporaryDirectory() as tmp:
    test = Path(tmp)
    root = test / 'west'
    root.mkdir()
    (root / "receipt.sh").write_bytes((here / "receipt.sh").read_bytes())
    native = root / "native"
    good = ("profile=native stage=console failed_at=none error=0 cleanup=0 qualified=1 "
            "owner=console home=0 active=0 hz=120 irq=0 probes=1 passes=1 shows=5 switches=6 "
            "restores=1 failures=0 delivered=4 cancelled=0 vblanks=84 receipt=84 buffers=0 "
            "created=2 freed=2 flushes=5 exports=0 attaches=0 detaches=0 maps=0 unmaps=0 "
            "fences=0 cpu_reads=0")
    improved = (good.replace('shows=5 switches=6', 'shows=13 switches=15')
                .replace('restores=1', 'restores=2').replace('delivered=4', 'delivered=11')
                .replace('84', '190').replace('created=2 freed=2','created=4 freed=4'))
    status = root / "state"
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
        */bl8000_display/native) /bin/cat "$MOCK/native" ;;
        "$MOCK/state") /bin/cat "$1" ;;
        *) exit 99 ;;
    esac
}
phone() {
    if [ "$1" = release ]; then echo "${UTILITY:-0.16}"; return 0; fi
    [ "$1 $2" = "kms flip" ] && [ "$FLIP" = ok ]
}
env() {
    for profile_arg; do :; done
    echo "$profile_arg" > "$MOCK/called"
    if [ "$profile_arg" = native ]; then
        /bin/cat "$MOCK/result" > "$MOCK/native"
        if [ "$RESULT" = copy ]; then
            sed 's/copies=0/copies=2/g' "$MOCK/state" > "$MOCK/temp"
            mv "$MOCK/temp" "$MOCK/state"
        fi
        return 0
    fi
    [ "$profile_arg" = lk ] || return 1
    case "$RESULT" in
        count) return 0 ;;
        hold) sed -e 's/front=0/front=1/g' -e 's/copies=19/copies=23/g' "$MOCK/state" > "$MOCK/temp" ;;
        fail) return 1 ;;
        *) sed 's/copies=19/copies=23/g' "$MOCK/state" > "$MOCK/temp" ;;
    esac
    mv "$MOCK/temp" "$MOCK/state"
}''', 1)
    called = root / 'called'
    for mode in ('ok', 'iram', 'lab', 'utility', 'old', 'wrong', 'card', 'blank', 'busy', 'other', 'checksum', 'user',
                 'usb', 'flip', 'seat', 'count', 'hold', 'fail'):
        called.unlink(missing_ok=True)
        native.write_text("profile=lk irq=0")
        s = base.replace('preview=0', 'preview=1') if mode == 'busy' else base
        status.write_text(s.replace('stage=active', 'stage=shadow-only') if mode == 'other' else s)
        if mode == 'seat':
            (root / 'seatd.sock').touch()
        else:
            (root / 'seatd.sock').unlink(missing_ok=True)
        values = dict(MOCK=str(root), CARD='bad' if mode == 'card' else 'ok',
                      EUID_VALUE='2200' if mode == 'user' else '0',
                      VERSION='4.19.191-bl8000-0.13.12' if mode == 'old' else '6.1' if mode == 'wrong' else '4.19.191-bl8000-0.16' +
                      ('-iram' if mode == 'iram' else '-lab' if mode == 'lab' else ''),
                      UTILITY='0.14' if mode == 'utility' else '0.16',
                      UDC='absent' if mode == 'usb' else 'configured',
                      PWM='0' if mode == 'blank' else '96',
                      FLIP='bad' if mode == 'flip' else 'ok',
                      SUM='bad' if mode == 'checksum' else 'ok', RESULT=mode)
        proc = subprocess.run(['/bin/sh', '-s'], input=source, cwd=test, text=True,
                              capture_output=True, env=values)
        assert (proc.returncode == 0) == (mode in ('ok', 'iram')), (mode, proc.stderr)
        assert called.exists() == (mode in ('ok', 'iram', 'count', 'hold', 'fail')), mode
    status.write_text(base.replace("copies=19", "copies=0"))
    for desc, first, last, started, ok in (
            ("direct",good,improved,True,True),
            ("unqualified",good.replace("qualified=1","qualified=0"),improved,False,False),
            ("unregistered","profile=native stage=unregistered error=-19",improved,False,False),
            ("inactive",good.replace("delivered=4","delivered=3"),improved,False,False),
            ("none",good,good,True,False),
            ("hold",good,improved.replace("owner=console","owner=drm"),True,False),
            ("no release",good,improved.replace("freed=4","freed=2"),True,False),
            ("cancelled",good,improved.replace("cancelled=0","cancelled=1"),True,False),
            ("no flip",good,improved.replace("delivered=11","delivered=4"),True,False),
            ("vblank",good,improved.replace("vblanks=190","vblanks=86"),True,False),
            ("zero",good,improved.replace("receipt=190","receipt=0"),True,False),
            ("missing",good,improved.replace("receipt=190 ",""),True,False),
            ("duplicate",good,improved+" switches=15",True,False),
            ("copy",good,improved,True,False)):
        called.unlink(missing_ok=True)
        native.write_text(first)
        (root / "result").write_text(last)
        values["RESULT"] = desc
        proc = subprocess.run(["/bin/sh","-s"], input=source, cwd=test, text=True,
                              capture_output=True, env=values)
        assert called.exists()==started and (not started or called.read_text().strip()=="native"), (desc,proc.stderr)
        assert (proc.returncode==0)==ok, (desc,proc.stdout,proc.stderr)
    # Drive the real start and exit traps against the two independent
    # evidence streams. Only the sensor, Weston and filesystem are mocked.
    (root / "touch-seat.sh").write_text("""touch_prepare() {
    echo ready > "$MOCK/prepared"
    [ "$RESULT" != seat-fail ]
}
touch_release() {
    echo released > "$MOCK/released"
    [ "$RESULT" != cleanup-fail ]
}
""")
    touch = (here / "touch-proof.sh").read_text()
    touch = touch.replace("/sys/kernel/bl8000_touch/state", '"$MOCK/sensor"')
    touch = touch.replace("/run/bl8000-touch.", '"$MOCK"/bl8000-touch.')
    assert "/sys/" not in touch and "/run/" not in touch
    (root / "touch-proof.sh").write_text(touch)
    sensor = ("running=1 step=running error=0 lit=1 frames=100 rejected=1 "
              "suppressed=4 contacts=0 blocked=0 epoch=3")
    record = ("touch_probe=ok stage=complete down=2 motion=14 up=2 cancel=0 frames=18 "
              "peak=1 active=0 drags=2 commits=17 callbacks=17 ack_up=2")
    simulated = source[:source.index("env() {")] + """chgrp() { [ "$1" = 2200 ]; }
env() {
    for profile_arg; do :; done
    echo "$profile_arg" > "$MOCK/called"
    /bin/cat "$MOCK/result" > "$MOCK/native"
    /bin/cat "$MOCK/sensor-end" > "$MOCK/sensor"
    [ "$RESULT" != stale ] || return 1
    echo TOUCH-SEAT-READY
    /bin/cat "$MOCK/client" > client.log
    /bin/cat client.log
    echo CLIENT-END
    [ "$RESULT" = no-close ] || echo SESSION-CLOSED
    [ "$RESULT" != timeout ]
}
""" + source[source.index("\numask 077"):]
    cases = [
        ("touch",record,True),
        ("iram-touch",record,True),
        ("pm-lift",record,False),
        ("ambiguous",record,False),
        ("stale",record,False),
        ("no-close",record,False),
        ("seat-fail",record,False),
        ("cleanup-fail",record,False),
        ("timeout",record,False),
        ("changed",record,False),
        ("rejected",record,False),
        ("suppressed",record,False),
        ("busy",record,False),
        ("no-frame",record,False),
        ("failed-kms",record,False),
        ("repeated",record+"\n"+record,False),
        ("unknown",record+" PRIVATE_TOKEN=1",False),
        ("unsafe",record.replace("complete","PRIVATE_TOKEN"),False),
        ("cancel",record.replace("cancel=0","cancel=1"),False),
        ("no-motion",record.replace("motion=14","motion=0"),False),
        ("short",record.replace("ack_up=2","ack_up=1"),False),
        ("active",record.replace("active=0","active=1"),False),
        ("frames",record.replace("frames=18","frames=0"),False),
        ("callbacks",record.replace("callbacks=17","callbacks=23"),False),
        ("inactive",record.replace("down=2","down=3"),False),
        ("absent","touch_probe=failed stage=no-input down=0 motion=0 up=0 cancel=0 frames=0 "
                  "peak=0 active=0 drags=0 commits=12 callbacks=12 ack_up=0",False),
    ]
    for case,row,ok in cases:
        values["RESULT"] = case
        native.write_text(good)
        status.write_text(base.replace("copies=19", "copies=0"))
        (root/"result").write_text(improved if case!="failed-kms" else good)
        (root/"client.log").write_text(record+"\n")
        (root/"client").write_text(row+"\n")
        (root/"sensor").write_text(sensor.replace("contacts=0","contacts=1")
                                   if case=="busy" else sensor)
        last = sensor.replace("frames=100","frames=101" if case=="no-frame" else "frames=141")
        for label, start, end in (("changed","epoch=3","epoch=4"), ("rejected","rejected=1","rejected=2"),
                                  ("suppressed","suppressed=4","suppressed=5")):
            if case==label:
                last=last.replace(start,end)
        if case=="iram-touch":
            (root/"sensor").write_text(sensor.replace("suppressed","dark"))
            last=last.replace("suppressed","dark")
        if case=="pm-lift":
            last+=" pm_lift=1"
        if case=="ambiguous":
            last+=" dark=4"
        (root/"sensor-end").write_text(last)
        (root/"released").unlink(missing_ok=True)
        proc = subprocess.run(["/bin/sh","-s","--","touch"], input=simulated,
                              cwd=test, text=True, capture_output=True, env=values, timeout=5)
        assert (root/"released").read_text().strip()=="released",case
        path,=root.glob("bl8000-touch.*")
        evidence=path.read_text()
        assert (proc.returncode==0)==ok and ("touch_run=ok" in evidence)==ok, (
            case,proc.stdout,proc.stderr,evidence)
        assert len(evidence.splitlines())==4 and "PRIVATE_TOKEN" not in evidence
        assert "PRIVATE_TOKEN" not in proc.stdout
        if ok:
            assert record in evidence and "reports_delta=41 kms=returned cleanup=0" in evidence
        if case=="absent":
            assert "stage=no-input" in evidence
        if case in ("stale","seat-fail"):
            assert "touch_probe=failed stage=missing" in evidence
        if case=="cleanup-fail":
            assert "cleanup=1" in evidence
        path.unlink()
    print("Wayland touch launcher: 26 positive and negative sensor, log, cleanup and KMS scenarios passed.")
subprocess.run([sys.executable, "-I", "-B", here / "test_touch.py"], check=True)
print("Weston preflight: matching build, privileges, busy outputs, time limit and return checks passed.")
