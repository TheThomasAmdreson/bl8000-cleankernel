#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the two real dispatch and cleanup paths with sterile synthetic replies."""
from pathlib import Path
from tempfile import TemporaryDirectory
import hashlib
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[4] / "scripts/bl8000"))
import check_report as reader

native = ("native         profile=native stage=console failed_at=none error=0 cleanup=0 qualified=1 "
          "owner=console home=0 active=0 hz=120 irq=0 probes=3 passes=1 shows=6 switches=8 "
          "restores=2 failures=0 delivered=4 cancelled=0 vblanks=182 receipt=190 buffers=0 "
          "created=3 freed=3 flushes=6 exports=0 attaches=0 detaches=0 maps=0 unmaps=0 fences=0 cpu_reads=0")
common = """display        stage=active result=0 link=0 panel=DJ kms_front=0 kms_copies=0 kms_error=0 preview=0 shows=0 first=1 deferred=0
native_route   route=checked error=0 checks=50 verified=50 translation=identity
bl_power       0
actual         50"""
irq = ("dsi_irq        source=dsi0-frame state=off owned=0 active=0 error=0 cleanup=0 hz=120 "
       "events=223 callbacks=207 starts=4 stops=4 primed=3 timeouts=0 stream_errors=0")
gce = "gce            gce=off error=0 stop_error=0 phase=complete tests=3 submits=11 done=11 faults=0 timeouts=0 idle=1"
after = "\n".join((common, native, irq, gce)) + "\n"
before = common + """
native         profile=native stage=idle failed_at=none error=0 cleanup=0 qualified=0 owner=console home=-1 active=-1 hz=0 irq=0 probes=0 passes=0 shows=0 switches=0 restores=0 failures=0 delivered=0 cancelled=0 vblanks=0 receipt=0 buffers=0 created=0 freed=0 flushes=0 exports=0 attaches=0 detaches=0 maps=0 unmaps=0 fences=0 cpu_reads=0
dsi_irq        source=dsi0-frame state=off owned=0 active=0 error=0 cleanup=0 callbacks=0 starts=0 stops=0
gce            gce=off tests=0 submits=0 done=0 idle=1
"""
prime = after
for key, a, b in (("shows",6,8), ("switches",8,11), ("restores",2,3), ("delivered",4,5),
                  ("vblanks",182,234), ("receipt",190,242), ("created",3,5), ("freed",3,5),
                  ("exports",0,1), ("attaches",0,1), ("detaches",0,1), ("maps",0,1), ("unmaps",0,1),
                  ("fences",0,1), ("cpu_reads",0,2), ("callbacks",207,269), ("starts",4,5),
                  ("stops",4,5), ("tests",3,4), ("submits",11,15), ("done",11,15)):
    prior = f" {key}={a}"
    assert prime.count(prior) == 1
    prime = prime.replace(prior, f" {key}={b}")

base = """BL8000 snapshot v1
kernel=4.19.191-bl8000-0.16
uptime_s=1.03
--- phone history ---
--- phone heat ---
--- phone display ---
--- phone storage ---
--- phone touch ---
--- phone power ---
vproc2 enabled 750000 on 0
vsram_md enabled 750000 on 0
result=ok
--- phone boot counters ---
log_rows=3 problems=0 severe=0
end missing_sections=0
"""

script = (HERE.parent/"phone-check").read_text()
# Only the command dispatch, checks and return logic are under test.
# Substitute a private path, no real device lookup, lock, /run or archive.
s = script[script.index("dir=$(mktemp -d"):].replace("/sbin/phone ", "sim_phone ")
s = s.replace("/proc/uptime", '"$root/uptime"')
s = s[:s.index("collect() {")] + 'collect() { cp "$root/base" "$dir/baseline.txt"; }\n' + s[s.index("stop_owned() {"):]
s = s.replace("sha256sum \"$@\" >SHA256SUMS","true")
assert "/sbin/phone" not in s
shim = r'''#!/bin/sh
set -eu
mode=$1
fault=$2
root=$PWD
kernel=4.19.191-bl8000-0.16
exec 9>"$root/lock"
join=
tty_saved=
profile_raised=no
profile_only=no
fail() { echo "$*" >&2; exit 1; }
publish() { :; }
sim_phone() {
    echo "$*" >>"$root/commands"
    if [ "$fault" = "$*" ]; then return 3; fi
    case "$*" in
        'gpu status')
            if test -f "$root/active"; then
                echo 'state=armed mode=min clients=0 error=0 cleanup_error=0'
            else echo 'state=off clients=0 error=0 cleanup_error=0'; fi ;;
        'gpu info') echo 'jm=ok abi=11.38 submit=disabled rendering=untested' ;;
        'gpu start') touch "$root/active"; echo 'state=armed mode=min clients=0 error=0 cleanup_error=0 power_step=ready opp_table=1 khz=385000 ceiling_khz=385000' ;;
        'gpu stop') mv "$root/active" "$root/stopped"; echo stopped ;;
        'gpu limits') echo 'thermal_valid=1 inhibit=0 error=0' ;;
        'wifi status') echo 'state=off grant=0 power=0 parked=0 cleanup=0' ;;
        'modem status') echo 'lk=1 ready=0 prepared=0 grant=0 fs=0 power=0 cleanup=0' ;;
        charger) echo 'state=idle thermal_regulation=0 timer_flag=0 vbus_overvoltage=0'; echo 'device=sc8541 enabled=0' ;;
        charge) echo 'lab=0 owner=none active=0 blocked=0 busy=0 off_unknown=0 wdt_inhibit=0 sourcing=0 cleanup=0 error=0' ;;
        display)
            if test -e "$root/first"; then cat "$root/after"
            else touch "$root/first"; cat "$root/before"; fi ;;
        'kms path') echo 'kms_probe=ok test=path stage=route-ok error=0 cleanup=0 qualified=0 owner=console result=0' ;;
        'kms irq') echo 'kms_probe=ok test=irq stage=irq-ok error=0 cleanup=0 qualified=0 owner=console result=0' ;;
        'kms probe') echo 'kms_probe=ok test=probe stage=qualified error=0 cleanup=0 qualified=1 owner=console result=0' ;;
        'kms bars') echo 'native_test=ok kind=bars stage=console result=0 done=0 expected=0 sequence=42 copies=0 release=0 cleanup=0' ;;
        'kms flip') echo 'native_test=ok kind=flip stage=console result=0 done=4 expected=4 sequence=150 copies=0 release=0 cleanup=0' ;;
        'kms mali')
            echo 'gpu_prime=ok stage=verified result=0 renderer=jm-fragment imported=1 planned=93 submitted=93 completed=93 event=1 pending=0 fence=1 guards=1 detached=1 pixels=1 cleanup=0'
            echo 'native_test=ok kind=mali stage=console result=0 done=1 expected=1 sequence=211 copies=0 release=0 cleanup=0' ;;
        power) echo 'vproc2 enabled 750000 on 0'; echo 'vsram_md enabled 750000 on 0' ;;
        heat) echo sample ;;
        *) return 9 ;;
    esac
}
'''

