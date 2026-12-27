#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline checks for the BL8000 GM30 D0 sources. Never load or run an ELF."""
import argparse
import hashlib
from pathlib import Path
import re
import struct

LIB = "1af806857dd178ffcc5cbef9f079d06cf07e69e3b52d8427dd396d17dcd1c1b2"
IMAGE = "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35"
LK = "be91c7c1827e84b7937f0c1d6e92786cb7a068bc72d13e605e532d801f486564"

# (user-space getter, BMD ID, Image case). Addresses are Image offsets.
COMMANDS = [
    ("daemon_get_rac", 11, 0xd54af4),
    ("get_ptim_vbat", 12, 0xd54b44),
    ("get_ptim_i", 13, 0xd54be0),
    ("get_hw_ocv", 15, 0xd54c58),
    ("get_is_bat_plugout", 23, 0xd54eb4),
    ("get_shutdown_duration_time", 27, 0xd54f84),
    ("get_bat_plug_out_time", 28, 0xd54fbc),
    ("get_is_fg_initialized", 29, 0xd55004),
    ("get_is_hwocv_unreliable", 32, 0xd550b0),
    ("get_rtc_ui_soc", 71, 0xd5595c),
    ("get_con0_soc", 73, 0xd559ec),
    ("get_nvram_fail_status", 75, 0xd55a6c),
    ("get_rtc_two_sec_reboot", 79, 0xd55b68),
    ("get_rtc_invalid", 80, 0xd55ba0),
]


def require(test, label):
    if not test:
        raise ValueError(label)


def original(path, signature):
    data = path.read_bytes()
    require(hashlib.sha256(data).hexdigest() == signature,
            f"unexpected input {path.name}")
    return data


def u16(data, offset):
    return struct.unpack_from("<H", data, offset)[0]


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def signed(value, width):
    sign = 1 << (width - 1)
    return (value ^ sign) - sign


def branch(data, pc, form, bias=0):
    """Thumb-2 direct BL, BLX and unconditional B.W."""
    a, b = struct.unpack_from("<HH", data, pc - bias)
    require(a & 0xf800 == 0xf000 and b & 0xd000 == form, f"branch {pc:#x}")
    sign = a >> 10 & 1
    i1 = 1 ^ (b >> 13 & 1) ^ sign
    i2 = 1 ^ (b >> 11 & 1) ^ sign
    offset = ((sign << 24) | (i1 << 23) | (i2 << 22) |
              (a & 1023) << 12 | (b & 2047) << 1)
    base = (pc + 4) & ~3 if form == 0xc000 else pc + 4
    return base + signed(offset, 25)


def mov16(data, offset, reg, upper=False):
    a, b = struct.unpack_from("<HH", data, offset)
    require(a & 0xfbf0 == (0xf2c0 if upper else 0xf240)
            and (b >> 8 & 15) == reg, f"Thumb MOVW/T {offset:#x}")
    return (a & 15) << 12 | (a & 1024) << 1 | (b & 0x7000) >> 4 | (b & 255)


