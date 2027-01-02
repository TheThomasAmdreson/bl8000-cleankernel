#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the manual script with synthetic replies and private paths only."""
from pathlib import Path
from tempfile import TemporaryDirectory
import hashlib
import subprocess
import tarfile

SCRIPT = Path(__file__).resolve().parents[1] / "panel-sleep-test.sh"
subprocess.run(["/bin/sh", "-n", SCRIPT], check=True)
s = SCRIPT.read_text()
assert "phone screen toggle" not in s
assert s.count("probe on-command screen on")==1 and s.count("probe off-command screen off")==1
s = s.replace("phone=/sbin/phone", "phone=mock_phone")
s = s.replace("ram=/run", 'ram="$MOCK/ram"')
s = s.replace("=/sys/", '="$MOCK"/sys/')
s = s.replace('[ -t "$fd" ]', '[ "$MODE" != notty ]')
s = s.replace('/proc/mounts', '"$MOCK/mounts"')
s = s.replace('readlink "/proc/$$/fd/$fd"', 'mock_tty "$fd"')
assert '/dev/' not in s.replace('/dev/null','').replace('/dev/ttyGS0','')
assert '/proc/' not in s and '/sbin/phone' not in s

stub = r'''
id() { echo 0; }
uname() {
    if [ "$1" = -m ]; then echo aarch64; return; fi
    if [ "$MODE" = old ]; then echo 4.19.191-bl8000-0.15; else echo 4.19.191-bl8000-0.16; fi
}
stat() {
    case "$3" in
        */ram) echo 0:755 ;;
        */bl8000-check) echo 0:700 ;;
        *) exit 5 ;;
    esac
}
flock() { [ "$MODE" != locked ]; }
chgrp() { [ "$1" = 2200 ] && [ -f "$2" ]; }
mock_tty() { echo /dev/ttyGS0; }
show_state() {
    cp "$MOCK/$1/panel_sleep" "$diag/panel_sleep"
    cp "$MOCK/$1/touch" "$touch"
    cp "$MOCK/$1/actual" "$backlight/actual_brightness"
    cp "$MOCK/$1/power" "$backlight/bl_power"
}
mock_phone() {
    echo "$*" >>"$MOCK/commands"
    case "$*" in
        release) echo 0.16 ;;
        'gpu status') echo 'state=off clients=0 cleanup_error=0' ;;
        'gpu limits')
            if [ "$MODE" = hot ]; then echo 'thermal_valid=1 inhibit=1 error=0'
            else echo 'thermal_valid=1 inhibit=0 error=0'; fi ;;
        'wifi status') echo 'state=off grant=0 power=0 parked=0 cleanup=0' ;;
        'modem status') echo 'lk=verified ready=0 prepared=0 grant=0 fs=0 power=0 cleanup=0' ;;
        charger)
            echo 'state=progress thermal_regulation=0 timer_flag=0 vbus_overvoltage=0'
            echo 'device=sc8541 enabled=0' ;;
        charge) echo 'lab=0 owner=none active=0 blocked=0 busy=0 off_unknown=0 wdt_inhibit=0 sourcing=0 cleanup=0 error=0' ;;
        heat) echo 'SoC_mC=36200 MT6359P_mC=32000' ;;
        'panel-sleep arm') [ "$MODE" != armfail ] || return 2; show_state armed ;;
        'screen off') show_state off; [ "$MODE" != packetloss ] || return 1 ;;
        'screen on') show_state on; [ "$MODE" != wakefault ] || return 1 ;;
        'panel-sleep disarm') show_state after ;;
        *) return 5 ;;
    esac
}
sleep() {
    [ "$1" = 0.1 ] || exit 10
    case "$MODE" in
        operator) show_state on ;;
        unexpected) show_state other ;;
        loss) show_state blocked ;;
        interrupt) kill -TERM "$$" ;;
    esac
}
'''
s = s.replace('refuse() {',stub+'\nrefuse() {',1)


def write(path, line):
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_text(line+"\n")


