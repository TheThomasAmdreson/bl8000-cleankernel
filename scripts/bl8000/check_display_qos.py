#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Read only the BL8000 Image and preloader. Independent static arithmetic checks."""
from hashlib import sha256
from pathlib import Path
import argparse
import struct

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("image", type=Path)
parser.add_argument("preloader", type=Path)
args = parser.parse_args()
img = args.image.read_bytes()
pre = args.preloader.read_bytes()


def require(ok, msg):
    if not ok:
        raise ValueError(msg)


require(sha256(img).hexdigest() == "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35",
        "unexpected vendor.Image")
require(sha256(pre).hexdigest() == "0d5337af32fc8a5e914e145f7e4f2761e72ac8fa03efbeb90dd36f22fe8f2505",
        "unexpected preloader.bin")


def word(o, payload=img):
    return struct.unpack_from("<I", payload, o)[0]


def mov(*words):
    value = 0
    dst = word(words[0]) & 31
    for i, o in enumerate(words):
        insn = word(o)
        require((insn & 0x7f80001f) == ((0x52800000 if not i else 0x72800000) | dst),
                f"expected MOVZ/MOVK at {o:#x}")
        require(((insn >> 21) & 3) == i, f"unexpected shift at {o:#x}")
        value |= ((insn >> 5) & 0xffff) << (16 * i)
    return value


# Every target is inside a range <128 MiB following the caller.
for caller, dest in [(0x70c144,0xa1df58), (0x70c154,0xa1b8d0), (0x721248,0x756454),
                     (0x721cb4,0x786030), (0x742998,0x730308), (0x7429e8,0x78610c),
                     (0x7860a0,0xa1bab4), (0x7863c4,0xa1bab4), (0x786404,0xa1c118),
                     (0xa1c9a8,0x9de888)]:
    insn = word(caller)
    rel = ((insn & 0x3ffffff) ^ 0x2000000) - 0x2000000
    require(insn >> 26 == 0x25 and caller + rel * 4 == dest, f"BL {caller:#x}")
require(word(0x1a0b930 + 12 * 32 + 4) == 9, "DSI type")
for cls, offset in [(1,0xa1fa04),(3,0xa200e8),(5,0xa1f9e8),(9,0x70e248)]:
    require(mov(offset) == cls, "class")
require(struct.unpack_from("<13I", img, 0x1aaf920)[3::8] == (1, 3), "DVFSRC requests")
require(mov(0xe29274) == 0x26c and mov(0xe27f7c) == 0x290, "DVFSRC registers")
require(not {word(0x1aaf968 + i*8) for i in range(84)} & {0x26c,0x290}, "overwritten")

m1000a = mov(0x75c85c, 0x75c864)
m1000b = mov(0x75c8c8, 0x75c8cc, 0x75c8d0, 0x75c8e0)
require(m1000b == mov(0x72124c,0x721254,0x72125c,0x721260), "OVL 1000")
m100 = mov(0x721278,0x72127c,0x721280,0x721284)
m133 = mov(0x786078)
m100c = mov(0x78607c,0x786088)
mclk = mov(0x75c64c,0x75c654)
base = mov(0xa1c450)
d0 = mov(0xa1c440)
d1 = mov(0xa1c460)
require((m133,base,d0,d1)==(133,1000,880,900), "QoS values")
require(word(0x3fc10,pre) == 0x1000c354 and word(0x3ff6c,pre) == 0x10000014,
        "clock register bases")
pcw = word(0x3fc0c,pre)
rate = (26_000_000 * (pcw & 0x3fffff)) >> (14 + ((pcw >> 24) & 7))
mux = word(0x3ff7c,pre) & 0xf
require((rate,mux)==(2184000000,8), "boot clock pair")
print(f"Preloader MAINPLL={rate}, DISP0_SEL={mux}, divider 4 implies {rate // 4} Hz")


def d1000(v):
    require(v < (1 << 64), "overflow 64-bit")
    y = (v >> 3) * m1000b >> 68
    require(y == v // 1000, "DIV 1000")
    return y


print("panel hz vtotal layers HRTbase HRT/8 HRT/other 0x290/8 0x290/other SRT 0x26c MMCLKmin")
for panel, entry in [('LS',0x1d18290),('DJ',0x1d19f00)]:
    for m in range(3):
        mode = entry + 0xf0 * m
        x, y, vt, hz = [word(mode + off) for off in (0x5c,0x70,0x7c,0xd4)]
        require((x,y,vt,hz) == (1080,2460,[2540,3389,5084][m],[120,90,60][m]), "panel timing")
        active = x*y*hz*4
        require(active < 2**31, "signed overflow")
        v = (active*m1000a >> 38) * vt // y
        hrt = d1000(v)
        require(hrt == active//1000 * vt // y // 1000, "HRT")
        f = d1000(x*y*4) * (vt*100 // y)
        scaled = (f >> 2) * m100 >> 66
        require(scaled == f//100, "OVL ratio")
        srt = d1000(scaled * hz) * m133 * m100c >> 37
        require(srt == (x*y*4//1000 * (vt*100 // y) // 100 * hz // 1000) * 133 // 100,
                "SRT")
        pix = (((x*y*hz * m1000a >> 38)*vt // y * 105) >> 5) * mclk >> 39
        require(pix == 345, "display clock")
        for layers in (1,2):
            h0, h1 = [hrt * layers * base // d for d in (d0,d1)]
            print(panel,hz,vt,layers,hrt,h0,h1,(h0+29)//30,(h1+29)//30,
                  srt*layers,srt*layers//100,pix)
