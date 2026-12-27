#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Recheck MT6360 source and factory vectors. No bus access."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PMU = ROOT / "drivers/power/supply/mt6360_pmu.c"


def require(ok, label):
    if not ok:
        raise ValueError(label)


def verify_image(path):
    data = path.read_bytes()
    require(hashlib.sha256(data).hexdigest() ==
            "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35",
            "expected the unpacked stock BL8000 kernel Image")

    def word(pc):
        return struct.unpack_from("<I", data, pc)[0]

    def address_string(at):
        pos = struct.unpack_from("<Q", data, at)[0] - 0xffffff8008080000
        require(0 <= pos < len(data) - 32, "invalid string address")
        return data[pos:pos+32].split(b'\0', 1)[0].decode("ascii")

    for i, chan, name, target in [(0, 1, "VBUSDIV5", 0x5bd9c), (3, 5, "IBUS", 0x5bda4),
                                  (5, 8, "TEMP_JC", 0x5bde4)]:
        record = 0x1965308 + chan * 152
        require(word(record + 4) == chan and address_string(record + 136) == name, name)
        require(address_string(0x1a34410 + 8*i) == name, name + " charger map")
        require(0x5bd94 + 4 * data[0x16c9c67 + chan] == target, name + " jump")
    require(address_string(0x1d1ba80 + 2 * 24) == "adc_donei", "completion IRQ")
    require(struct.unpack_from("<III", data, 0x1965270) == (1, 10, 0),
            "adc_wait_t, adc_idle_t and zcv_en defaults")
    for pc, target in [(0x5b0a8, 0x868f9c), (0x5b9e0, 0x868e08), (0x5ba30, 0x868f9c),
                       (0x5ba38, 0x251468), (0x5bb38, 0x11be398), (0x5bb58, 0x868ef0),
                       (0x5bb78, 0x251468), (0x5bc90, 0x868f9c), (0x5bca4, 0x868e08),
                       (0x5bdac, 0x868c58), (0x869cf8, 0x868ef0), (0x869e40, 0x868f9c),
                       (0x8695bc, 0x8696f4), (0x86962c, 0x869728),
                       (0x869718, 0x22e9ac), (0x86974c, 0x22e9ac),
                       (0x869828, 0x81d688), (0x8713bc, 0x868c58),
                       (0x871834, 0x868c58), (0x871c58, 0x868c58),
                       (0x870774, 0xe307f4), (0x870554, 0xe307f4), (0x8705fc, 0xe307f4)]:
        w = word(pc)
        disp = ((w & 0x3ffffff) ^ 0x2000000) - 0x2000000
        require(w >> 26 == 0x25 and pc + 4 * disp == target, f"BL at {pc:#x}")
    for pc, reg, value in [(0x8713b8, 1, 0xe0), (0x871830, 1, 0x11), (0x871c54, 1, 0xe7),
                           (0x5b054, 8, 0x80), (0x5b09c, 1, 0x56), (0x5b0a0, 2, 3),
                           (0x5b9d4, 1, 0x5a), (0x5b9d8, 2, 0xf0), (0x5b9e8, 8, 0x80),
                           (0x5ba1c, 1, 0x56), (0x5ba2c, 2, 2), (0x5bb50, 1, 0x5a),
                           (0x5bb54, 2, 3), (0x5bc78, 8, 0x80), (0x5bc88, 1, 0x56),
                           (0x5bc8c, 2, 2), (0x5bc98, 1, 0x5a), (0x5bca0, 3, 0xf0),
                           (0x5bd9c, 9, 6250), (0x5bda8, 1, 0x13), (0x5bdc8, 9, 1900),
                           (0x5bdd0, 9, 2500), (0x5bde4, 9, 105)]:
        require(word(pc) == 0x52800000 | value << 5 | reg, f"MOV at {pc:#x}")
    for lo, hi, value in [(0x5ba44, 0x5ba58, 50000000), (0x5ba60, 0x5ba6c, 75000000),
                          (0x5ba64, 0x5ba70, 25000000), (0x5bdec, 0x5bdf0, 0x51eb851f)]:
        require(((word(lo) >> 5) & 65535) | ((word(hi) >> 5 & 65535) << 16) == value,
                f"MOVZ + MOVK at {lo:#x}")
    for pc, value in [(0x5b9dc, 0x531c6d03), (0x5bd5c, 0x5ac00908),
                      (0x5bdc0, 0x71005d3f), (0x5bde8, 0x1283e7ea),
                      (0x5bdf4, 0x1b092908), (0x5be00, 0x9365fd08), (0x5be04, 0x0b090108)]:
        require(word(pc) == value, f"selector, byte order or temperature math at {pc:#x}")
    print("MT6360 factory Image: ADC controls, channel table, completion, delays, units and IRQ verified.")


