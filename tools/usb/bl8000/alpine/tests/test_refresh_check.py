#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the actual refresh script and reader on isolated synthetic data."""
from pathlib import Path
import os
import shlex
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
APP = HERE.parent
TOP = HERE.parents[4]
sys.path.insert(0, str(TOP / "scripts/bl8000"))


def values(hz):
    porch = {60: 2584, 90: 889, 120: 40}[hz]
    clock = (1128 * (2500 + porch) * hz + 500) // 1000
    return porch, clock


def init_mock(tmp, goal, fault=""):
    folder = Path(tmp)
    (folder / "run/bl8000").mkdir(parents=True)
    (folder / "pwm").mkdir()
    (folder / "pwm/actual_brightness").write_text("50\n")
    (folder / "pwm/bl_power").write_text("0\n")
    (folder / "state").write_text("configured\n")
    (folder / "at").write_text("0\n")
    (folder / "time").write_text("50000\n")
    (folder / "uptime").write_text("500.00 0.00\n")
    (folder / "display").mkdir()
    (folder / "mounts").write_text("tmpfs ./run tmpfs rw 0 0\n")
    for i, hz in enumerate([120, goal, 120]):
        stage = folder / f"p{i}"
        stage.mkdir()
        def write(name, row):
            (stage / name).write_text(row + "\n")
        vfp, khz = values(hz)
        if fault == "clock" and i == 1:
            vfp += 1
        write("mode", f"native_mode=1 hz={hz} vfp={vfp} clock_khz={khz}")
        at = [500070, 504000, 507930][i]
        if fault == "energy":
            at += 7120*i
        common = (f"available=1 hz={hz} boot_hz=120 vfp={values(hz)[0]} measured_mhz={hz*1000} "
                  f"changes={i} error=0 blocked=0 recovery=0 rollback=none live=1 read_err=0 "
                  f"eligible=1 applied_hz={hz} backend=gce6 held=0 rdma_uf=0 rdma_abnormal=0 "
                  "dsi_uf=0 dsi_relay=0")
        write("refresh", common + f" at_ms={at} stage=measured requested=0 submitted=0 switched=0 vram_match=1")
        write("change", common + f" at_ms={at-3810} stage=verified requested={hz} submitted=1 write_ok=1 switched=1 allowed=1")
        write("native_route", "route=checked error=0 translation=identity port32=0 port33=0 alpha=lk")
        write("status", "stage=active result=0 link=0 kms_front=0 kms_copies=0 kms_error=0 preview=0 first=1")
        profile = "lk" if fault == "lk" else "native"
        count = 4+4*i if fault != "dropped" else 4
        write("native", f"profile={profile} stage=console failed_at=none error=0 cleanup=0 qualified=1 "
              f"owner=console home=0 active=0 hz={hz} irq=0 failures=0 cancelled=0 buffers=0 "
              f"shows={6+5*i} switches={8+6*i} restores={2+i} delivered={count} "
              f"vblanks={810+450*i} receipt={811+450*i} created={3+2*i} freed={3+2*i} maps=0 unmaps=0")
        write("dsi_irq", f"source=dsi0-frame state=off owned=0 active=0 error=0 cleanup=0 hz={hz} "
              f"timeouts=0 stream_errors=0 starts={4+2*i} stops={4+2*i} callbacks={817+457*i} "
              f"cadence_us={1000000//hz}")
        gce = ("gce=off error=0 stop_error=0 idle=1 faults=0 timeouts=0 phase=complete "
               f"vfp_tests={i} vfp_submits={i} vfp_done={i}")
        write("gce", gce + f" thread=0 tests={3+3*i} submits={11+10*i} done={11+10*i}")
        write("queue", gce + f" thread={0 if fault=='thread' else 6} tests={1+3*i} submits={3+10*i} done={3+10*i}")
        if not i:
            for name in ("native", "native_route", "dsi_irq", "gce", "status", "refresh"):
                (folder / "display" / name).write_bytes((stage / name).read_bytes())


def fixture():
    s = (APP/"phone-refresh-check").read_text()
    shim = (HERE/"rate_bench.sh.in").read_text()
    # The two commands read only the private fixture files. Their output is
    # never executed. The production script itself has no path overrides.
    s = s.replace("/sbin/phone", "emulated")
    s = s.replace("/run", "$MOCK/run")
    s = s.replace('''awk '$2=="$MOCK/run"''', '''awk -v run="$MOCK/run" '$2==run''')
    for path, name in (("/sys/kernel/bl8000_display","display"),
                       ("/sys/class/backlight/bl8000","pwm"),
                       ("/sys/class/udc/usb0/state","state"),
                       ("/proc/uptime","uptime"), ("/proc/mounts","mounts")):
        s = s.replace(path, "$MOCK/"+name)
    assert "/sys/" not in s and "/proc/" not in s and "/sbin/phone" not in s
    return s.replace("usage() {", shim + "\nusage() {", 1)


