#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the actual foreground supervisor in a private, synthetic RAM tree."""
import os
from pathlib import Path
import re
import sys
import subprocess
import tempfile

here = Path(__file__).resolve().parent
gl = here.parent
west = gl.parent / "weston"
sys.path.insert(0, str(gl.parents[3] / "scripts/bl8000"))
from check_gl_report import check

source = (gl / "start.sh").read_text()
for script in ("gl-check.sh", "start.sh", "run-gl.sh"):
    subprocess.run(["/bin/sh", "-n", gl / script], check=True)
worker = (gl / "run-gl.sh").read_text()
assert "startup-animation=fade" in (gl / "gl.ini").read_text().splitlines()
assert "--renderer=gl" in worker and "BL8000_KBASE=0.16.1" in worker
assert "LIBGL_ALWAYS_SOFTWARE" not in worker and "pixman" not in worker
assert "exec \"$g/bin/bl8000-jm-info\"" in worker
assert "gpu start" not in worker and "gpu stop" not in worker
manifest = re.search(r'"([a-f0-9]{64})"', source)[1]
fixture = (here / "gl-bench.sh.in").read_text().replace("@MANIFEST@", manifest)


def native(k, bad="", weston=False):
    # Weston can commit a buffer already selected for display.
    e = 1 if k >= 2 and weston else 0
    t = k + e
    s = (f"profile=native stage=console failed_at=none error=0 cleanup=0 qualified=1 "
         f"owner=console home=0 active=0 hz=120 irq=0 probes=3 passes=1 "
         f"shows={7+5*t+e} switches={10+6*k+5*e} restores={3+k} failures=0 "
         f"delivered={5+4*k+5*e} cancelled=0 vblanks={120+35*k} receipt={121+35*k} "
         f"buffers=0 created={7+2*k} freed={7+2*k} flushes={12+12*k} "
         f"exports={2+2*k} attaches={2+2*k} detaches={2+2*k} maps={2+10*t} "
         f"unmaps={2+10*t} fences={2+5*t} cpu_reads=4")
    if bad == "cpu":
        s = s.replace("cpu_reads=4", "cpu_reads=5")
    if bad == "slot":
        s = s.replace("buffers=0", "buffers=1")
    if bad == "maps":
        s = s.replace("unmaps=", "unused=")
    if bad == "stuck":
        s = s.replace("owner=console", "owner=held")
    if bad == "old":
        s = s.replace("hz=120", "hz=90")
    if bad == "sequence":
        s = s.replace(f"receipt={121+35*k}", "receipt=121")
    return s


def stats(k, bad=""):
    t = k + (1 if k==2 else 0)
    s = f"abi=1 armed={2*k} jobs={10*t} raster={5*t} sealed={5*t} accepted={5*t} faults=0"
    if bad == "duplicate":
        s += " armed=2"
    if bad == "gbm":
        s = s.replace("faults=0", "faults=1")
    if bad == "one":
        s = s.replace("accepted=5", "accepted=1")
    if bad == "lost":
        s = s.replace("sealed=5", "sealed=4")
    if bad == "overflow":
        s = s.replace("jobs=10", "jobs=10000000000000001")
    return s


