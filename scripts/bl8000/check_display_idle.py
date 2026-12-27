#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Read-only reconstruction of BL8000 handoff constants. Never opens a device."""
from pathlib import Path
import argparse
import hashlib
import re
import struct

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('image', type=Path)
parser.add_argument('lk', type=Path)
parser.add_argument('dts', type=Path)
a = parser.parse_args()
img = a.image.read_bytes()
lk = a.lk.read_bytes()
dt = a.dts.read_text()
base = 0xffffff8008080000


def require(ok, label):
    if not ok:
        raise ValueError(label)


require(hashlib.sha256(img).hexdigest() == 'd3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35',
        'Unexpected BL8000 Image')
require(hashlib.sha256(lk).hexdigest() == 'be91c7c1827e84b7937f0c1d6e92786cb7a068bc72d13e605e532d801f486564',
        'Unexpected LK core')


def word(off):
    return struct.unpack_from('<I', img, off)[0]


def ptr(off):
    return struct.unpack_from('<Q', img, off)[0] - base


def branch(off, link=True):
    val = word(off)
    require(val >> 26 == (0x25 if link else 5), f'Branch at {off:#x}')
    return off + 4 * (((val & 0x3ffffff) ^ 0x2000000) - 0x2000000)


def const(*offsets):
    dest = word(offsets[0]) & 31
    value = 0
    for i, off in enumerate(offsets):
        v = word(off)
        require(v & 0x7f80001f == (0x52800000 if not i else 0x72800000) | dest,
                f'Unexpected constant load {off:#x}')
        require(((v >> 21) & 3) == i, f'Unexpected MOVZ/K shift at {off:#x}')
        value |= ((v >> 5) & 0xffff) << (16 * i)
    return value


def thumb(off):
    x, y = struct.unpack_from('<HH', lk, off)
    require((x & 0xfbf0) == 0xf240, f'Expected Thumb MOVW at {off:#x}')
    return ((x & 15) << 12) | ((x & 0x400) << 1) | ((y >> 12) << 8) | (y & 255)


def field(name, parameter):
    node = re.search(rf'\b{name}: {name} \{{([^}}]*)\}}', dt)[1]
    require('wakeup-latency-us' not in node, name)
    require('local-timer-stop' in node, name)
    def prop(key):
        return int(re.search(rf'{key} = <(0x[\da-f]+)>', node)[1], 16)
    require(prop('arm,psci-suspend-param') == parameter, name)
    return prop('entry-latency-us') + prop('exit-latency-us')


latencies = [1,field('cpuoff_l',0x10001),field('clusteroff_l',0x1010001),
             field('mcusysoff',0x1010002),field('s2idle',0x1010100)]
require(latencies[1:3] == [field('cpuoff_b',0x10001),field('clusteroff_b',0x1010001)],'latency mismatch')
require(latencies == [1,150,350,1500,1900],'changes in board latency')
for cap in (2,150,350,1500):
    print(f'DT latency limit {cap} us, normal governor eligible states:',
          [index for index,v in enumerate(latencies[:4]) if v<=cap])

# CFI tables and first enable: register writes use the CPU path (x2=NULL).
require(ptr(0x1a01db8) == ptr(0x1a07398) == 0x11db998,'wrong SODI callback')
require(branch(0x11db998,False)==0x753988,'SODI CFI target')
require(word(0x1a01da8)==0x6877 and img[0x1a01dc8]==1, 'MMSYS data')
require(branch(0x7376bc)==0x736da8 and branch(0x7376c4)==0x70a7ec,'first enable sequence')
require(const(0x70a944)==0x48 and const(0x7376dc)==1, 'top enable and component enable')
require(word(0x70a94c)==word(0x73771c)==0xaa1f03e2,'CPU path x2=NULL')
require(img[0x177a67c:].startswith(b'mediatek,infracfg_ao_mem\x00'),'infra-compatible')
main = struct.unpack_from('<13I',img,0x1a030c0)
require(33 in main and 45 not in main,'unexpected display components')
for index, expected in ((33,'RDMA0'),(45,'WDMA0'),(72,'ID_MAX')):
    off = ptr(0x1a0e348+8*index)
    require(img[off:off+80].split(b'\0')[0]==('DDP_COMPONENT_'+expected).encode(),expected)