def verify_library(data):
    require(data[:6] == b"\x7fELF\x01\x01" and u16(data, 18) == 40,
            "little-endian ELF32/ARM")
    ph = u32(data, 28)
    require(any(struct.unpack_from("<III", data, ph + i * 32)
                == (1, 0x15be8, 0x16be8) for i in range(u16(data, 44))),
            "Thumb segment layout")
    bias = 0x1000
    # This hash-pinned ELF has 0x216 dynsym rows and 313 R_ARM_JUMP_SLOT
    # relocations. Resolve actual callees via the linked PLT, not strings.
    symbols = []
    entries = {}
    for off in range(0x1ac, 0x1ac + 0x2160, 16):
        index, value = struct.unpack_from("<II", data, off)
        start = 0x3534 + index
        name = data[start:data.index(b"\0", start)].decode("ascii")
        symbols.append(name)
        if value & 1:
            entries[name] = value & ~1
    plt = {}
    for i in range(0x9c8 // 8):
        info = u32(data, 0x61dc + 8 * i + 4)
        require(info & 255 == 22, f"PLT relocation {i}")
        plt[0x2dad0 + 32 + 16 * i] = symbols[info >> 8]

    for name, cmd, _ in COMMANDS:
        offset = entries[name] + 0x1c - bias
        require(u16(data, offset) == 0x2000 | cmd and
                u16(data, offset + 2) == 0x4790, name)
    require(u16(data, entries["get_int_data"] + 0x24 - bias) == 0x2055,
            "get_int_data cmd 85")
    require(u16(data, 0x2288c - bias) == 0x2001, "get_int_data(1)")
    calls = {
        0x16c36: "fgauge_initialization",
        0x2c776: "fg_construct_table_by_temp",
        0x2c77e: "fg_construct_vboot",
        0x2c786: "fg_construct_vboot",
        0x1b82a: "daemon_interpolation",
        0x1b84e: "daemon_interpolation",
        0x1b86e: "daemon_interpolation",
        0x1bda0: "daemon_interpolation",
        0x1bdbe: "daemon_interpolation",
        0x1e3a2: "daemon_get_rac",
        0x1e4bc: "fg_construct_battery_profile_by_vboot",
        0x1e4d2: "fg_compensate_battery_voltage_from_low",
        0x1e8da: "fg_compensate_battery_voltage_from_low",
        0x1e8f8: "fg_construct_battery_profile_by_vboot",
        0x1cfd4: "daemon_interpolation",
        0x1d040: "daemon_interpolation",
        0x1d900: "daemon_interpolation",
        0x1d918: "daemon_interpolation",
        0x244a8: "fg_update_c_dod",
        0x19800: "get_fg_hw_car",
        0x19808: "fg_update_quse",
        0x19812: "OCV_to_DOD_c",
        0x1a40c: "daemon_interpolation",
        0x25f18: "set_int_data_verify",
        0x2780e: "set_int_data_verify",
        0x19176: "set_int_data",
        0x2c79a: "fg_loading_factor_compensate",
        0x2c79e: "read_nvram_data",
        0x2c7a2: "dod_init",
        0x2c7a6: "fg_uisoc_init_update",
        0x2c7aa: "save_old_data",
        0x23986: "read_old_data",
        0x23990: "dod_init_verify_old_data",
        0x2399a: "write_old_data",
        0x23faa: "get_nvram_fail_status",
        0x23fb0: "get_sw_ocv",
        0x23ff4: "set_fg_reset_rtc_status",
        0x23ff8: "get_hw_ocv",
        0x2403a: "get_is_bat_plugout",
        0x2405e: "get_rtc_ui_soc",
        0x2406e: "get_con0_soc",
        0x24080: "get_rtc_invalid",
        0x24296: "dod_init_path13",
        0x2438c: "dod_init_ori_flow",
        0x23d7a: "dod_init_bootOCV_oldOCV",
        0x23d6c: "dod_init_result",
        0x23e70: "get_con0_soc",
        0x23e94: "SOC_to_OCV",
        0x23ed2: "dod_init_result",
        0x230a0: "get_is_fg_initialized",
        0x230c4: "dod_init_path16",
        0x2311c: "init_dod_calculate_gap",
        0x1e23e: "fg_compensate_battery_voltage",
        0x1dace: "fg_compensate_by_d",
        0x1d7ba: "fg_read_v_by_d",
        0x1d7c4: "fg_read_r_bat_by_d",
        0x22890: "get_int_data_verify",
        0x1920e: "get_int_data",
        0x226b2: "OCV_to_DOD_c",
        0x226d4: "OCV_to_DOD",
        0x22704: "fg_adc_reset",
        0x2270a: "fg_adc_reset_soff",
    }
    for pc, name in calls.items():
        target = branch(data, pc, 0xc000, bias)
        require(plt.get(target) == name, f"call {pc:#x} to {name}")
    for pc, name in [(0x23cfc, "dod_init_relocation_flow"),
                     (0x23de8, "dod_init_embedded_battery_flow")]:
        veneer = branch(data, pc, 0x9000, bias)
        ptr = veneer - bias
        lo = mov16(data, ptr, 12)
        hi = mov16(data, ptr + 4, 12, True)
        require(u16(data, ptr + 8) == 0x44fc and u16(data, ptr + 10) == 0x4760,
                f"ADD/BX veneer {veneer:#x}")
        require(plt.get(veneer + 12 + lo + (hi << 16)) == name, name)

    # CMP/MOV immediates, paths and branch boundaries. Halfwords are
    # decoded at virtual addresses in the executable segment.
    for pc, op in [(0x237c4, 0x2b58), (0x237d2, 0x2bd8), (0x237d8, 0x2b01),
                   (0x23c3e, 0x29c7), (0x23c4e, 0x2801), (0x24062, 0x2164),
                   (0x23d5c, 0x230c), (0x23ec2, 0x230d), (0x23ed0, 0x4601),
                   (0x2313c, 0x2308), (0x23322, 0x220a), (0x23490, 0x2610),
                   (0x1dad6, 0x2d06), (0x1daf6, 0x1d70)]:
        require(u16(data, pc - bias) == op, f"Thumb operand {pc:#x}")
    require(u32(data, 0x237ca - bias) == 0x7f3ff5b3, "NV custom size 0x2fc")
    require(u32(data, 0x23c4a - bias) == 0x0154f8d0, "pdata +0x154")
    require(u32(data, 0x1d7a2 - bias) == 0x0032f101, "DOD probe +50")
    for pc, opcode in [(0x25f10, 0x707af44f), (0x27806, 0x707af44f),
                       (0x17a32, 0x0080eb00), (0x19160, 0xf0f0fb91),
                       (0x1983a, 0xf2f1fb92), (0x1d112, 0xf3f6fbb3)]:
        require(u32(data, pc - bias) == opcode, f"GM30 Thumb {pc:#x}")
    for pc, opcode in [(0x1cf6e, 0xdb0e), (0x1d8b0, 0xdd6f),
                       (0x1da24, 0xdc0f), (0x1d95c, 0xdc09), (0x1d960, 0x3c0a)]:
        require(u16(data, pc - bias) == opcode, f"GM30 profile {pc:#x}")
    for addr in (0x31770, 0x31778, 0x3177c):
        require(u32(data, addr - 0x3000) == 10000, "initial GM30 factors")
    for pc, reg, val in [(0x248b2, 2, 9950), (0x1dac0, 5, 50000), (0x1dac4, 6, 50000),
                         (0x1a59c, 1, 0x7f5c), (0x1a39c, 1, 0x8be4)]:
        require(mov16(data, pc - bias, reg) == val, f"MOVW {pc:#x}")
    print(f"OK GM30 ELF, {len(calls)} calls, 2 routes, "
          f"{len(COMMANDS)} BMD getters, NV header and D0 constants")


def verify_image(data):
    for _, cmd, target in COMMANDS:
        case = 0xd54820 + 4 * u16(data, 0x1aa38ee + 2 * cmd)
        require(case == target, f"Image BMD cmd {cmd}")
    for flag, reg, mask, shift in [(10, 8, 65535, 0), (0x69f, 0xd14, 1, 0)]:
        row = struct.unpack_from("<IHHB", data, 0x1a1d318 + 12 * flag)
        require(row == (flag, reg, mask, shift), f"PMIC flag {flag:#x}")
    for pc, reg in [(0x1e0ac00, 0x2a), (0x1e0ac54, 0x24)]:
        require(struct.unpack_from("<3H", data, pc) == (reg, 255, 8),
                f"RTC table {pc:#x}")
    for slot, target in [(4, 0x84ec68), (6, 0x84ec88)]:
        require(0x84ec24 + 4 * data[0x1a1d0f8 + slot] == target,
                f"FG info slot {slot}")

    def constant(*pcs):
        result = 0
        register = u32(data, pcs[0]) & 31
        for i, pc in enumerate(pcs):
            insn = u32(data, pc)
            kind = 0x72800000 if i else 0x52800000
            require(insn & 0x7f80001f == kind | register, f"MOVZ/K {pc:#x}")
            shift = ((insn >> 21) & 3) * 16
            result &= ~(65535 << shift)
            result |= (insn >> 5 & 65535) << shift
        return result

    def jump(pc, target, link=True):
        insn = u32(data, pc)
        require(insn >> 26 == (0x25 if link else 5)
                and pc + 4 * signed(insn & 0x3ffffff, 26) == target,
                f"AArch64 branch {pc:#x}")

    # mtk_battery_init snapshots info(0) after the PL-charger handling.
    jump(0xd56b30, 0xd42aa0)
    jump(0xd56b40, 0xd429e8)
    require(u32(data, 0x851c38) == 0x2a1f03e1 and
            u32(data, 0x851c3c) == 0x2a1f03e3 and
            u32(data, 0xd56b2c) == 0x2a1f03e1, "PL charger and info(0)")

    # Command 85.1 asks for info(7), unsupported by this MT6359P driver.
    require(0xd54820 + 4 * u16(data, 0x1aa38ee + 2 * 85) == 0xd55cec,
            "cmd 85")
    jump(0xd55cf4, 0xd542c8)
    require(data[0x1aa38c2] == 0 and u32(data, 0xd54394) == 0xb81f43bf,
            "zeroed FG_GET_SHUTDOWN_CAR output")
    jump(0xd54398, 0xd42aa0)
    require(u32(data, 0xd42ad8) == 0xf940c108, "gauge ops +0x180")
    ptr = struct.unpack_from("<Q", data, 0x1dabf68 + 0x180)[0]
    jump(ptr - 0xffffff8008080000, 0x84ebf4, link=False)
    require(u32(data, 0x84ebfc) == 0x7100183f and
            u32(data, 0x84ec00) == 0x540004e8, "reject info IDs above 6")

    for pc, expected in [(0x851bf4, 0xd9a), (0x851bfc, 1), (0x851c30, 0xd9a),
                         (0xd56b24, 0x1734), (0xd54390, 7), (0x85151c, 10), (0x8528bc, 0x69f), (0x853be0, 2000),
                         (0x84ec68, 0xd9a), (0x84ec6c, 1), (0x84ec70, 4),
                         (0x84ec88, 0xd9a), (0x84ec8c, 127), (0x84ec90, 9),
                         (0x1bfd378, 0x123c), (0x1bfd428, 0x1240),
                         (0x1bfd4d8, 0x124c), (0xd4a5d4, 9000),
                         (0xd4a7cc, 9000), (0xd4a634, 50), (0xd4a744, 1800), (0xd4a7ec, 32)]:
        require(constant(pc) == expected, f"Image constant {pc:#x}")

    for pcs, low, high in [((0xd4a500, 0xd4a50c), 88, 764),
                           ((0xd4a6bc, 0xd4a6d8), 20, 1),
                           ((0xd4a6fc, 0xd4a718, 0xd4a754), 5, -35),
                           ((0xd4a720, 0xd4a760), 300, 800),
                           ((0xd4a724, 0xd4a764), 300, 1500),
                           ((0xd4a730, 0xd4a76c), 1000, 10000),
                           ((0xd4a73c, 0xd4a770), 10000, 5),
                           ((0xd4a748, 0xd4a774), 5, 15)]:
        val = constant(*pcs)
        require(val & 0xffffffff == low and signed(val >> 32, 32) == high,
                f"packed pair {pcs[0]:#x}")

    for pc, field in [(0xd560fc, 0x123c), (0xd56100, 0x1240),
                      (0xd54f90, 0x124c), (0xd55b74, 0x1250),
                      (0xd54bf0, 0xf0c)]:
        op = u32(data, pc)
        require(op & 0xffc00000 == 0xb9400000 and
                (op >> 10 & 4095) * 4 == field, f"BMD load {pc:#x}")

    def label(pc, add, name):
        a = u32(data, pc)
        b = u32(data, add)
        require(a & 0x9f000000 == 0x90000000 and b & 0xffc00000 == 0x91000000
                and (a & 31) == (b >> 5 & 31), f"ADRP/ADD {pc:#x}")
        pages = signed((a >> 5 & 0x7ffff) << 2 | (a >> 29 & 3), 21)
        addr = (pc & ~4095) + pages * 4096 + (b >> 10 & 4095)
        require(data.startswith(name.encode("ascii") + b"\0", addr), name)

    for pc, name in [(0x1be0a68, "atag,imix_r"),
                     (0x1bfd338, "atag,fg_swocv_v"),
                     (0x1bfd3e8, "atag,fg_swocv_i"),
                     (0x1bfd498, "atag,shutdown_time")]:
        label(pc, pc + 4, name)
    # LK RAC load, BMD command 11, then BMD command 85 / object 1000.
    require(u16(data, 0x1aa38ce) == 0, "SOC dispatch")
    for pc, opcode in [(0x1be0aa4, 0xb9400268), (0x1be0aac, 0xb900c928),
                       (0x866478, 0xb940c900), (0xd54b04, 0x9103214a),
                       (0xd54b14, 0x9a8a016a), (0xd54b18, 0xb9400141),
                       (0xd5430c, 0x510fa128), (0xd54334, 0x5290a3e9),
                       (0xd54338, 0x72aa3d69), (0xd5433c, 0x1100c908),
                       (0xd54348, 0x9365fd08), (0xd54354, 0xb90fd928),
                       (0xa258ac, 0xb94fd900)]:
        require(u32(data, pc) == opcode, f"RAC or SOC {pc:#x}")
    for pc, store, field, name in [
            (0xd4b1a0, 0xd4b1d4, 0x54, "COM_FG_METER_RESISTANCE"),
            (0xd4b2dc, 0xd4b318, 0x5c, "COM_R_FG_VALUE"),
            (0xd4c798, 0xd4c7cc, 0x148, "PMIC_SHUTDOWN_CURRENT"),
            (0xd4c8b8, 0xd4c8ec, 0x154, "EMBEDDED_SEL")]:
        label(pc, pc + 8, name)
        op = u32(data, store)
        require(op & 0xffc0001f == 0xb9000002 and
                (op >> 10 & 4095) * 4 == 0xa8c + field, f"pdata {name}")
    print("OK Image BMD cases, PMIC, RTC, GM30 constants and DT field offsets")


def verify_lk(data):
    require(u32(data, 0x4ca0) == 0x2b04f844 and
            data.startswith(b"atag,imix_r\0", 0x9b528), "LK RAC u32")
    require(branch(data, 0x28cd4, 0xd000) == 0x4c90, "LK target_atag_imix_r")
    for pc, target in [(0x3be6, 0x56178), (0x561ce, 0x1e49c),
                       (0x1e4da, 0x1e130), (0x1e3f8, 0x1dfe0),
                       (0x1e408, 0x1dfe0), (0x28d64, 0x3a7b0),
                       (0x28dc4, 0x3a7b0), (0x28e24, 0x3a7b0)]:
        require(branch(data, pc, 0xd000) == target, f"LK call {pc:#x}")
    require(u16(data, 0x1e5e8) == 0x2c05, "five PTIM samples")
    require(u32(data, 0x1e602) == 0x98109915, "median slots 0x40, 0x54")
    require(u32(data, 0x5620a) == 0x0800f1ca, "conditional current reversal")
    for pc, tag, source in [(0x28d52, "fg_swocv_v", 0x18),
                            (0x28db2, "fg_swocv_i", 0x37c),
                            (0x28e12, "shutdown_time", 0x5c)]:
        require(u16(data, pc) == 0xf8df and u16(data, pc + 8) == 0x447a,
                f"LK tag load {pc:#x}")
        pool = ((pc + 4) & ~3) + (u16(data, pc + 2) & 4095)
        dest = pc + 12 + u32(data, pool)
        require(data.startswith(b"atag," + tag.encode("ascii") + b"\0", dest),
                f"LK {tag}")
        load = pc - 0x22
        src = ((load + 4) & ~3) + (u16(data, load + 2) & 4095)
        require(u16(data, load) == 0xf8df and u32(data, src) == source,
                f"LK GOT slot {tag}")
    print("OK LK PTIM calls, median selectors, timeout paths, sign and DT tags")


def verify_dts(path):
    text = path.read_text(encoding="utf-8")

    def node(name):
        found = re.search(r"\b" + name + r"\s*\{([^{}]*)\};", text)
        require(found, f"missing {name}")
        return found.group(1)

    def field(body, name, expected):
        values = re.findall(r"\b" + name + r"\s*=\s*<(\w+)>\s*;", body)
        require(len(values) == 1 and int(values[0], 0) == expected, name)

    field(node("mt6359_rtc"), "base", 0x580)
    body = node("bat_gm30: battery")
    for name, val in [("EMBEDDED_SEL", 1), ("PMIC_SHUTDOWN_CURRENT", 20),
                      ("COM_FG_METER_RESISTANCE", 75), ("COM_R_FG_VALUE", 0)]:
        field(body, name, val)
    for name in ("LOW_TEMP_MODE", "QMAX_SEL", "IBOOT_SEL", "AGING_SEL",
                 "FORCE_VC_MODE", "D0_SEL", "PMIC_SHUTDOWN_SW_EN",
                 "PMIC_SHUTDOWN_TIME", "BAT_PLUG_OUT_TIME", "DIFF_SOC_SETTING",
                 "SWOCV_OLDOCV_DIFF", "SWOCV_OLDOCV_DIFF_EMB",
                 "HWOCV_OLDOCV_DIFF", "HWOCV_SWOCV_DIFF",
                 "HWOCV_SWOCV_DIFF_LT", "HWOCV_SWOCV_DIFF_LT_TEMP",
                 "VBAT_OLDOCV_DIFF", "AGING_FACTOR_MIN", "TNEW_TOLD_PON_DIFF",
                 "TNEW_TOLD_PON_DIFF2", "KEEP_100_PERCENT_MINSOC"):
        require(not re.search(r"\b" + name + r"\s*=", body), f"override {name}")
    print("OK DTS RTC base, EMBEDDED_SEL and board-specific calibration")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path, metavar="libfgauge_gm30.so")
    parser.add_argument("image", type=Path, metavar="vendor.Image")
    parser.add_argument("lk", nargs="?", type=Path, metavar="lk-a-core.bin")
    parser.add_argument("--dts", type=Path, metavar="factory.dts")
    parser.add_argument("--vendor", type=Path, help="extracted vendor root")
    args = parser.parse_args()
    try:
        verify_library(original(args.library, LIB))
        verify_image(original(args.image, IMAGE))
        if args.lk:
            verify_lk(original(args.lk, LK))
        if args.dts:
            verify_dts(args.dts)
        if args.vendor:
            daemon = original(args.vendor / "bin/fuelgauged",
                              "a10034d77b420cedd949769a4302421414d5296aee98f77456f940db6c5870e3")
            rc = (args.vendor / "etc/init/fuelgauged_init.rc").read_text()
            require("service fuelgauged /vendor/bin/fuelgauged" in rc.splitlines() and
                    b"/vendor/lib/libfgauge_gm30.so\0" in daemon and
                    b"libfgauge_setup\0" in daemon, "vendor entry")
            print("OK init registration, fuelgauged and GM30 library selection")
    except (ValueError, OSError, struct.error, KeyError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