def invoke(goal, fault="", energy=False):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        init_mock(root,goal,"energy" if energy and not fault else fault)
        args = ["energy"] if energy else []
        proc = subprocess.run(["/bin/sh","-s",*args,str(goal)], cwd=tmp,
                              input=fixture(),text=True,capture_output=True,timeout=70,
                              env={"MOCK":".", "FAULT":fault, "GOAL":str(goal)})
        calls = (root / "calls").read_text().splitlines() if (root / "calls").exists() else []
        files = list((root/"run").glob("bl8000-rate.*.txt"))
        context = (fault, calls[-5:], proc.stdout, proc.stderr)
        assert bool(proc.returncode) == bool(fault), context
        if fault in ("version", "lock"):
            assert not files and calls==["release"],context
            return
        assert len(files)==1,context
        data = files[0].read_bytes()
        rows = data.decode().splitlines()
        assert (rows[-1]=="result=0 stage=complete last=back")== (not fault),context
        if not energy:
            assert not any(c in ("battery","usb-meter") for c in calls),context
        if not fault:
            assert calls.count("kms flip")==calls.count("kms probe")==2
            assert calls.count("refresh restore")==calls.count("refresh "+str(goal))==1
            if energy:
                assert calls.count("battery")==calls.count("usb-meter")==9
        return data,calls


def check_cli():
    # Use the actual KMS info path and hardware-free dispatch fixture from
    # test_kms. Require the mode to contain the exact live VFP and clock.
    s = (HERE / "native_io.c.in").read_text()
    start=s.index("#define N_MODE ")
    stop=s.index("\n\n", start)
    template=s[start:stop]
    assert ".vrefresh=120" in template and ".clock=343814" in template
    with tempfile.TemporaryDirectory() as tmp:
        out=Path(tmp)/"reader"
        for hz in (60,90,120):
            porch,k=values(hz)
            t=template.replace(".vrefresh=120",f".vrefresh={hz}").replace(".clock=343814",f".clock={k}")
            t=t.replace(".vsync_start=2500",f".vsync_start={2460+porch}")
            t=t.replace(".vsync_end=2502",f".vsync_end={2462+porch}").replace(".vtotal=2540",f".vtotal={2500+porch}")
            code=s[:start]+t+s[stop:]
            # Only GETRESOURCES/GETCONNECTOR/GETCRTC. All three queries run.
            code=code.replace('assert(!exercise(KMS_INFO,GOOD));','assert(!exercise(KMS_INFO,GOOD)); return 0;')
            cmd=shlex.split(os.environ.get('HOSTCC','cc'))+['-std=gnu11','-O2','-UNDEBUG','-Wall','-Wextra',
                 '-Wformat=2','-Werror','-I',str(APP),'-x','c','-','-o',str(out)]
            subprocess.run(cmd,input=code,text=True,check=True)
            result=subprocess.check_output([out],text=True)
            assert result.splitlines()[-1]==f"native_mode=1 hz={hz} vfp={porch} clock_khz={k}",result

def rejected(report, reader):
    try:
        reader.study(report)
    except ValueError:
        return
    raise AssertionError("bad report accepted")


