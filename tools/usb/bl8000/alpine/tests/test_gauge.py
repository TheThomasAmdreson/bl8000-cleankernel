#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare the BL8000 gauge to both DTs and optionally to the original Image."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import tempfile
import zlib

here=Path(__file__).resolve().parent
root=here.parents[4]
driver=(root/'drivers/power/supply/bl8000-gauge.c').read_text()
battery=(root/'drivers/power/supply/mt6359p-battery.c').read_text()
header=(root/'include/linux/power/bl8000-gauge.h').read_text()
ap=argparse.ArgumentParser(description=__doc__)
ap.add_argument("--image",type=Path)
args=ap.parse_args()

def fn(text,sig):
    i=text.index(sig)
    return text[i:text.index("\n}\n",i)+3]

if args.image:
    img=args.image.read_bytes()
    assert hashlib.sha256(img).hexdigest()=="d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35"
    for idx,off,mask,bit in ((10,8,65535,0),(0x675,0xd0a,1,0),(0x678,0xd0a,1,3),
                             (0x6a0,0xd16,65535,0),(0x6a1,0xd18,65535,0),
                             (0x6b1,0xd38,65535,0),(0x6b2,0xd3a,0x3fff,0),
                             (0x83e,0x10aa,0x7fff,0),(0x83f,0x10aa,1,15),
                             (0x84a,0x10b6,0x7fff,0),(0x84b,0x10b6,1,15)):
        assert struct.unpack_from('<IHHB',img,0x1a1d318+12*idx)==(idx,off,mask,bit)
    assert struct.unpack_from('<3H',img,0x1e0ac00)==(42,255,8)
    assert struct.unpack_from('<3H',img,0x1e0ac54)==(36,255,8)
    def instruction(addr):
        return struct.unpack_from('<I',img,addr)[0]
    for pos,imm in ((0x850ab8,0x6a0),(0x850ac4,0x6a1),(0x850b70,85),
                    (0x84f914,0x6b1),(0x84f920,0x6b2),(0x84ec88,0xd9a),
                    (0x84ec8c,127),(0x84ec90,9),(0x84e6b0,63000),(0x852834,63000),
                    (0xd487fc,10000),(0xd45944,58),(0xd48a5c,73),(0xd48a94,71)):
        word=instruction(pos)
        assert word & 0xffe00000==0x52800000 and ((word>>5)&65535)==imm,hex(pos)
    for pos,target in ((0xb15a4,0xa258a8),(0x851528,0xb85e54),(0x851530,0xb85c80),
                       (0xd48af4,0xd486ec),(0xd48c48,0xd45bf8)):
        word=instruction(pos)
        assert word>>26==0x25 and pos+4*(((word&0x3ffffff)^0x2000000)-0x2000000)==target
    assert struct.unpack_from('<4i',img,0x1e76e4c)==(2946,2712,2490,1965)
    print("Gauge Image: latch, CAR, time, saved fields, OCV, GM30 and live SOC consumer verified.")

rows=[]
for path in ('Documentation/bl8000/factory.dts',
             'arch/arm64/boot/dts/mediatek/bl8000/mt6877-bl8000-lk.dts'):
    dt=(root/path).read_text()
    tables=[]
    for i in range(5):
        m=re.search(r'battery0_profile_t%d = <([^>]+)>;'%i,dt)
        t=[int(x,0) for x in m[1].split()]
        assert len(t)==300 and t[0]==0 and t[-3]==81089
        assert all(t[j+3]>t[j] and t[j+4]<=t[j+1] for j in range(0,297,3))
        crc=zlib.crc32(struct.pack('>300I',*t))
        assert f'0x{crc:08x}' in driver
        tables.append(t)
    assert all(t[::3]==tables[0][::3] for t in tables)
    if rows:assert tables==rows
    rows=tables

body=driver[driver.index('#define FG_TABLES'):driver.index('static int fg_curves(')]
body+=driver[driver.index('static int bmd_percent'):driver.index('static ssize_t fg_state_show(')]
body=body[:body.index("static struct fg_lk boot;")]
counts=fn(battery,'static int mt6359p_fg_latched(')
counts+=fn(battery,'static int bl8000_nag_pair(')
h=header[header.index('struct bl8000_fg_raw {'):header.index('};')+2]
code=(here/'gauge_io.c.in').read_text().replace('/* HEADER */',h).replace('/* LATCH */',counts)
code=code.replace('/* LOGIC */',body).replace('/* TABLES */',',\n'.join('{'+','.join(map(str,r))+'}' for r in rows))
assert 'bl8000_gauge_publish(' not in driver[driver.index('static ssize_t fg_state_show('):]
assert 'regmap_write' not in driver and 'regmap_update_bits' not in driver
with tempfile.TemporaryDirectory() as temp:
    exe=Path(temp)/'gauge'
    subprocess.run(shlex.split(os.environ.get('HOSTCC','cc'))+
                   ['-Wall','-Wextra','-Werror','-std=gnu11','-O2','-x','c','-','-o',exe],input=code,text=True,check=True)
    subprocess.run([exe],check=True)
