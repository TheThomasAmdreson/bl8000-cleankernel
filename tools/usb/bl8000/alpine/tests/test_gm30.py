#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Independent arithmetic for the GM30 profile and C path. No device input."""
from fractions import Fraction
from pathlib import Path
import os
import shlex
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[5]
src = root / 'scripts/bl8000/gm30'
sys.path.insert(0, str(src))
import analyze

def line(x0, y0, x1, y1, x):
    return y0 if x0 == x1 else y0 + int(Fraction((x-x0)*(y1-y0),x1-x0))


def expected(t, rac):
    i = next(i for i, v in enumerate(tables[1:],1) if v[0] <= t)
    lo, hi = tables[i], tables[i-1]
    def thermal(a, b):
        return line(lo[0], a, hi[0], b, t)
    vmin = thermal(lo[1],hi[1])
    amps = -thermal(lo[2],hi[2])
    q, v, r = zip(*(tuple(map(thermal,a,b)) for a,b in zip(lo[3],hi[3])))
    def capacity(u):
        pos = next((j for j in range(100) if v[j] < u),100)
        return q[-1] if pos==100 else line(v[pos],q[pos],v[pos-1],q[pos-1],u)
    def voltage(u, resistance):
        ir = int(Fraction((resistance+75)*amps,1000))
        return u + int(Fraction(ir+5,10))
    v0 = vmin - amps*rac*10//10000
    q0 = capacity(v0)
    ds = [n*10000//q0 for n in q]
    hirow = max(j for j in range(99) if ds[j] < 10000 and voltage(v[j],r[j]) > vmin)
    def at(d, seq):
        j=hirow
        return line(ds[j],seq[j],ds[j+1],seq[j+1],d)
    for d in range(ds[hirow+1],ds[hirow]-1,-10):
        v1 = at(d,v)
        if voltage(v1,at(d,r)) > vmin:
            break
    else:
        raise AssertionError("unexpected missing compensated crossing")
    q1 = capacity(v1)
    j = next(j for j in range(100) if v[j] <= 39842)
    ds = [n*10000//q1 for n in q]
    d0 = line(v[j-1],ds[j-1],v[j],ds[j],39842)
    quse = q1*9625//10000*9960//10000*9892//10000
    return vmin, v0, q0, v1, q1, quse, d0


tables = analyze.profiles(root / 'Documentation/bl8000/factory.dts')
assert tables == analyze.profiles(root / 'arch/arm64/boot/dts/mediatek/bl8000/mt6877-bl8000-lk.dts')
with tempfile.TemporaryDirectory(prefix='bl8000-gm30-model-') as tmp:
    build = Path(tmp)
    for test, sources in (("initial", ["gm30_initial.c","test_initial.c"]), ("v", ["test_v.c"])):
        binary = build / test
        subprocess.run(shlex.split(os.getenv("HOSTCC","cc")) +
                       ["-O2","-Wall","-Wextra","-Werror","-std=c11", "-I",str(src)] +
                       [str(src/x) for x in sources] + ["-o", str(binary)],check=True)
        subprocess.run([binary],check=True)
    exe = analyze.build(build, tables, 'test_profile.c')
    rows = subprocess.check_output([exe], text=True).splitlines()
    tested = set()
    for row in rows:
        t,rac,m,v0,q0,v1,q1,car,quse,d0,dod,soc = map(int,row.split())
        assert (m,v0,q0,v1,q1,quse,d0) == expected(t,rac)
        assert dod == d0-int(Fraction(car*10000,quse)) and soc == 10000-dod
        tested.add((t,rac,car))
    assert len(tested) == len(rows) == 61*8*3
    print("GM30: 1464 independent battery0 profile, double Vboot, Quse and C vectors passed.")
    exe = analyze.build(build,tables)
    sample = """BL8000 snapshot v1
kernel=4.19.191-bl8000-0.6
uptime_s=125
--- phone gauge ---
sample=ok error=0 age_ms=80 at_ms=124920 decic=250 swcid=5920 spare_hi=20 ui_hi=a6 con0=4c00 fg_init=1 pair=1 delta_deci_mah=-100 nag_err=0 nag_pair=0411,5000,0100,0000,0002,0000,0000,0123,0000,d012 lk_fields=15 lk_v10=40000 lk_i10=-1200 lk_r_mohm=110 lk_shutdown_s=20
result=ok

end missing_sections=0
"""
    p = build/'sample'
    p.write_text(sample)
    args = analyze.observation(p)
    text = subprocess.check_output([str(exe),*map(str,args)], text=True)
    assert "4011.7" in text and "-0.12" in text and "отсчётов 2" in text
    assert "Текущий SOC неизвестен" in text
    for a,b in (("lk_fields=15","lk_fields=3"),("lk_i10=-1200","lk_i10=--1"),
                ("lk_v10=40000","lk_v10=40000 lk_v10=0"),("nag_pair=","nag_pair=99999"),
                ("lk_r_mohm=110","lk_r_mohm=0"),("0.6","0.5"),("result=ok","result=unavailable")):
        p.write_text(sample.replace(a,b))
        try:
            analyze.observation(p)
        except ValueError:
            continue
        raise AssertionError("accepted invalid gauge input")
    print("GM30: snapshot, NAFG, no control output and incomplete inputs passed.")
