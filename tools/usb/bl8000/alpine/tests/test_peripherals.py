#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise CLI allowlists, sample conversion and synthetic evdev reports."""
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
code = (here.parent / 'peripherals.c').read_text()
mock = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
struct input_event { unsigned short type, code; int value; };
struct input_absinfo { int value, minimum, maximum; };
struct input_id { unsigned int bustype; };
enum {EV_SYN, EV_ABS, ABS_MT_SLOT, ABS_MT_TRACKING_ID, ABS_MT_POSITION_X,
      ABS_MT_POSITION_Y, SYN_DROPPED, SYN_REPORT, BUS_SPI};
#define EVIOCGABS(x) (x)
#define EVIOCGNAME(s) 22
#define EVIOCGID 23
static int untrusted;
#define geteuid() untrusted
static int64_t monotonic_us(void){return 1;}
static int devices_cmd(const char *arg){assert(!strcmp(arg,"touch"));return 0;}
'''
tail = r'''
static int event(struct tap *t, int type, int code, int v)
{
    struct input_event e={type,code,v};
    return input_step(t,&e);
}
int main(int argc, char **argv)
{
    struct tap t={0};
    struct touch_sample a,b;
    long val;
    if(argc>1) {
        untrusted=getenv("NOT_ROOT")!=NULL;
        return peripheral_cmd(argc,argv);
    }
    assert(value("a=1 current_ua=-500\n","current_ua=",&val) && val==-500);
    assert(touch_sample_ok("running=1 step=running error=0 lit=1 epoch=1 blocked=0 contacts=0 frames=22 rejected=0\n",&a));
    b=a;assert(!touch_sample_pair(&a,&b));
    b.frames+=2;assert(touch_sample_pair(&a,&b));
    b.rejected++;assert(!touch_sample_pair(&a,&b));
    b.rejected--;b.epoch+=2;assert(!touch_sample_pair(&a,&b));
    assert(!touch_sample_ok("running=1 step=running error=0 lit=0 epoch=1 blocked=0 contacts=0 frames=25 rejected=0\n",&b));
    assert(!touch_sample_ok("running=1 step=running error=0 lit=1 epoch=1 blocked=1 contacts=0 frames=25 rejected=0\n",&b));
    assert(!value("a=1 current_ua=na\n","current_ua=",&val));
    assert(!value("current_ua=500x\n","current_ua=",&val));
    assert(!value("current_ua=5000000000\n","current_ua=",&val));
    assert(!event(&t,EV_ABS,ABS_MT_TRACKING_ID,0));
    assert(!event(&t,EV_ABS,ABS_MT_POSITION_X,1079));
    assert(!event(&t,EV_ABS,ABS_MT_POSITION_Y,2459));
    assert(!event(&t,EV_ABS,ABS_MT_SLOT,9));
    assert(!event(&t,EV_ABS,ABS_MT_TRACKING_ID,8));
    assert(!event(&t,EV_SYN,SYN_REPORT,0));
    assert(t.peak==2&&t.frames==1);
    assert(!event(&t,EV_ABS,ABS_MT_TRACKING_ID,-1));
    assert(!event(&t,EV_SYN,SYN_REPORT,0));
    assert(!event(&t,EV_ABS,ABS_MT_SLOT,0));
    assert(!event(&t,EV_ABS,ABS_MT_TRACKING_ID,-1));
    assert(event(&t,EV_SYN,SYN_REPORT,0)==1);
    assert(event(&t,EV_SYN,SYN_DROPPED,0)<0);
    assert(event(&t,EV_ABS,ABS_MT_SLOT,10)<0);
    assert(event(&t,EV_ABS,ABS_MT_POSITION_X,-1)<0);
    assert(event(&t,EV_ABS,ABS_MT_POSITION_Y,2460)<0);
    return 0;
}
'''
code = code.replace('#include <linux/input.h>', '').replace('#include "phone.h"', mock)
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    exe = root / 'peripherals'
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Wformat=2", "-Werror",
                    "-DBL_TEST_ROOT=" + json.dumps(tmp), "-x", "c", "-", "-o", str(exe)],
                   input=code + tail, text=True, check=True)
    subprocess.run([exe], check=True)

    def put(rel, txt=''):
        p = root / 'sys' / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(txt)
        return p

    def run(*cmd, rc=0, root_user=True):
        env = dict(os.environ)
        env.pop('NOT_ROOT', None)
        if not root_user:
            env['NOT_ROOT'] = '1'
        r = subprocess.run([exe, *cmd], capture_output=True, text=True, env=env)
        assert r.returncode == rc, (cmd, r.returncode, r.stdout, r.stderr)
        return r.stdout

    run('battery', rc=1)
    sample = ('voltage_uv=3765000 current_ua=-95200 temp_decic=256 vbif_mv=2800 ntc_mv=800 '
              'fg_raw=65000 voltage_err=0 current_err=0 temp_err=0\n')
    bat = put("class/power_supply/mt6359p-battery/device/sample", sample)
    output = run("battery")
    assert "3.765 V" in output and "-95.200 mA (from cell)" in output and "25.6 C" in output
    bat.write_text(sample.replace('-95200', '94000').replace('temp_err=0', 'temp_err=-5'))
    output = run('battery', rc=1)
    assert 'into cell' in output and '25.6 C' not in output
    bat.write_text(sample.replace('3765000', 'na').replace('-95200', '0'))
    assert 'zero reading' in run('battery', rc=1)
    bat.write_text("bad\x1b[34m\n")
    assert '\x1b' not in run('battery', rc=1)
    put("class/power_supply/primary_chg/device/power_state", "state=progress ichg_set_ua=500000\n")
    assert 'progress' in run('charger', rc=1)
    put("kernel/bl8000_divider", "device=sc8541 id=41 enabled=0 vbus_low=0 status=00\n")
    assert 'programmed limits' in run('charger')
    run('usb-meter', rc=1)
    ok = ("stage=ok error=0 blocked=0 die_c=44 vbus_uv=5000000 ibus_ua=450000 "
          "raw_die=119 raw_vbus=800 raw_ibus=180 elapsed_ms=353 online=1\n")
    meter = put("class/power_supply/primary_chg/device/usb_meter", ok)
    for args in (('usb-meter','now'), ('usb-meter','last','again')):
        run(*args,rc=2)
    run('usb-meter', rc=2, root_user=False)
    result=run('usb-meter')
    assert '44 C' in result and '5.000 V 450.0 mA' in result and '2.250 W' in result
    meter.write_text(ok.replace("450000", "342000"))
    assert '342.0 mA' in run('usb-meter')
    for bad in (ok.replace("450000", "450001"), ok.replace("119", "120"),
                ok.replace("800 ", "801 "), ok.replace("353", "1200"),
                ok.replace("raw_ibus=180 ", ""), ok.rstrip() + " cleanup=-5\n", ok + ok):
        meter.write_text(bad)
        assert 'Controller input' not in run('usb-meter', rc=1)
    failed = "stage=restore error=-110 blocked=1 channel=8 elapsed_ms=201 detail=report cleanup=-16"
    meter.write_text(failed + "\n")
    assert failed in run("usb-meter", rc=1)
    for msg in ('stage=restore error=-5 blocked=1', 'stage=conversion error=-110 blocked=0',
                'stage=ok error=0 blocked=0 die_c=4 vbus_uv=na ibus_ua=555 online=1'):
        meter.write_text(msg+'\n')
        assert 'Controller input' not in run('usb-meter', rc=1)
    t = put('kernel/bl8000_touch/command')
    put('kernel/bl8000_touch/state', 'running=0 step=off error=0\n')
    put('kernel/bl8000_sensors/status', 'scp=online\n')
    put('kernel/bl8000_sensors/results', 'accel id=0 model=-\nmag id=1 model=-\n')
    s = put('kernel/bl8000_sensors/query')
    assert "running=0" in run("touch") and "model=-" in run("sensors")
    assert not t.read_text() and not s.read_text()
    for path, target, ops in ((t, 'touch', ['start','stop','identify']),
                              (s, 'sensors', ['identify','mag','gyro','accel','pressure',
                                              'light','proximity'])):
        for op in ops:
            path.write_text('')
            run(target, op, rc=2, root_user=False)
            run(target, op, 'extra', rc=2)
            run(target, op + '\n', rc=2)
            run(target, 'firmware', rc=2)
            assert not path.read_text()
            run(target, op)
            assert path.read_text() == op
    for name in ('accel','gyro','mag','light','proximity'):
        s.write_text('')
        run('sensors','sample',name,rc=2,root_user=False)
        assert not s.read_bytes()
        run('sensors','sample',name)
        assert s.read_text()=='sample '+name
    s.write_text('')
    for name in ('pressure','identify','arbitrary','stop','mag\n','light cmd'):
        run('sensors','sample',name,rc=2)
    assert not s.read_bytes()
    run('sensors','stop')
    assert s.read_text()=='stop'
    run('touch', 'test', rc=1)
    for pid in ('ffffffff', '00000000', 'ffff', '01234xyz', '12345678\n', '123456789'):
        run('touch', 'load', pid, rc=2)
    run('touch', 'load', '7807a5a5', rc=2, root_user=False)
    assert t.read_text()=='identify'
    assert 'running=0' in run('touch', 'load', '7807a5a5')
    assert t.read_text()=='load 7807a5a5'
    t.unlink()
    t.symlink_to(bat)
    run('touch', 'start', rc=1)
    assert bat.read_text() == "bad\x1b[34m\n"
    print("Peripherals CLI: allowlists, evdev, charge limits and signed partial snapshots passed.")