def check(files):
    sums = "".join(hashlib.sha256(data).hexdigest()+"  "+key+"\n" for key,data in sorted(files.items()))
    return reader.summary({**files, "SHA256SUMS":sums.encode()})

def run(mode, fault="", change=None):
    with TemporaryDirectory() as tmp:
        folder = Path(tmp)
        gpu = mode=="gpu-prime"
        initial = after if gpu else before
        if change:
            initial = initial.replace(*change)
        for name, data in (("uptime","2.01 0.41\n"),("before",initial),("after",prime if gpu else after),("base",base)):
            (folder / name).write_text(data)
        r = subprocess.run(["/bin/sh","-s",mode,fault], input=shim+s, cwd=folder, capture_output=True,
                           text=True, timeout=10)
        called = (folder/"commands").read_text().splitlines()
        log = next(folder.glob("run.*"))
        records = {f.name:f.read_bytes() for f in log.iterdir() if f.name != "SHA256SUMS"}
        _, lines, bad = check(records)
        failed = bool(fault or change)
        assert (r.returncode != 0) == failed and bad == failed, (r.stdout,r.stderr,called,lines)
        assert not (folder/"active").exists()
        assert (("gpu start" in called) == ("gpu stop" in called))
        if change:
            assert "gpu start" not in called and not any(c.startswith("kms ") for c in called)
        if fault:
            assert not any(c.startswith("kms ") for c in called[called.index(fault)+1:])
        return records

direct = run("native")
shared = run("gpu-prime")
for operation in ("kms path","kms irq","kms probe","kms bars","kms flip"):
    run("native",operation)
run("gpu-prime","kms mali")
run("gpu-prime",change=("delivered=4","delivered=0"))
run("native",change=("actual         50","actual         0"))
run("native",change=("profile=native","profile=lk"))

for table in (direct,shared):
    for field in ("shows","delivered","receipt","vblanks","switches","restores","created","freed",
                  "callbacks","starts","stops","done","tests","submits","active","buffers","kms_copies"):
        old = table["frame-after.log"]
        bad = old.replace((" "+field+"=").encode(), b" absent=")
        assert bad != old
        assert check({**table,"frame-after.log":bad})[2],field
    assert check({**table,"frame-after.log":table["frame-before.log"]})[2]
for old in (b"imported=1",b"planned=93",b"submitted=93",b"completed=93",b"fence=1",b"pixels=1",b"sequence=211"):
    invalid = shared["gpu-prime.log"].replace(old,old.split(b"=")[0]+b"=0")
    assert check({**shared,"gpu-prime.log":invalid})[2]
try:
    check({**direct, "gpu-prime.log":shared["gpu-prime.log"]})
except ValueError:
    pass
else:
    raise AssertionError("mixed display tests")
case = ["native profile=native stage=failed error=-16 cleanup=0 failed_at=dsi-start owner=console",
        "native_route route=checked translation=identity",
        "dsi_irq mask_valid=1 inten=20 outside=20 vm_start=0"]
assert "0x20" in " ".join(reader.report.native_summary(case))
case[2] = "dsi_irq mask_valid=0 outside=20 vm_start=1"
assert "0x20" not in " ".join(reader.report.native_summary(case))
case[2] = "dsi_irq mask_valid=1 outside=PRIVATE_TOKEN vm_start=1"
reply = " ".join(reader.report.native_summary(case))
assert "PRIVATE_TOKEN" not in reply and "видеокоманда" in reply
print("Direct display: two staged shell paths, preflight, stop on faults, GPU cleanup and counter checks passed")
