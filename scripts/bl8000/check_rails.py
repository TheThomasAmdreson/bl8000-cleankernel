#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check BL8000 PMIC policy, OF dependencies and I2C metadata without hardware."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import tempfile

BASE = Path(__file__).resolve().parents[2]
SHA = "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35"


def require(ok, msg):
    if not ok:
        raise ValueError(msg)


def function(source, prefix):
    pos = source.index(prefix)
    end = source.index("\n}\n", pos) + 3
    require(";" not in source[pos:source.index("\n{", pos)], "unexpected prototype: " + prefix)
    return source[pos:end]


def check_host(tree):
    def src(path):
        local = BASE / path
        return (local if local.exists() else tree / path).read_text()

    r = src("drivers/regulator/core.c")
    common = src("drivers/regulator/mt6877-regulator.h")
    prop = src("drivers/of/property.c")
    bus = src("drivers/i2c/i2c-core-of.c")
    require("unsigned int disable_requires_use_count:1;" in
            src("include/linux/regulator/driver.h"), "missing regulator capability")
    for name in ("mt6315", "mt6359p"):
        provider = src("drivers/regulator/" + name + "-regulator.c")
        require(provider.count(".disable_requires_use_count = 1,") == 1 and
                ".disable = mt6877_reg_disable," in provider and
                ".get_status = mt6877_reg_status" in provider, name + " ops")
    require("parse_interconnects," in prop and
            'DEFINE_SIMPLE_PROP(io_channels, "io-channel", "#io-channel-cells")' in prop,
            "unexpected supplier table")
    pmu = src("drivers/power/supply/mt6360_pmu.c")
    require('of_get_child_by_name(bus, "mt6360_pmu_dts")' in pmu, "PMU node lookup")
    thermal = src("drivers/thermal/mt6877-pmic-thermal.c")
    require('devm_iio_channel_get(dev, "pmic_chip_temp")' in thermal,
            "missing thermal channel")
    require("attr == &dev_attr_num_users.attr" in r and
            "return ops->get_status ? mode : 0;" in r, "sysfs status visibility")
    regulators = [function(common, "static inline int mt6877_reg_" + name + "(")
                  for name in ("disable", "status")]
    regulators += [function(r, prefix) for prefix in (
        "static ssize_t regulator_status_show(", "static ssize_t num_users_show(",
        "static int _regulator_do_disable(struct regulator_dev *rdev)\n{",
        "static int _regulator_disable(struct regulator_dev *rdev)\n{",
        "static int regulator_late_cleanup(")]
    supplier = [function(prop, "static struct device_node *" + name + "(")
                for name in ("parse_prop_cells", "mt6877_pmic_supplier", "parse_interconnects")]
    enumeration = [function(bus, prefix) for prefix in (
        "int of_i2c_get_board_info(", "static struct i2c_client *of_i2c_register_device(",
        "static bool of_i2c_mt6360_metadata(", "void of_i2c_register_devices(",
        "static int of_i2c_notify(")]
    model = Path(__file__).with_name("rails-model.c.in").read_text()
    for key, items in [("REGULATOR", regulators), ("SUPPLIER", supplier), ("I2C", enumeration)]:
        model = model.replace("/* " + key + " */", "\n".join(items))
    with tempfile.TemporaryDirectory() as folder:
        host = Path(folder) / "rails"
        subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                       ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                        "-O2", "-x", "c", "-", "-o", str(host)], text=True, input=model, check=True)
        subprocess.run([host], check=True)
    return src("drivers/regulator/mt6315-regulator.c"), src("drivers/regulator/mt6359p-regulator.c")