def verify_dts(path):
    text = path.read_text()
    bus = text[text.index("i2c5@11d00000 {"):text.index("i2c6@11f00000 {")]
    source = bus[bus.index("mt6360_pmu_dts {"):]
    adc = source[source.index("adc {"):source.index("chg {")]
    charger = source[source.index("chg {"):]
    integers = lambda content, field: [int(x, 0) for x in
        re.search(r'\b' + field + r'\s*=\s*<([^>]+)>;', content)[1].split()]
    require(integers(adc, "interrupts") == [41, 0, 43, 0, 44, 0], "ADC interrupts")
    require('"adc_donei"' in adc and '"mediatek,mt6360_pmu_adc"' in adc, "ADC identity")
    require(re.findall(r'"([^"]+)"', re.search(
        r'\bio-channel-names\s*=\s*([^;]+);', charger)[1]) ==
        ["USBID", "VBUSDIV5", "VSYS", "VBAT", "IBUS", "IBAT", "TEMP_JC", "TS"], "channel names")
    cells = integers(charger, "io-channels")
    require(cells[1::2] == [0, 1, 3, 4, 5, 6, 8, 10] and
            cells[::2] == integers(adc, "phandle") * 8, "ADC phandles")
    require(integers(charger, "interrupts")[-4:] == [48, 0, 60, 0], "cable epochs")
    names = re.findall(r'"([^"]+)"', re.search(
        r'\binterrupt-names\s*=\s*([^;]+);', charger)[1])
    irq_map = dict(zip(names, integers(charger, "interrupts")[::2]))
    for name, irq in (("chg_treg_evt", 4), ("wdtmri", 35),
                      ("attachi", 48), ("chrdet_ext_evt", 60)):
        require(irq_map.get(name) == irq, name)
    print(f"MT6360 DT: I2C5, ADC_DONE 44, cable sources 48/60 and eight channels verified ({path.name}).")


def section(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a)]


def model():
    src = PMU.read_text()
    require(src.index("device_remove_file(&pmu->chg->dev, &dev_attr_usb_meter)") <
            src.index("of_platform_device_destroy(&pmu->chg->dev"), "remove ordering")
    require(src.count("mt6360_meter_sample(") == 2, "unexpected automatic measurement path")
    code = section(src, "#define MT6360_PMU_DEV_INFO", "/* Process context")
    code += section(src, "int mt6360_pmu_reg_update_bits(", "/* Gate the interrupt indicator")
    code += section(src, "static int mt6360_pmu_irq_domain_map(",
                    "static const struct irq_domain_ops mt6360_pmu_irq_domain_ops")
    code += section(src, "static int mt6360_pmu_dispatch(", "static void mt6360_pmu_remove_domain(")
    code += section(src, "ssize_t mt6360_pmu_sleep_state(", "static SIMPLE_DEV_PM_OPS(")
    fixture = (HERE / "usb-meter-model.c.in").read_text()
    source = fixture.replace("/* PRODUCTION */", code)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "usb-meter-model"
        cc = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cc + ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                       "-Wformat=2", "-Wno-unused-parameter", "-x", "c", "-", "-o", str(exe)],
                       input=source, text=True, check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, nargs="?")
    parser.add_argument("--dts", type=Path, action="append", default=[])
    args = parser.parse_args()
    if args.image:
        verify_image(args.image)
    for dts in args.dts:
        verify_dts(dts)
    model()