def control(tmp, bad, mode):
    def put(name, value):
        p = tmp / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(value + "\n")

    for name in ("bl8000", "bl8000-west", "bl8000-gl-0161", "bl8000-check"):
        (tmp / "run" / name).mkdir(parents=True, exist_ok=True)
    mount = tmp / "mounts"
    put("mounts", f"tmpfs {tmp}/run tmpfs rw 0 0")
    put("dev/dri/card0", "")
    put("dev/fb0", "")
    put("sys/class/graphics/fb0/name", "bl8000-lk")
    put("sys/class/drm/card0-DSI-1/status", "connected")
    put("sys/class/backlight/bl8000/actual_brightness", "0" if bad == "dark" else "50")
    put("sys/class/backlight/bl8000/bl_power", "0")
    put("sys/class/udc/usb0/state", "configured")
    pre = "sys/kernel/bl8000_display/"
    put(pre + "gce", "gce=off idle=1 error=0 stop_error=0 faults=0 timeouts=0")
    put(pre + "dsi_irq", "source=dsi0-frame state=off owned=0 active=0 error=0 cleanup=0 events=2711 late=196 early=30 stale=6 timeouts=0 stream_errors=0")
    put(pre + "panel_sleep", f"mode=default state=awake armed={int(bad=='dcs')} blocked=0 error=0 cleanup=0")
    put(pre + "status", "stage=active link=0 result=0 kms_front=0 kms_error=0 kms_copies=0 preview=0")
    trial = "run/bl8000-check/run.123456/"
    if bad != "no-prime":
        put(trial + "steps.log", "kernel=4.19.191-bl8000-0.16 mode=gpu-prime uptime_s=50\n"
            "last=gpu-running result=0 cleanup_failed=0 signal=0 uptime_s=56")
        put(trial + "gpu-prime.log",
            "gpu_prime=ok stage=verified result=0 renderer=jm-fragment imported=1 planned=93 "
            f"submitted=93 completed={92 if bad=='partial' else 93} event=1 pending=0 fence=1 "
            "guards=1 detached=1 pixels=1 cleanup=0\n"
            "native_test=ok kind=mali stage=console result=0 done=1 expected=1 copies=0 release=0 cleanup=0")
    k = int(mode == "weston")
    if k == 0 or bad == "stale":
        put(pre + "native", native(k))
        put(pre + "gbm", stats(0 if bad == "stale" else k))
    put("native", native(k+1, bad, bool(k)))
    put("gbm", stats(k+1, bad))

    def paths(s):
        return (s.replace("/run/", str(tmp)+"/run/").replace("'/run'", "'"+str(tmp)+"/run'")
                 .replace('"/run"', '"'+str(tmp)+'/run"').replace(" /run ]", " "+str(tmp)+"/run ]")
                 .replace(":a' /run)", ":a' "+str(tmp)+"/run)")
                 .replace("/sys/", str(tmp)+"/sys/").replace("/proc/mounts", str(mount))
                 .replace("[ -c /dev/", "[ -f "+str(tmp)+"/dev/").replace("/sbin/phone release", "phone release"))
    put("run/bl8000-west/receipt.sh", paths((west / "receipt.sh").read_text()))
    put("run/bl8000-gl-0161/gl-check.sh", paths((gl / "gl-check.sh").read_text()))
    put("ops", "")
    if bad == "prior-failure":
        (tmp / "run/bl8000-check/gl-busy").mkdir()
    if bad == "old-proof":
        put("run/bl8000-check/gl-probe.ok", "old")

    body = paths(source).replace('stat -c \'%u:%a\' /run)', 'stat -c \'%u:%a\' '+str(tmp)+'/run)')
    # The mocked env function intercepts this one, literal worker invocation.
    assert body.count("/usr/bin/timeout") == 1
    cmd = fixture + "\n" + body
    run = subprocess.run(["/bin/sh", "-s", mode], input=cmd, text=True, capture_output=True,
                         cwd=tmp, timeout=12, env={"bench":str(tmp),"bad":bad,"PATH":"/usr/bin:/bin"})
    ops = (tmp / "ops").read_text().split()
    expected = bad == "ok"
    assert (run.returncode == 0) == expected, (mode, bad, ops, run.stderr, run.stdout)
    if bad in {"busy","hot","dcs","hash","lock","partial","no-prime","dark","stale","prior-failure","old-proof"}:
        assert not ops, (mode, bad, ops)
    elif bad == "start":
        assert ops == ["start"]
    elif bad == "khz":
        assert ops == ["start","stop"]
    else:
        assert ops == ["start", "inspect" if mode=="inspect" else "render", "stop"], (mode, bad, ops, run.stderr)
    if expected:
        assert "GPU off" in run.stdout
        assert not (tmp/"run/bl8000-check/gl-busy").exists()
    reports = list((tmp/"run").glob("bl8000-gl.*.txt"))
    if expected:
        assert len(reports) == k + 1 + int(mode != "inspect" and (tmp / "inspected").exists())
        if mode=="inspect":
            (tmp / "inspected").touch()
    checked = 0
    for p in reports:
        text = p.read_text()
        assert not any(secret in text for secret in ("confidential","untrusted","not-for-export"))
        if " mode="+mode+"\n" not in text:
            continue
        checked += 1
        proof = p.read_bytes()
        if expected:
            assert check(proof)[0] == mode
        if not expected and bad in ("missing", "timeout", "js1", "fault", "stage-timeout"):
            message = {"missing":"node-timeout", "timeout":"jm_checkpoint=flags", "js1":"js1-tiler",
                       "fault":"0x00000048", "stage-timeout":"egl-swap-begin"}[bad]
            try:
                check(proof)
            except ValueError as err:
                assert message in str(err), (message,err)
            else:
                raise AssertionError("accepted an admission failure")
        corrupt = [proof.replace(b"js1_t=1", b"js1_t=0"),proof.replace(b"model=9204", b"model=9203"),
                   proof.replace(b"wait_ms=20 ",b"wait_ms=2000 "),proof.replace(b"irq=before",b"irq=after"),
                   proof.replace(b"access=monitor",b"access=render"),proof.replace(b"gpu=off",b"gpu=worker"),
                   proof.replace(b"rail_return=restored",b"rail_return=none"),
                   proof.replace(b"jm_checkpoint=flags",b"jm_checkpoint=epoch"),
                   proof + b"result=0\n", proof[:-4], proof.replace(b"khz=385000",b"khz=385001"),
                   proof.replace(b"renderer=Mali-G68",b"renderer=llvmpipe"),
                   proof.replace(b"bytes=0",b"bytes=501"),proof.replace(b"frames=5",b"frames=6"),
                   proof.replace(b"callbacks=8",b"callbacks=7"),proof.replace(b"before hz=120",b"before hz=90")]
        for candidate in ([proof] if not expected else []) + [x for x in corrupt if x != proof]:
            try:
                check(candidate)
            except ValueError:
                continue
            raise AssertionError((mode, bad, "unexpected valid report"))
    if expected:
        assert checked == 1
        if mode == "inspect":
            assert not (tmp/"run/bl8000-check/gl-0161-probe.ok").exists()
    if "start" in ops and not expected:
        assert (tmp/"run/bl8000-check/gl-busy").is_dir()
    if bad == "prior-failure":
        assert (tmp/"run/bl8000-check/gl-busy").is_dir()
    return run