def run(mode, panel="DJ"):
    with TemporaryDirectory(prefix="panel-ram-")as tmp:
        base=Path(tmp)
        root=base/"sys/kernel"
        diag=root/"bl8000_display"
        (base/"ram").mkdir()
        write(base/"mounts","tmpfs /run tmpfs rw,nodev,nosuid 0 0")
        write(base/"sys/class/udc/usb0/state","configured")
        write(base/"sys/class/backlight/bl8000/brightness","50")
        clk = 60 if panel=="LS" else 120
        last = 6 if panel=="LS" else 5
        for label,state,armed,cmd,count,a,b in (
                ("before","idle",0,"00",0,0,0),("armed","armed",1,"00",0,0,0),
                ("off","sleep-in",1,"10",2,1,0),("on","sleep-out",1,"29",last,1,1),
                ("after","disarmed",0,"00",last,1,1),("other","sleep-in",1,"10",last+2,2,1),
                ("blocked","vm-ack",1,"11",3,1,0)):
            dark = a!=b
            status = "asleep" if dark else "awake"
            on = int(not dark)
            failed = label=="blocked" or (label=="off" and mode=="packetloss") or (label=="on" and mode=="wakefault")
            if failed:
                status="unknown"
            line = (f"mode={'manual' if armed else 'default'} state={status} armed={armed} blocked={int(failed)} "
                    f"stage={state} error={-110 if failed else 0} cleanup=0 source=screen panel={panel} hz={clk} "
                    f"cmd={cmd} submitted={count} done={count} sleeps={a} wakes={b} pm_sleeps=0 pm_wakes=0 pwm_only=0 "
                    f"payload_verified={int(count>0)}")
            if label=="off" and mode=="duplicate":
                line+=" armed=1"
            if label=="on" and mode=="lostcounter":
                line=line.replace(f"done={last}","done=2")
            if label=="after" and mode=="changed":
                line=line.replace('pwm_only=0','pwm_only=1')
            if label=="off" and mode=="pwm":
                line=line.replace("state=asleep","state=awake")
            power=str(0 if on else 4)
            hand = (f"running=1 step=running error=0 lit={on} pid=78071c05 backend=spi1 iram=probe verified=90624 "
                    f"frames=60 rejected=0 suppressed=0 contacts={int(mode=='contact')} blocked=0 epoch=2 "
                    "pm_hold=0 pm_pending=0 pm_lift=0 pm_drained=0")
            for f,value in (('panel_sleep',line),('touch',hand),('actual',str(50*on)),('power',power)):
                write(base/label/f,value)
            if label=='before':
                write(diag/"panel_sleep",line)
                write(root/"bl8000_touch/state",hand)
                write(base/"sys/class/backlight/bl8000/actual_brightness","50")
                write(base/"sys/class/backlight/bl8000/bl_power",power)
        write(diag/"native",f"profile={'lk' if mode=='lk' else 'native'} stage=console error=0 cleanup=0 "
              f"qualified=1 owner=console home=0 active=0 hz={clk} irq=0 shows=6 switches=8 restores=2 failures=0 "
              f"delivered={3 if mode=='early' else 4} cancelled=0 buffers=0 created=3 freed=3")
        write(diag/"status",f"stage=active result=0 link=0 panel={panel} kms_front=0 kms_copies=0 kms_error=0 preview=0 first=1")
        write(diag/"gce",f"gce=off error=0 stop_error=0 phase=complete submits=11 done=11 faults=0 timeouts=0 idle={int(mode!='busy')}")
        write(diag/"native_route","route=checked translation=identity error=0 slot=0 alpha=lk")
        write(diag/"dsi_irq","state=off error=0 cleanup=0 owned=0 active=0 timeouts=0 stream_errors=0")
        proc = subprocess.run(["/bin/sh","-s","once"],cwd=tmp,env={"MOCK":tmp,"MODE":mode,"COPYFILE_DISABLE":"1"},
                              input=s,capture_output=True,text=True,timeout=25)
        success = mode in ("ok","operator")
        assert (proc.returncode==0)==success,(mode,proc.stdout,proc.stderr)
        actions = (base/"commands").read_text().splitlines() if (base/"commands").exists() else []
        active=[a for a in actions if a.startswith(("screen ","panel-sleep "))]
        if mode in ("ok","operator"):
            expected=["panel-sleep arm","screen off","screen on","panel-sleep disarm"]
            if mode=="operator":expected.remove("screen on")
        elif mode=="armfail":expected=["panel-sleep arm"]
        elif mode in ("loss","packetloss","interrupt","unexpected","duplicate","pwm"):
            expected=["panel-sleep arm","screen off"]
        elif mode in ("wakefault","lostcounter"):
            expected=["panel-sleep arm","screen off","screen on"]
        elif mode=="changed":
            expected=["panel-sleep arm","screen off","screen on","panel-sleep disarm"]
        else:expected=[]
        assert active==expected,(mode,active,proc.stdout,proc.stderr)
        if mode in ("old","notty","locked"):
            assert not list((base/"ram").glob("*.tar.gz"))
            return
        arc,=list((base/"ram").glob("*.tar.gz"))
        assert hashlib.sha256(arc.read_bytes()).hexdigest() in proc.stdout
        with tarfile.open(arc,"r:gz")as tar:
            entries={m.name.removeprefix("./"):tar.extractfile(m).read() for m in tar if m.isfile()}
            assert "final.txt" in entries and "result.txt" in entries
            hashes=entries.pop("SHA256SUMS").decode().splitlines()
            assert len(hashes)==len(entries),(mode,len(hashes),sorted(entries))
            for row in hashes:
                digest,n=row.split("  ",1)
                assert hashlib.sha256(entries[n.removeprefix("./")]).hexdigest()==digest
            if mode=="operator":assert b"wake=operator" in entries['result.txt']
            if mode=="ok":assert b"wake=script" in entries['result.txt']
            if mode in ("loss","wakefault","packetloss"):assert b"blocked=1" in entries["final.txt"]


for case in ("ok","operator","old","notty","locked","contact","hot","lk","early","busy","armfail",
             "packetloss","pwm","loss","unexpected","duplicate","interrupt","wakefault","lostcounter","changed"):
    run(case)
run("ok","LS")
print("Panel RAM launcher: 21 cases, no second wake, no retries, early Power and diagnostic receipts checked")
