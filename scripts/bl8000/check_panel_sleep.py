#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Fixed BL8000 DCS sleep/wake, read-only provenance and host state-machine fixtures."""
import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
TREE = HERE.parents[1]
FB = TREE / "drivers/video/fbdev"
sys.path.insert(0, str(HERE))
import check_native_stock as stock

check = stock.check


def part(body, first, end):
    start = body.index(first)
    return body[start:body.index(end, start)]


def panel_dt():
    d = (TREE / "Documentation/bl8000/factory.dts").read_bytes()
    check(stock.digest(d) == "46e96ab304e16218600453869e56c1eb574ee18db048c58bd3c5012d0a604858",
          "panel DTS")
    d = d.decode()
    for panel, index, suffix in (("panel1@0", 0, ""), ("panel2@0", 1, ",dj")):
        b = stock.node(d, panel)
        check(stock.words(b, "reg") == [index] and
              stock.strings(b, "compatible") == ["truly,ili7807s,120hz,vdo"+suffix] and
              stock.words(b, "reset-gpios") == [0x44,40,0] and
              stock.words(b, "avdd-gpios") == [0x44,109,0] and
              stock.words(b, "bias-gpios") == [0x44,102,0,0x44,108,0], panel)
    check('gpio-tp-master = <0x44 0x19 0x00>;' in d and
          'touch,reset-gpio = <0x44 0x19 0x00>;' in d and
          'touch,avdd-gpio = <0x44 0x6e 0x00>;' in d and
          '"mediatek,I2C_LCD_BIAS"' not in d, "touch reset and absent bias owner")
    print("Panel DT: both main panels, shared Ilitek reset and absent I2C_LCD_BIAS checked")


def verify_image(data):
    def packet(call, expected, ls_or_dj):
        # Fixed call site sequence ADRP x1, ADD x1, MOV w2, SUB x0, BL.
        pos = call-16
        page = stock.word(data, pos)
        offset = stock.word(data, pos+4)
        length = stock.word(data, pos+8)
        check(page & 0x9f00001f == 0x90000001 and
              offset & 0xffc003ff == 0x91000021 and
              length == 0x52800002 | (len(expected) << 5),
              f"{ls_or_dj} arguments +{call:x}")
        pages = (((page >> 5) & 0x7ffff) << 2) | ((page >> 29) & 3)
        pages = (pages ^ 0x100000) - 0x100000
        address = (pos & ~0xfff) + (pages << 12) + ((offset >> 10) & 0xfff)
        check(data[address:address+len(expected)] == expected,
              f"{ls_or_dj} bytes +{address:x}")
        stock.call(data, call, 0x708c88 if len(expected)==4 else 0x708e7c)

    for calls, name in (((0x47560,0x475c0,0x4d7b0,0x4d848,0x4d8a8),"LS"),
                        ((0x4e1a8,0x4e208,0x57bc8,0x57c14,0x57c74),"DJ")):
        for site, payload in zip(calls,(b"\x28",b"\x10",b"\xff\x78\x07\x00",b"\x11",b"\x29")):
            packet(site,payload,name)
    packet(0x4d7fc,b"\x35\x00","LS")
    for pos, reg, delay in ((0x4758c,19,50),(0x475ec,19,150),(0x4d874,20,120),
                            (0x4e1d4,19,50),(0x4e234,19,150),(0x57c40,20,120)):
        check(stock.word(data,pos)==0x92800000 | ((delay-1)<<5) | reg,
              f"delay count +{pos:x}")
        check(stock.word(data,pos+4)==0x52800000 | (0x8958<<5) and
              stock.word(data,pos+8)==0x72a00000 | (0x41<<5), "1 ms spin")
        stock.call(data,pos+12,0x11a501c)
    for start in (0x4d8dc,0x57ca8):
        for i in range(20):
            stock.call(data,start+12*i,0x11a501c)
    for site,target in ((0x760f40,0x759df8),(0x7657d4,0x759df8),(0x765864,0x6528b8),
                        (0x7643ac,0x765498),(0x7654a8,0x7600b0),(0x764c7c,0x75fda4),
                        (0x477ac,0xb79eb8),(0x4e3f4,0xb79eb8)):
        stock.call(data,site,target)
    for site in (0x7657f0,0x765808,0x765820,0x76587c,0x765898):
        stock.call(data,site,0x651d58)
    check(data.startswith(b"mediatek,I2C_LCD_BIAS\0",0x1a102f0),
          "separate stock bias driver")
    words = {
        0x708ca4: 0xf1000c5f, 0x708ca8: 0x5280052a, 0x708cb8: 0x1a8a3129,
        0x708ec4: 0x528002a8, 0x708ed4: 0x528000a8, 0x759e28: 0xf100091f,
        0x759e34: 0x531f792a, 0x759f54: 0x1104d12a, 0x759f84: 0xb4fff733,
        0x759e74: 0xb9000103, 0x759fb4: 0xb3781d6a, 0x759fb8: 0xb3681d2a,
        0x759fc4: 0xb3781d2a, 0x759fd4: 0x2a084148, 0x759fd8: 0x52800429,
        0x75a008: 0x9104c108, 0x75a00c: 0xb9000103, 0x760f14: 0x91005108,
        0x760f2c: 0x7200051f, 0x760f30: 0x540008a0, 0x760f3c: 0xaa1f03e2,
        0x760f74: 0x121a7908, 0x760f84: 0xb9000128, 0x760fa4: 0x120f7908,
        0x760fac: 0xb9000128, 0x760fd0: 0x32100108, 0x760fd4: 0xb9000128,
        0x760ff4: 0x36281268, 0x7657e4: 0x52800404, 0x7657e8: 0x91003102,
        0x765800: 0x52a00024, 0x765818: 0x52a00023, 0x76581c: 0x52a00024,
        0x765838: 0x52800401, 0x765844: 0x11003143, 0x765848: 0x52800404,
        0x765874: 0x52a00024, 0x765888: 0xf9402e61, 0x76588c: 0x52800404,
        0x7654dc: 0x321f0108, 0x764b9c: 0xd63f02a0,
    }
    for pos,expected in words.items():
        check(stock.word(data,pos)==expected, f"MT6877 command path +{pos:x}")
    print("Image: both command streams, delays, VM encoding, host, GCE and power order matched")


