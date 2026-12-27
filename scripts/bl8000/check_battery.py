#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-only MT6359P model. Optionally cross-check the original BL8000 Image."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / "drivers/power/supply/mt6359p-battery.c"
PROVIDER = ROOT / "drivers/iio/adc/mt6359p-auxadc.c"
TEST = Path(__file__).with_name("battery-model.c.in")
FINGERPRINT = "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def verify(image):
    data = image.read_bytes()
    require(hashlib.sha256(data).hexdigest() == FINGERPRINT, "unexpected BL8000 Image")

    def word(offset):
        return struct.unpack_from("<I", data, offset)[0]

    def immediate(*offsets):
        value = 0
        reg = word(offsets[0]) & 31
        for i, offset in enumerate(offsets):
            insn = word(offset)
            op = 0x52800000 if not i else 0x72800000
            require(insn & 0x7f80001f == op | reg, f"MOVZ/K at {offset:#x}")
            require((insn >> 21) & 3 == i, f"shift at {offset:#x}")
            value |= (insn >> 5 & 0xffff) << (16 * i)
        return value

    for idx, addr, mask, shift in [(0x675, 0xd0a, 1, 0),
                                   (0x678, 0xd0a, 1, 3),
                                   (0x6ce, 0xd8a, 0xffff, 0)]:
        row = struct.unpack_from("<IHHB", data, 0x1a1d318 + idx * 12)
        require(row == (idx, addr, mask, shift), f"flag {idx:#x}")
    for pc, expected in [(0x851d0c, 0x675), (0x851d20, 1001),
                         (0x851d28, 0xd0a), (0x851d5c, 0x6ce),
                         (0x851d78, 0x678), (0x851d84, 0x675),
                         (0x851d90, 1001), (0x851dc8, 0x678),
                         (0x851e80, 50), (0xd37b24, 100)]:
        require(immediate(pc) == expected, f"operand at {pc:#x}")
    for low, high, expected in [(0x851dd8, 0x851de0, 610352),
                                (0x851ddc, 0x851de4, 100000),
                                (0x851e98, 0x851e9c, 0x10624dd3),
                                (0xd3898c, 0xd38990, 0x68db8bad)]:
        require(immediate(low, high) == expected, f"constant at {low:#x}")
    require(immediate(0xd4ab8c) == 10, "RBAT type")
    require(word(0xd4ab98) & 0xffe0001f == 0xf2c00009 and
            word(0xd4ab98) >> 5 & 0xffff == 24000, "pull-up resistance")
    for idx, name in [(0, "AUXADC_BATADC"), (2, "AUXADC_BAT_TEMP"),
                      (12, "AUXADC_VBIF")]:
        ptr = struct.unpack_from("<Q", data, 0x1dac120 + 16 * idx)[0]
        off = ptr - 0xffffff8008080000
        require(data.startswith(name.encode() + b"\0", off), f"ADC slot {idx}")

    source = DRIVER.read_text()
    table = source.split("} table[] = {", 1)[1].split("};", 1)[0]
    entries = [(int(t), int(r)) for t, r in re.findall(
        r"\{\s*(-?\d+),\s*(\d+)\s*\}", table)]
    require(len(entries) == 21, "NTC table size")
    for i, pair in enumerate(entries):
        require(struct.unpack_from("<ii", data, 0x1e77394 + 8*i) == pair,
                f"NTC point {i}")
    for pc, target in [(0x851d1c, 0x84ab30), (0x851d60, 0x84ac64),
                       (0x851d80, 0x84ab30), (0x851d8c, 0x84ab30),
                       (0x851dd0, 0x84ab30), (0xd3890c, 0x8596a0),
                       (0xd3895c, 0xd40b7c), (0xd389b4, 0xd38750),
                       (0xd387cc, 0xd3839c), (0xd37afc, 0xd490d0)]:
        insn = word(pc)
        off = ((insn & 0x3ffffff) ^ 0x2000000) - 0x2000000
        require(insn >> 26 == 0x25 and pc + 4*off == target, f"BL {pc:#x}")
    print("PASS: Image hash, PMIC flags, FG arithmetic, calls, ADC labels and NTC table",
          flush=True)