def focused():
    import check_rate_report as reader
    check_cli()
    simple,_=invoke(90)
    energy,_=invoke(60,energy=True)
    assert len(reader.study(simple))==6
    verified=reader.study(energy)
    assert any("-300.0" in row and "Дрейф" in row for row in verified)
    for data in (simple,energy):
        rows=data.splitlines(keepends=True)
        for i in range(len(rows)):
            rejected(b"".join(rows[:i]+rows[i+1:]),reader)
            rejected(b"".join(rows[:i]+rows[i:]+rows[i:i+1]),reader)
        for before,after in (
                (b'release=0.16',b'release=0.15'),(b'level=50',b'level=0'),
                (b'changes=1',b'changes=0'), (b'vfp_done=1',b'vfp_done=0'),
                (b'submits=13',b'submits=12'),(b'done=4 copies=0',b'done=3 copies=0'),
                (b'copies=0',b'copies=1'),(b'sequence=1200',b'sequence=0'),
                (b'maps=0 unmaps=0',b'maps=1 unmaps=0'),
                (b'clock_khz=343814',b'clock_khz=343812'),
                (b'cadence_us=8333',b'cadence_us=20000'),
                (b'callbacks=1274',b'callbacks=817'),(b'created=5',b'created=3'),
                (b'active=0',b'active=2'),(b'switches=14',b'switches=13'),
                (b'restores=3',b'restores=2'),(b'shows=11',b'shows=12'),
                (b'delivered=8',b'delivered=5'),(b'vblanks=1260',b'vblanks=811'),
                (b'receipt=1261',b'receipt=813'),(b'at_ms=500070',b'at_ms=0'),
                (b'measured_mhz=120000',b'measured_mhz=109000'),
                (b'stage=complete',b'stage=interrupted'),(b'result=0',b'result=1'),
                (b'point=base',b'point=base point=low'),(b'last=back',b'last=back other=1')):
            assert before in data,before
            rejected(data.replace(before,after,1),reader)
    for before,after in (
            (b'voltage_uv=4230000',b'voltage_uv=na'),(b'current_ua=108700',b'current_ua=-108700'),
            (b'fg_raw=182',b'fg_raw=183'),(b'ntc_mv=719',b'ntc_mv=713'),
            (b'raw_die=113',b'raw_die=1'),(b'vbus_uv=5000000',b'vbus_uv=5000001'),
            (b'raw_vbus=800',b'raw_vbus=0'),(b'raw_ibus=160',b'raw_ibus=155'),
            (b'elapsed_ms=300',b'elapsed_ms=1200'),(b'start_ms=502070',b'start_ms=501000'),
            (b'index=1',b'index=2'),(b'aicr_set_ua=500000',b'aicr_set_ua=100000'),
            (b'source=1',b'source=4'),(b'generation=3',b'generation=4')):
        assert before in energy
        rejected(energy.replace(before,after,1),reader)
    # A lone clock may be valid for another panel. Require one family
    # across both mode sets and both returns to the original configuration.
    mixed=simple.replace(b"clock_khz=344051",b"clock_khz=341644")
    assert mixed!=simple
    rejected(mixed,reader)
    for constant in (b"339927",b"341644"):
        all_fixed=simple.replace(b"clock_khz=343814",b"clock_khz="+constant)
        reader.study(all_fixed.replace(b"clock_khz=344051",b"clock_khz="+constant))
    stalled=energy.replace(b"start_ms=502070 end_ms=502420",b"start_ms=515070 end_ms=515420")
    rejected(stalled,reader)
    # Signed ones' complement of 182, exactly the same magnitude.
    discharge=energy.replace(b'fg_raw=182',b'fg_raw=65353').replace(b'current_ua=108700',b'current_ua=-108700')
    assert any('-459.8' in s for s in reader.study(discharge))
    invalid=b"format=bl8000-rate-v1 release=0.16 target=90 energy=0\nresult=1 stage=PRIVATE_TOKEN last=low\n"
    try:
        reader.study(invalid)
    except ValueError as exc:
        assert 'PRIVATE_TOKEN' not in str(exc)
    else:
        raise AssertionError("failed report accepted")
    ambiguous=energy.replace(b'raw_ibus=136',b'raw_ibus=160').replace(b'ibus_ua=340000',b'ibus_ua=400000')
    assert any("Вывод об экономии делать нельзя" in l for l in reader.study(ambiguous))
    for fault in ("thread","probe","battery","usb"):
        output, calls=invoke(90,fault,fault in ("battery","usb"))
        rejected(output,reader)
        assert "refresh restore" not in calls
        if fault=="thread":assert "kms probe" not in calls
        if fault=="probe":assert "kms flip" not in calls
        if fault=="battery":assert "usb-meter" not in calls
        if fault=="usb":assert calls.count("usb-meter")==1
    print("Refresh check: 60/90/120 mode info, VFP, flips, recovery, A-B-A power and mixed-report rejection passed.")


def extended():
    import check_rate_report as reader
    for fault in ("version","lock","lk","light","clock","dropped","link","meter","error","restore","flip"):
        result=invoke(60,fault,fault=="meter")
        if result:
            output,calls=result
            rejected(output,reader)
            assert calls.count("refresh restore")==int(fault=="restore"),(fault,calls)
            if fault=="meter":assert calls.count("usb-meter")==1
            if fault=="lk":assert not any(c.startswith("refresh ")for c in calls)
    for goal in (60,90):
        for energy in (False,True):
            reader.study(invoke(goal,energy=energy)[0])
    print("Optional refresh script matrix, injected failures and two sampling profiles passed.")


if __name__=="__main__":
    focused()
    if sys.argv[1:]==["--extended"]:
        extended()
    elif sys.argv[1:]:
        raise SystemExit(2)