mask_f4 = const(0x7539d0)
value_f4 = const(0x7539cc)
mask_f8 = const(0x7539c8,0x7539d8)
value_f8 = const(0x7539d4)
mask2_f4 = const(0x7539ec)
mask2_f8 = const(0x7539e8,0x7539f8)
require((mask_f4,value_f4,mask_f8,value_f8) == (0x3300,0x1100,0x54a603,3),'top mask')
require((mask2_f4,mask2_f8)==(0x200,0x40001),'RDMA mask')
require(word(0x7539f4)==0x330e1d18,'bfi w24,w8,#18,#8')
print(f'MMSYS f4 mask={mask_f4|mask2_f4:#x} expected={value_f4 & ~mask2_f4:#x}')
print(f'MMSYS f8 mask={mask_f8|mask2_f8:#x} expected={(value_f8 & ~mask2_f8) | 1<<18:#x}')
for ins,off in ((0x753bb4,0x178),(0x753bd8,0x178),(0x753bfc,0x17c),(0x753c20,0x17c)):
    require(word(ins) >> 10 & 0xfff == off,'infra field')
print('infracfg_ao_mem 178 mask=0xc expected=0, 17c mask=0x3000 expected=0')

# Panel virtual height, first-enable IO_CMD and RDMA golden timing.
require(const(0x7371e8)==1 and img[0x1a06a6c]==0 and branch(0x72679c)==0x7268fc,'RDMA io_cmd')
require(branch(0x72697c)==0x723400,'RDMA golden calculation')
require(const(0x736f30)==0x32 and 0x761d1c+4*struct.unpack_from('<H',img,0x1a0c928+2*0x32)[0]==0x7621b0,'height dispatch')
height=const(0x4e084)
width=const(0x4e08c)
require(height==const(0x4743c)==2460 and width==const(0x47444)==1080,'panel size')
for ext in [0x1d169b0,0x1d17270,0x1d17a80,0x1d18620,0x1d18ee0,0x1d196f0]:
    require((word(ext+0x70), word(ext+0x74))==(1,120),'panel ext')
freq = word(0x1d18620+0x74)
m125 = const(0x7234ac,0x7234b4,0x7234bc,0x7234c4)
m1000 = const(0x7234d0,0x7234dc,0x7234e8,0x7234f4)
m2 = const(0x723500,0x723510)
rate = ((width*height*freq*3 >> 10) * m125) >> 64
require(rate==7472 and m2==2240999, 'rate or SODI reference')
mult = [const(o) for o in (0x7234cc,0x7234d4,0x723520,0x723524,0x723528,0x72352c,0x723530,0x723538,0x72353c)]
require(mult == [250,260,230,280,290,300,270,110,120],'rate coefficients')
def image_div(x):
    return ((x >> 3) * m1000) >> 68
def pair(a,b):
    return a | (b << 16)
def registers(rate, kernel):
    c = lambda n: image_div(rate*n+999) if kernel else rate*n//1000
    f = image_div(m2-12*(3744-rate)) if kernel else (2240000-12*(3744-rate))//1000
    result = {
        0x30:pair(c(250),c(260))|1<<31, 0x34:pair(c(230),c(250))|1<<31,
        0x3c:min(2240-c(250),256),0x40:(2240<<16)|(0 if kernel else 1<<31),
        0xa8:pair(c(280),min(2239,max(c(260),f))),0xac:pair(c(250),c(250)+1),
        0xb0:0,0xd0:pair(c(290),c(300)),0xd4:pair(c(270),c(290)),
        0xd8:pair(c(270),c(270)),0xdc:pair(c(290),c(290)),0xe8:pair(c(110),c(120))
    }
    return result
for o in (0xc058,0xc078,0xc09a,0xc0aa,0xc0c6,0xc0dc,0xc188,0xc0f6,0xc10c,0xc122,0xc138,0xc14e):
    require(thumb(o)-0x7000 in registers(3736,False),'LK destination')
for o in (0x72699c,0x7269c8,0x7269e8,0x726a0c,0x726a30,0x726a50,0x726a6c,0x726a8c,0x726aac,0x726acc,0x726aec,0x726b0c):
    require((word(o)>>10)&0xfff in registers(rate,True),'Image destination')
old = registers((width*height*60//1000)*3*125//16000,False)
new = registers(rate,True)
require((old[0x30],old[0x34],old[0x40])==(0x83cb03a6,0x83a6035b,0x88c00000),'old fields')
require((new[0x30],new[0x34],new[0x40])==(0x8797074c,0x874c06b7,0x08c00000),'new fields')
print('RDMA       LK/60    Image/120 (VDO, single pipe, 3 B/px)')
for off,val in old.items():
    print(f' +{off:03x}    {val:08x}  {new[off]:08x}')
print('Image +1a8 mask=0x20000000 value=0x20000000, +01c=%08x'%(height*9//10))