def verify_dts(path):
    dts = path.read_text()

    def node(text, name):
        pattern = (r"^([ \t]*)(?:\w+:\s*)?" + re.escape(name) +
                   r"\s*\{(.*?)^\1\};")
        matches = re.findall(pattern, text, re.S | re.M)
        require(len(matches) == 1, f"node {name} in {path}")
        return matches[0][1]

    def cells(text, name, default=None):
        matches = re.findall(r"^\s*" + re.escape(name) + r"\s*=\s*<([^>]+)>;",
                             text, re.M)
        if not matches and default is not None:
            return default
        require(len(matches) == 1, f"property {name} in {path}")
        return [int(value, 0) for value in matches[0].split()]

    require('compatible = "mediatek,MT6877";' in dts, "machine")
    require('"mediatek,mt6359_gauge"' in node(dts, "mt6359_gauge"), "gauge")
    battery = node(dts, "battery")
    require('"mediatek,bat_gm30"' in battery, "profile")
    for prop, val in [("R_FG_VALUE", 5), ("CAR_TUNE_VALUE", 98),
                      ("COM_FG_METER_RESISTANCE", 75), ("COM_R_FG_VALUE", 0)]:
        require(cells(battery, prop) == [val], prop)
    for prop in ("RBAT_TYPE", "RBAT_PULL_UP_R", "NO_BAT_TEMP_COMPENSATE",
                 "rbat_temperature_table_num", "rbat_battery_temperature"):
        require(prop not in battery, f"unexpected override {prop}")
    adc = node(dts, "mt635x-auxadc")
    require('"mediatek,mt6359-auxadc"' in adc, "ADC provider")
    for name, idx, num, avg in [("batadc", 0, 7, 128),
                                ("bat_temp", 3, 5, 8), ("vbif", 14, 5, 8)]:
        channel = node(adc, name)
        require(cells(channel, "channel") == [idx], name)
        require(cells(channel, "resistance-ratio") == [num, 2], name)
        require(cells(channel, "avg-num", [8]) == [avg], name)
    print(f"PASS: board profile and channels in {path.name}", flush=True)


def check_model():
    # Keep the real sampler, conversion routines and regulator-free registration.
    # Skip only the other IIO endpoints. Mock kernel includes stay in a temp dir.
    adc, marker, _ = PROVIDER.read_text().partition("/*\n * auxadc_bat_temp_cali")
    require(bool(marker) and "mt6359p_adc_add_battery" in adc, "ADC source boundary")
    defs = ROOT / "include/linux/mfd/mt6359p-lbat.h"
    headers = set(re.findall(r"^#include <(linux/[\w./-]+)>$",
                             DRIVER.read_text() + adc + defs.read_text(), re.M))
    with tempfile.TemporaryDirectory(prefix="bl8000-battery-") as folder:
        temp = Path(folder)
        for name in headers:
            require(".." not in Path(name).parts, "unexpected include path")
            path = temp / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(defs.read_text() if name == "linux/mfd/mt6359p-lbat.h" else "")
        (temp / "auxadc.inc").write_text(adc)
        exe = temp / "model"
        cc = shlex.split(os.environ.get("HOSTCC", "cc"))
        flags = shlex.split(os.environ.get("HOSTCFLAGS", "-O2"))
        subprocess.run(cc + flags + ["-std=gnu89", "-Wall", "-Wextra", "-Werror",
                       "-I", str(temp), "-I", str(ROOT), "-x", "c",
                       str(TEST), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", nargs="?", type=Path)
    parser.add_argument("--dts", type=Path, action="append", default=[])
    args = parser.parse_args()
    if args.image:
        verify(args.image)
    for board in args.dts:
        verify_dts(board)
    check_model()