def verify_lk(data):
    core = data[512:512+1416376]
    check(stock.digest(core)==stock.CORE, "LK Thumb identity")
    check(stock.digest(core[0x12034:0x12058])==
          "fa14f946077610661e1019550f36d2544ff7de032e92f13e077191f84f2fe78a",
          "LK +130 VM_CMD_EN and TS_VFP_EN restoration")
    check(stock.digest(core[0x12808:0x12980])==
          "0c6bff9400bf568e2bf7f7368bd52f0025c11d83b639f94fb6346843f0d90568",
          "LK video handoff")
    print("LK: video and VM_CMD_EN/TS_VFP_EN blocks matched")


def model():
    src = (FB / "bl8000-dsi.c").read_text()
    dcs = (FB / "bl8000-panel-sleep.inc").read_text()
    drm = TREE / "drivers/gpu/drm"
    scan = (drm / "bl8000-scan.c").read_text()
    light = (TREE / "drivers/video/backlight/bl8000.c").read_text()
    pm = (FB / "bl8000-lk.c").read_text()
    check('#include "bl8000-panel-sleep.inc"' in src and
          'bl8000_native_panel_dark()' in part((drm/"bl8000-kms.c").read_text(),
                                               "static int bl_open(", "static int bl_release(")
          and 'bl8000_native_panel_dark()' in part(pm, "static int bl8000_present(",
                                                  "int bl8000_display_present("),
          "KMS and preview sleep exclusion")
    check(not re.search(r'\b(?:regmap_write|regmap_update_bits|gpio_set_value|'
                        r'gpiod_set_value|bl8000_panel_prepare|bl8000_panel_unprepare|'
                        r'clk_disable|clk_set_rate|i2c_transfer|pm_runtime_put)\s*\(',dcs),
          "panel owner does not perform cold bring-up")
    stores = re.findall(r'\bwritel\(([^;]+)\);', dcs)
    check(stores and all(re.search('r \\+ (DSI_INTSTA|DSI_START|DSI_VM_CMD_CON|BL_VM_DATA0)$',
                                   cmd) or re.search(r'l->rdma \+ RDMA_INTSTA$', cmd)
                       for cmd in stores),
          "only fixed VM and RDMA status registers are writable")
    rdma_stores = [cmd for cmd in stores if re.search(r'l->rdma \+ RDMA_INTSTA$', cmd)]
    check(len(rdma_stores) == 1 and
          re.fullmatch(r'~\(u32\)BIT\(4\),\s*l->rdma \+ RDMA_INTSTA', rdma_stores[0]),
          "only the latched RDMA underflow bit is acknowledged")
    def clean(p):
        return "\n".join(line for line in (FB/p).read_text().splitlines()
                         if not line.startswith("#include "))
    blocks = {
        "PANEL": clean('bl8000-panel.h') + "\n" + clean('bl8000-panel.c'),
        "LINK": part(src, "#define DSI_START", "/*\n * Image +75ec9c") +
                part(src, "struct bl8000_scan {", "static int check_stream("),
        "RATE": part(src, "struct bl8000_refresh {","static int rate_guard(") +
                part(src, "static int observe_rate(", "static int rate_measure("),
        "KMS": part(scan,"static bool native_panel_dark;", "static ssize_t native_show("),
        "DCS": dcs,
        "SCREEN": part(src,"int bl8000_dsi_screen(", "static ssize_t panel_show("),
        "PWM": part(light,"static int bl8000_fade(", "static int bl8000_check_fb("),
        "SLEEP_STATUS": part(pm,"struct bl8000_sleep {","static DEFINE_MUTEX(sleep_lock)") +
                        part(pm,"static struct bl8000_sleep display_sleep", "/* Safe to consult"),
        "SLEEP": part(pm,"static int bl8000_sleep_restore(", "static ssize_t sleep_show(")
    }
    text = (HERE / "panel-sleep-model.c.in").read_text()
    for key, detail in blocks.items():
        marker = "/* "+key+" */"
        check(text.count(marker)==1, marker)
        text = text.replace(marker,detail)
    with tempfile.TemporaryDirectory(prefix="bl-panel-") as temp:
        prog = Path(temp) / "test"
        cmd = shlex.split(os.environ.get("HOSTCC","cc"))
        subprocess.run(cmd + ["-std=gnu11","-O2","-Wall","-Wextra","-Wformat=2","-Werror",
                              "-Wno-unused-parameter","-UNDEBUG","-x","c","-","-o",str(prog)],
                       text=True,input=text,check=True)
        subprocess.run([prog], cwd=temp, check=True,timeout=25)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path)
    parser.add_argument('--lk', type=Path)
    args = parser.parse_args()
    panel_dt()
    if args.image:
        verify_image(stock.stock(args.image, 32860160, stock.IMAGE))
    if args.lk:
        verify_lk(stock.stock(args.lk, 2097152, stock.LK))
    model()