cases = ("ok","lock","busy","dark","hot","dcs","no-prime","partial","hash",
         "start","khz","pixels","timeout","stage-timeout","cable","stop","leak","fault","count",
         "cpu","slot","lost","maps","stuck","old","sequence","gbm","duplicate","one","overflow",
         "js1","missing","double","nocaps","wrong-access","prior-failure","rail")
for case in cases:
    with tempfile.TemporaryDirectory() as td:
        control(Path(td), case, "probe")
for case in ("ok","soft","unpublished","stale","timeout","fault","stop"):
    with tempfile.TemporaryDirectory() as td:
        control(Path(td), "ok", "probe")
        control(Path(td), case, "weston")
monitor = ("ok","missing","timeout","js1","wrong-access","nocaps","double","inspect-change",
           "inspect-render","stop","prior-failure")
for case in monitor:
    with tempfile.TemporaryDirectory() as td:
        control(Path(td),case,"inspect")
with tempfile.TemporaryDirectory() as td:
    here_tmp = Path(td)
    control(here_tmp,"ok","inspect")
    control(here_tmp,"old-proof","weston")
    assert not (here_tmp / "run/bl8000-check/gl-0161-probe.ok").exists()
print(f"GL launcher: {len(cases)+7+len(monitor)+1} cases, admission stages, monitor isolation, no software fallback and cleanup checked")

# Exercise the actual standalone Arch reader on three generated reports.
with tempfile.TemporaryDirectory() as td:
    target = Path(td)
    paths = []
    for stage in ("inspect","probe","weston"):
        control(target, "ok", stage)
        paths.append(next(p for p in (target/"run").glob("bl8000-gl.*.txt")
                          if p.read_text().splitlines()[0].endswith("mode="+stage)))
    reader = gl.parents[3]/"scripts/bl8000/check_gl_report.py"
    def analyse(selection, expected):
        result = subprocess.run([sys.executable, "-I", "-B", reader, *selection],
                                text=True, capture_output=True, timeout=20)
        assert result.returncode==expected, (result.stdout,result.stderr)
        return result
    result = analyse(paths,0)
    assert "JM 11.38" in result.stdout and "DSI " in result.stdout
    analyse(paths[1:],0)
    analyse(paths[::-1],1)
    analyse([paths[0],paths[2]],1)
    other = target/"variant.txt"
    other.write_bytes(paths[1].read_bytes().replace(b"revision=1010",b"revision=1000"))
    analyse([other],0)
    analyse([paths[0],other],1)
print("GL reader: one, two and three reports, wrong order, skipped rendering and changed revision checked.")