def check_dt(tree):
    def section(text, name):
        a = re.search(r"^(\t+)(?:[\w-]+: )?" + re.escape(name) + r" \{$", text, re.M)
        require(a, "missing node " + name)
        return text[a.end():text.index("\n" + a[1] + "};", a.end())]

    def cells(node, name):
        values = re.search(r"^\s*" + re.escape(name) + r"\s*=\s*<([^>]+)>", node, re.M)
        require(values, "missing " + name)
        return [int(x, 0) for x in values[1].split()]

    dt = tree / "arch/arm64/boot/dts/mediatek/bl8000"
    overlay = (dt / "mt6877-bl8000-board.dtso").read_text()
    for path in (tree / "Documentation/bl8000/factory.dts", dt / "mt6877-bl8000-lk.dts"):
        text = path.read_text()
        pmic = section(text, "mt6359-pmic")
        adc = section(pmic, "mt635x-auxadc")
        temp = section(pmic, "mtk_ts_pmic")
        phandle, = cells(adc, "phandle")
        require(cells(adc, "#io-channel-cells") == [1] and "#interconnect-cells" not in adc and
                cells(temp, "#interconnect-cells") == [1] and
                cells(temp, "interconnects") == [phandle, 1] and
                cells(temp, "io-channels") == [phandle, 5, phandle, 6, phandle, 7] and
                'io-channel-names = "pmic_chip_temp"' in temp, "thermal node " + path.name)
        bus = section(text, "i2c5@11d00000")
        require(cells(bus, "id") == [5] and cells(bus, "reg")[:2] == [0, 0x11d00000], path.name)
        for role, addr, suffix in (("pmu", 0x34, ""), ("pmic", 0x1a, "_pmic"), ("ldo", 0x64, "_ldo")):
            node = section(bus, "mt6360_" + role + "_dts")
            top = node.split("{", 1)[0]
            require(not re.search(r"^\s*(?:compatible|reg)\s*=", top, re.M), "metadata " + role)
            if role == "pmu":
                require("interrupt-controller;" in top and cells(top, "#interrupt-cells") == [2], role)
            else:
                require("interrupt-parent =" in top and "interrupts =" in top, role)
            client = section(bus if path.name == "factory.dts" else overlay,
                             "subpmic" + suffix + "@" + format(addr, "x"))
            require(cells(client, "reg") == [addr] and
                    'compatible = "mediatek,subpmic' + suffix + '";' in client and
                    'status = "okay"' in client, "addressed owner " + role)
    print("PASS: stock and LK/overlay descriptions of PMIC thermal and the three MT6360 nodes")


def check_image(path, drivers):
    require(path.is_file() and path.stat().st_size <= 64 << 20, "argument must be a stock Image")
    im = path.read_bytes()
    require(hashlib.sha256(im).hexdigest() == SHA, "wrong BL8000 factory Image")

    def u32(pos):
        return struct.unpack_from("<I", im, pos)[0]

    def name_at(pos):
        target = struct.unpack_from("<Q", im, pos)[0] - 0xffffff8008080000
        require(0 < target < len(im) - 64, "unexpected name pointer")
        return im[target:target + 64].split(b"\0")[0].decode()

    for p, target in ((0x1bdba30, 0x1ce814), (0x677158, 0x8084e0), (0x677260, 0x675808),
                      (0x42c58, 0x677608), (0x43934, 0x677608), (0x42f28, 0x82a698),
                      (0x439a8, 0x82a698), (0xdf5340, 0xdf0fac), (0xdf5558, 0xdf0fac),
                      (0xa539a4, 0xe2fa30), (0xccf068, 0xdeff40), (0xccf118, 0xccee88),
                      (0xcceed4, 0xdf088c), (0x8690bc, 0xdf046c), (0x5d294, 0xdf046c),
                      (0x5f160, 0xdf046c)):
        require(u32(p) == 0x94000000 | (((target - p) // 4) & 0x3ffffff), f"BL at {p:#x}")
    for p, insn in ((0x1bdba2c, 0x52800003 | (7500 << 5)), (0x6771d4, 0xb9400e68),
                    (0x42c50, 0xb9400c08), (0x4392c, 0xb9400c08),
                    (0x42c80, 0x12800000), (0x4395c, 0x12800000)):
        require(u32(p) == insn, f"operand at {p:#x}")
    for p, target, op in ((0x6771d8, 0x6772e4, 0x35), (0x42c54, 0x42c64, 0x34),
                          (0x43930, 0x43940, 0x34)):
        require(u32(p) == op << 24 | ((target - p) // 4 << 5) | 8, f"branch at {p:#x}")
    for p, label in ((0x189656d, "%s:%s should not be disable.(use_count=0)\n"),
                     (0x174da8d, "interconnects"), (0x1820122, "#interconnect-cells"),
                     (0x18e0909, "io-channel"), (0x1828dbb, "AUXADC_CHIP_TEMP"),
                     (0x184fc95, "mt6360_pmu_dts"), (0x179cf48, "mt6360_pmic_dts"),
                     (0x191c14c, "mt6360_ldo_dts")):
        require(im.startswith(label.encode() + b"\0", p), f"string at {p:#x}")
    mt6315, mt6359 = drivers
    for offset, step, count, name_off, status_off in ((0x1d0ecb8, 0x1c0, 3, 0, 0x1a4),
                                                     (0x1d0f578, 0x1c0, 3, 0, 0x1a4),
                                                     (0x1d0fce8, 0x258, 41, 0x90, 0x234)):
        for i in range(count):
            pos = offset + i * step
            name = name_at(pos + name_off)
            status, mask = struct.unpack_from("<II", im, pos + status_off)
            require(mask == 1, f"unsupported status mask {name}")
            if count == 3:
                buck = re.fullmatch(r"([36])_VBUCK([134])", name)
                require(buck and f"MT6315_BUCK({buck[1]}, {buck[2]}, {i}," in mt6315, name)
                line = next(l for l in mt6315.splitlines() if f"MT6315_BUCK({buck[1]}, {buck[2]}," in l)
                require(hex(status - 4) in line and ".status = (_da) + 4" in mt6315, name)
            else:
                line = re.search(r"MT6359P_(?:RANGE|FIXED|TABLE)\(" + str(i) + r", [^\n]+", mt6359)
                require(line and '"' + name + '"' in line[0] and hex(status) in line[0], name)
    print("PASS: 16 factory call sites, guarded cleanup, IIO lookup, MT6360 metadata and all 47 status masks")


def check_log(folder):
    log = (folder / "current-dmesg-tail-300.txt").read_text()
    regs = (folder / "current-regulators.log").read_text()
    hits = re.findall(r"\[\s*(\d+\.\d+)\] ([a-z0-9_]+): couldn't disable: -1", log)
    require(len(hits) == len(set(name for _, name in hits)) == 28, "not the original 0.5 log")
    require(all(31 <= float(t) < 32 and re.search(r"^" + n + r"\s+enabled\s+\d+", regs, re.M)
                for t, n in hits), "late cleanup state")
    require(len(re.findall(r"^[a-z0-9_]+ +(?:enabled|disabled) +\d+\s*$", regs, re.M)) == 47,
            "regulator inventory")
    require(log.count("could not get #interconnect-cells") == 2, "thermal link")
    for role in ("pmu", "pmic", "ldo"):
        path = "/i2c5@11d00000/mt6360_" + role + "_dts"
        require(log.count("modalias failure on " + path) == 1 and
                log.count("Failed to create I2C device for " + path) == 1, path)
    print("PASS: original 0.5 capture, 28 guarded rails still enabled, two OF errors, three I2C pairs")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=BASE, help="tree for unmodified headers and DTS")
    parser.add_argument("--image", type=Path, help="optional pinned vendor.Image")
    parser.add_argument("--logs", type=Path, help="optional original 0.5 capture directory")
    args = parser.parse_args()
    check_dt(args.tree)
    drivers = check_host(args.tree)
    if args.image:
        check_image(args.image, drivers)
    if args.logs:
        check_log(args.logs)
