#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the BL8000 GM30 voltage path by reading the two original files.
No Android code, Image instruction or PMIC operation is executed.
"""
import argparse
import hashlib
import os
from pathlib import Path
import shlex
import struct
import subprocess
import sys
import tempfile

LIB = "1af806857dd178ffcc5cbef9f079d06cf07e69e3b52d8427dd396d17dcd1c1b2"
IMAGE = "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35"


def require(ok, label):
    if not ok:
        raise ValueError(label)


def original(path, size, digest):
    require(path.is_file() and path.stat().st_size == size, f"size: {path}")
    with path.open("rb") as f:
        data = f.read(size + 1)
    require(hashlib.sha256(data).hexdigest() == digest, f"SHA-256: {path}")
    return data


def u16(data, offset):
    return struct.unpack_from("<H", data, offset)[0]


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def signed(value, bits):
    sign = 1 << (bits - 1)
    return (value ^ sign) - sign


def symbols(data):
    """Follow the section links of this hash-pinned Android ELF32."""
    require(data[:6] == b"\x7fELF\x01\x01" and u16(data, 18) == 40,
            "expected little-endian ARM ELF32")
    offset = u32(data, 32)
    size, count, strings = struct.unpack_from("<HHH", data, 46)
    sh = [struct.unpack_from("<10I", data, offset + size * i)
          for i in range(count)]

    def name(table, index):
        start = sh[table][4] + index
        return data[start:data.index(b"\0", start)].decode("ascii")

    sections = {name(strings, h[0]): h for h in sh}
    text = sections[".text"]
    require(text[3] - text[4] == 0x1000, "unexpected .text layout")
    syms = sections[".dynsym"]
    names, entry = [], {}
    for pos in range(syms[4], syms[4] + syms[5], syms[9]):
        index, addr, _, info, _, section = struct.unpack_from("<IIIBBH",
                                                              data, pos)
        sym = name(syms[6], index)
        names.append(sym)
        if section and info & 15 == 2 and addr & 1:
            entry[sym] = addr - 1

    # R_ARM_JUMP_SLOT. Resolve a BLX via the decoded PLT GOT slot.
    rel = sections[".rel.plt"]
    slots = {}
    for pos in range(rel[4], rel[4] + rel[5], rel[9]):
        addr, info = struct.unpack_from("<II", data, pos)
        require(info & 255 == 22, f"PLT relocation {pos:#x}")
        slots[addr] = names[info >> 8]

    # This library uses ungrouped APS2 R_ARM_GLOB_DAT entries only.
    rel = sections[".rel.dyn"]
    pos = rel[4]
    require(data[pos:pos + 4] == b"APS2", "Android relocation header")
    pos += 4

    def sleb():
        nonlocal pos
        value = 0
        for bits in range(0, 35, 7):
            b = data[pos]
            pos += 1
            value |= (b & 127) << bits
            if not (b & 128):
                return signed(value, bits + 7)
        raise ValueError("invalid SLEB128")

    left, addr, got = sleb(), sleb(), {}
    while left:
        group, flags = sleb(), sleb()
        require(0 < group <= left and not flags, "unexpected APS2 group")
        for _ in range(group):
            addr += sleb()
            info = sleb()
            require(info & 255 == 21, "non-GLOB_DAT relocation")
            got[addr] = names[info >> 8]
        left -= group
    require(len(got) == 183 and pos == rel[4] + rel[5], "APS2 extent")
    return entry, slots, got


def call(data, pc, slots):
    a, b = struct.unpack_from("<HH", data, pc - 0x1000)
    require(a & 0xf800 == 0xf000 and b & 0xd001 == 0xc000, f"BLX {pc:#x}")
    sign = (a >> 10) & 1
    i1 = 1 ^ sign ^ (b >> 13 & 1)
    i2 = 1 ^ sign ^ (b >> 11 & 1)
    disp = ((sign << 24) | (i1 << 23) | (i2 << 22) |
            ((a & 1023) << 12) | ((b & 2047) << 1))
    plt = ((pc + 4) & ~3) + signed(disp, 25)
    # ARM PLT sequence ADD ip, pc, #imm / ADD ip, ip, #imm / LDR pc.
    a, b, c = struct.unpack_from("<III", data, plt - 0x1000)
    require((a >> 12, b >> 12, c >> 12) == (0xe28fc, 0xe28cc, 0xe5bcf),
            f"PLT {plt:#x}")

    def immediate(word):
        rot = (word >> 8 & 15) * 2
        val = word & 255
        return ((val >> rot) | (val << (32 - rot))) & 0xffffffff

    return slots[plt + 8 + immediate(a) + immediate(b) + (c & 4095)]


def literal(data, load, add, got):
    """Thumb LDR (literal) followed by ADD Rd, pc, using the same Rd."""
    a, b = u16(data, load - 0x1000), u16(data, add - 0x1000)
    require(a >> 11 == 9 and b & 0xfff8 == 0x4478 and
            (a >> 8 & 7) == (b & 7), f"PC relative pair {load:#x}")
    pool = ((load + 4) & ~3) + (a & 255) * 4
    addr = (u32(data, pool - 0x1000) + add + 4) & 0xffffffff
    return got.get(addr, addr)


def mov16(data, pc, reg, high=False):
    a, b = struct.unpack_from("<HH", data, pc - 0x1000)
    require(a & 0xfbf0 == (0xf2c0 if high else 0xf240)
            and b >> 15 == 0 and (b >> 8 & 15) == reg, f"MOVW/T {pc:#x}")
    return ((a & 15) << 12) | ((a & 1024) << 1) | ((b & 0x7000) >> 4) | (b & 255)


def verify_library(data):
    entry, slots, got = symbols(data)
    funcs = {
        "fg_update_v_dod": 0x198a8, "fg_set_soc_by_vc_mode": 0x19d74,
        "fg_update_c_dod": 0x197d0, "fg_update_quse": 0x1ae3c,
        "get_fg_sw_car": 0x1db50, "get_fg_sw_car_dc_ratio": 0x1dc6c,
        "daemon_fg_nafg_int_handler": 0x2a0e0, "dod_init_result": 0x225d4,
        "fg_read_r_bat_by_d": 0x1d458, "fg_read_charging_r_bat_by_d": 0x1d510,
        "OCV_to_DOD": 0x1a594, "DOD_to_OCV": 0x1a694,
        "daemon_interpolation": 0x19134, "fg_update_nag_c_dltv_thr": 0x25abc,
        "fg_set_nafg_interrupt": 0x25c0c, "get_nafg_vbat": 0x18784,
        "get_fg_sw_car_nafg_cnt": 0x17b74, "get_fg_sw_car_nafg_dltv": 0x17bb0,
        "get_fg_sw_car_nafg_c_dltv": 0x17bec,
    }
    for name, pc in funcs.items():
        require(entry[name] == pc, name)
    calls = {
        0x193e6: "fg_update_v_dod", 0x193ea: "fg_set_soc_by_vc_mode",
        0x198f2: "get_fg_hw_car", 0x19904: "fg_read_r_bat_by_d",
        0x19910: "fg_read_charging_r_bat_by_d", 0x19950: "get_temperature",
        0x1996a: "get_fg_sw_car_dc_ratio", 0x199d4: "get_fg_sw_car",
        0x19a74: "fg_update_quse", 0x19a7e: "OCV_to_DOD", 0x19ada: "DOD_to_OCV",
        0x1a60c: "daemon_interpolation", 0x1a70c: "daemon_interpolation",
        0x1d4ca: "daemon_interpolation", 0x1d57e: "daemon_interpolation",
        0x1db58: "get_fg_sw_car_nafg_cnt", 0x1db5e: "get_fg_sw_car_nafg_dltv",
        0x1db66: "get_fg_sw_car_nafg_c_dltv", 0x1dbaa: "get_nafg_vbat",
        0x1dc82: "get_fg_sw_car_nafg_c_dltv", 0x244be: "fg_update_v_dod",
        0x2a10a: "fg_update_v_dod", 0x2a11a: "fg_update_nag_c_dltv_thr",
        0x2a122: "set_nag_zcv", 0x2a128: "set_nag_c_dltv_thr",
        0x2a81a: "fg_update_v_dod", 0x2a81e: "fg_set_soc_by_vc_mode",
    }
    for pc, name in calls.items():
        require(call(data, pc, slots) == name, f"{pc:#x} -> {name}")
    refs = [
        (0x1982c, 0x19832, "quse_tb1"), (0x198b8, 0x198ba, 0x31820),
        (0x198ec, 0x198ee, "ptable"), (0x19914, 0x19916, 0x31810),
        (0x1991e, 0x19920, 0x3181c), (0x19926, 0x19928, 0x31818),
        (0x1994a, 0x1994c, 0x31814), (0x19956, 0x1995c, "dcr_start"),
        (0x19970, 0x19976, "T_table"), (0x19982, 0x19986, "pdata"),
        (0x199ca, 0x199cc, 0x31828), (0x199de, 0x199e0, "dcr_car_v"),
        (0x199ea, 0x199ee, "dcr_count"), (0x19a1e, 0x19a20, "dcr_fg_car2"),
        (0x19a3e, 0x19a42, "dcr_fg_car1"), (0x19a60, 0x19a62, "dcr_ratio_5"),
        (0x19a78, 0x19a7a, 0x317cc), (0x19a82, 0x19a8a, 0x317c8),
        (0x19a8e, 0x19a90, 0x317c4), (0x19a96, 0x19a9c, "quse"),
        (0x19ad0, 0x19ad4, 0x31804), (0x19d7a, 0x19d7c, 0x31848),
        (0x19d82, 0x19d8a, 0x31804), (0x19d84, 0x19d8c, 0x317d4),
        (0x19d96, 0x19d98, 0x317b4), (0x19dac, 0x19dae, "disable_nafg"),
        (0x19db8, 0x19dba, "enable_low_temp_mode"), (0x19dfe, 0x19e02, 0x3184c),
        (0x1ae44, 0x1ae46, "aging_factor"), (0x1ae54, 0x1ae58, "aging_factor_cust"),
        (0x1af26, 0x1af28, "qmax_t_0ma"), (0x1af4c, 0x1af4e, "loading_factor1"),
        (0x1af62, 0x1af64, "loading_factor2"), (0x1af7a, 0x1af7c, "quse"),
        (0x1db6a, 0x1db78, 0x31810), (0x1dc86, 0x1dc92, 0x31814),
        (0x226c2, 0x226c4, 0x317cc), (0x2270e, 0x22712, 0x31848),
        (0x22736, 0x22738, 0x31828), (0x2439c, 0x243a0, 0x31848),
    ]
    for load, add, target in refs:
        require(literal(data, load, add, got) == target, f"GOT/local {add:#x}")
    print(f"OK GM30: {len(funcs)} entries, {len(got)} APS2 relocations, "
          f"{len(calls)} BLX and {len(refs)} references")

    verify_arithmetic(data)


def division(data, pc, den, reg, mult):
    """Check SMMUL/SMMLA, ASR and the final high-word sign correction."""
    a, b, shift, plus, last = struct.unpack_from("<5H", data, pc - 0x1000)
    dst = (b >> 8) & 15
    n, m, acc = a & 15, b & 15, b >> 12
    require(a & 0xfff0 == 0xfb50 and b & 0xf0 == 0, f"SMML* {pc:#x}")
    if acc == 15:
        require(m == reg and mult < 1 << 31, f"SMMUL {pc:#x}")
    else:
        # SMMLA uses the input as accumulator, adding 2**32 to
        # the signed multiplier before the high word is selected.
        require(n == reg and m == acc and mult >= 1 << 31, f"SMMLA {pc:#x}")
    require(shift >> 11 == 2 and shift >> 3 & 7 == dst, f"ASR {pc:#x}")
    bits = 32 + (shift >> 6 & 31)
    require(plus == 0xeb00 | (shift & 7) and last & 0xf0ff == 0x70d0 | dst,
            f"ADD with LSR 31 {pc:#x}")
    # For |x| <= 2**31 this strict bound makes the approximation
    # error positive and smaller than 1/den for every nonzero |x|.
    # Thus the signed right shift plus sign bit truncates toward zero.
    error = mult * den - (1 << bits)
    require(0 < error * (1 << 31) < (1 << bits), f"reciprocal for {den}")


def verify_arithmetic(data):
    for lo, hi, reg, den, ops in [
        (0x199a4, 0x199a8, 1, 100, [0x199ae]),
        (0x19ab6, 0x19abe, 3, 10000, [0x19ac2]),
        (0x1af32, 0x1af36, 2, 10000, [0x1af3a, 0x1af58, 0x1af70]),
        (0x1db96, 0x1db9c, 1, 3600, [0x1dba0]),
        (0x1dcae, 0x1dcb4, 2, 3600, [0x1dcb8]),
        (0x25ac4, 0x25ac8, 4, 10000, [0x25af4]),
        (0x25b0e, 0x25b12, 2, 100, [0x25b16]),
    ]:
        mult = mov16(data, lo, reg) | mov16(data, hi, reg, True) << 16
        for pc in ops:
            division(data, pc, den, reg, mult)
    for pc, reg in [(0x1db6e, 0), (0x1dc88, 1)]:
        num = mov16(data, pc, reg) | mov16(data, pc + 4, reg, True) << 16
        require(signed(num, 32) == -10000, f"CAR multiplier {pc:#x}")
    for pc, reg, val in [(0x198fc, 6, 0x7f5c), (0x19a84, 2, 10000),
                         (0x1dbae, 1, 26000)]:
        require(mov16(data, pc, reg) == val, f"constant {pc:#x}")
    for pc, cmd in [(0x17b92, 0x25), (0x17bce, 0x26), (0x17c0a, 0x27),
                    (0x187a0, 0x38), (0x193e4, 1), (0x199d0, 0),
                    (0x19a6e, 2), (0x244bc, 1), (0x2a108, 0), (0x2a818, 1)]:
        require(u16(data, pc - 0x1000) == 0x2000 | cmd, f"MOVS r0 {pc:#x}")

    # LDR.W offsets from the active fuel-gauge configuration.
    for pc, offset in [
        (0x199a0, 0x138), (0x199ba, 0x144), (0x199f4, 0x1b8),
        (0x19da6, 0x150), (0x19dc4, 0x12c), (0x19ddc, 0x120),
        (0x19e9a, 0x130), (0x19ea2, 0x128), (0x19ea8, 0x124),
        (0x1ae6a, 0x258), (0x1db8a, 0x134), (0x1dca2, 0x134),
        (0x24398, 0x150), (0x25ade, 0xb0), (0x25ae6, 0x134),
    ]:
        a, b = struct.unpack_from("<HH", data, pc - 0x1000)
        require(a >> 4 == 0xf8d and b & 4095 == offset, f"LDR.W {pc:#x}")
    for pc, offset in [(0x1db86, 0x54), (0x1db88, 0x5c),
                       (0x1dc9e, 0x54), (0x1dca0, 0x5c)]:
        word = u16(data, pc - 0x1000)
        require(word >> 11 == 13 and (word >> 6 & 31) * 4 == offset,
                f"LDR {pc:#x}")
    a, b = struct.unpack_from("<HH", data, 0x1998e - 0x1000)
    require(a >> 4 == 0xe9d and b >> 8 == 0x12 and (b & 255) * 4 == 0x13c,
            "NAFG ratio mode and temperature threshold pair")
    for pc, dst, num, den in [(0x19160, 0, 1, 0), (0x19a56, 1, 1, 3),
                              (0x19aa6, 1, 1, 3), (0x1db92, 0, 0, 1),
                              (0x1dcaa, 1, 1, 2), (0x25b00, 1, 5, 1)]:
        a, b = struct.unpack_from("<HH", data, pc - 0x1000)
        op = 0xfbb0 if pc == 0x19a56 else 0xfb90  # only DCR uses UDIV
        require(a == op | num and b == 0xf0f0 | (dst << 8) | den,
                f"division {pc:#x}")
    for pc, cond, target in [
        (0x19934, "ge", 0x19946), (0x19994, "le", 0x19998),
        (0x199ce, "ne", 0x19a6e), (0x199fc, "ge", 0x19a1e),
        (0x19ab2, "gt", 0x19ad0), (0x19d90, "ne", 0x19de6),
        (0x19db6, "eq", 0x19dee), (0x19dc2, "eq", 0x19dee),
        (0x19dca, "le", 0x19e88), (0x19ea0, "ge", 0x19ea8),
        (0x19eb4, "lt", 0x19dee), (0x1ae6e, "ne", 0x1af1c),
        (0x1a5c2, "le", 0x1a5fa),
        (0x1a6c0, "ge", 0x1a6f8), (0x1d47e, "gt", 0x1d4b6),
        (0x1d538, "gt", 0x1d570), (0x243a2, "eq", 0x243aa),
        (0x243a6, "ne", 0x243ac),
    ]:
        word = u16(data, pc - 0x1000)
        cc = {"eq": 0, "ne": 1, "ge": 10, "lt": 11, "gt": 12, "le": 13}
        require(word >> 8 == 0xd0 | cc[cond] and
                pc + 4 + 2 * signed(word & 255, 8) == target,
                f"branch {cond} {pc:#x}")
    print("OK Thumb: VC and table comparisons, signed divisions, DCR, "
          "NAFG event arguments and 9 reciprocal sequences")


def page(data, pc, reg):
    word = u32(data, pc)
    require(word & 0x9f00001f == 0x90000000 | reg, f"ADRP {pc:#x}")
    disp = ((word >> 5 & 0x7ffff) << 2) | (word >> 29 & 3)
    return (pc & ~4095) + signed(disp, 21) * 4096


def addend(data, pc, src, dst):
    word = u32(data, pc)
    require(word & 0xffc003ff == 0x91000000 | src << 5 | dst, f"ADD {pc:#x}")
    return word >> 10 & 4095


def verify_defaults(data):
    """Verify the actual constant producers and the matching store offsets."""
    base = page(data, 0xd4a540, 8) + addend(data, 0xd4a548, 8, 8)
    require(base == 0x259fa8c + 0x18, "fg_custom_init_from_header base")
    values = {31: 0}
    for reg, lo, hi in [(1, 0xd4a6a8, 0xd4a6c8), (2, 0xd4a6ac, 0xd4a6cc),
                        (3, 0xd4a688, 0xd4a6b0), (12, 0xd4a5fc, None),
                        (15, 0xd4a6b4, 0xd4a6d0), (18, 0xd4a604, 0xd4a638),
                        (10, 0xd4a750, 0xd4a778)]:
        word = u32(data, lo)
        require(word & 0x7fe0001f == 0x52800000 | reg, f"MOVZ {lo:#x}")
        values[reg] = word >> 5 & 0xffff
        if hi:
            word = u32(data, hi)
            require(word & 0xffe0001f == 0xf2c00000 | reg, f"MOVK {hi:#x}")
            values[reg] |= (word >> 5 & 0xffff) << 32

    def store(pc, offset, expected):
        word = u32(data, pc)
        require(word >> 22 == 0x2a4 and word >> 5 & 31 == 8 and
                ((word >> 15 & 127) * 8 + 0x18) == offset, f"STP {pc:#x}")
        regs = [word & 31, (word >> 10) & 31]
        for i, val in enumerate(expected):
            actual = (values[regs[i // 2]] >> ((i % 2) * 32)) & 0xffffffff
            require(actual == val, f"pdata+{offset + i * 4:#x}")

    store(0xd4a700, 0x120, [300, 500, 300, 7000])
    store(0xd4a6e8, 0x130, [3000, 10, 100, 0])
    store(0xd4a704, 0x140, [1, 1500])
    store(0xd4a728, 0x150, [0])
    word = u32(data, 0xd4a674)  # STUR x18, [x8, #off], upper word
    require(word & 0xffe00fff == 0xf8000000 | 8 << 5 | 18 and
            (word >> 12 & 511) + 0x18 + 4 == 0xb0 and values[18] >> 32 == 50,
            "DIFF_SOC_SETTING")
    word = u32(data, 0xd4a7bc)
    require(word & 0xffc003ff == 0xf9000000 | 17 << 5 | 10 and
            addend(data, 0xd4a788, 8, 17) + (word >> 10 & 4095) * 8 + 0x1c
            == 0x1b8 and values[10] >> 32 == 1000, "DCR count")
    word = u32(data, 0xd4a7e0)
    require(word & 0xffc003ff == 0xb9000000 | 8 << 5 | 31 and
            (word >> 10 & 4095) * 4 + 0x18 == 0x258, "aging selector")

    # Check property -> field mapping only. Actual board values need DT.
    for adr, prop, field, reg, off in [
        (0xd4b1a0, "COM_FG_METER_RESISTANCE", 0xd4b1cc, 9, 0x54),
        (0xd4b2dc, "COM_R_FG_VALUE", 0xd4b308, 10, 0x5c),
    ]:
        name = page(data, adr, 1) + addend(data, adr + 8, 1, 1)
        word = u32(data, field + (8 if reg == 9 else 16))
        require(data[name:data.index(b"\0", name)].decode() == prop and
                word & 0xffc003ff == 0xb9000000 | reg << 5 | 2 and
                page(data, field, reg) + (word >> 10 & 4095) * 4 ==
                0x259fa8c + off, prop)
    print("OK Image: GM30 VC and NAFG defaults, aging, DCR and DT field offsets")


def verify_image(data):
    verify_defaults(data)
    fields = [
        (0x910, 0x11be, 1, 0), (0x912, 0x11be, 1, 2),
        (0x913, 0x11be, 3, 3), (0x914, 0x11be, 1, 10),
        (0x916, 0x11c0, 0x7fff, 0), (0x917, 0x11c2, 0xffff, 0),
        (0x918, 0x11c4, 0x7ff, 0), (0x919, 0x11c6, 0xffff, 0),
        (0x91a, 0x11c8, 0x3ff, 0), (0x91b, 0x11ca, 0xffff, 0),
        (0x91c, 0x11cc, 0xffff, 0), (0x91d, 0x11ce, 0x7ff, 0),
    ]
    for spec in fields:
        index = spec[0]
        require(struct.unpack_from("<IHHB", data, 0x1a1d318 + index * 12)
                == spec, f"pmu_flags_table {index:#x}")
    for cmd, pc in [(0x25, 0xd55210), (0x26, 0xd55238), (0x27, 0xd55260),
                    (0x38, 0xd55630)]:
        target = 0xd54820 + u16(data, 0x1aa38ee + cmd * 2) * 4
        require(target == pc, f"BMD command {cmd:#x}")
    # Match each cached BMD read against the destination of its IRQ store.
    irq_base = page(data, 0xd52d40, 20) + addend(data, 0xd52d44, 20, 20)
    for pc, cache, store, reg in [(0xd5521c, 0xd55ea4, 0xd52d88, 8),
                                  (0xd55244, 0xd55edc, 0xd52d8c, 9),
                                  (0xd5526c, 0xd55f14, 0xd52d90, 10)]:
        branch = u32(data, pc)
        load = u32(data, cache + 4)
        write = u32(data, store)
        require(branch & 0xff00001f == 0x54000001 and
                pc + 4 * signed(branch >> 5 & 0x7ffff, 19) == cache and
                load & 0xffc003ff == 0xb9400000 | 8 << 5 | 1 and
                write & 0xffc003ff == 0xb9000000 | 20 << 5 | reg and
                page(data, cache, 8) + (load >> 10 & 4095) * 4 ==
                irq_base + (write >> 10 & 4095) * 4, f"NAG cache {pc:#x}")
    # The corner selector is cleared before both strict comparisons.
    word = u32(data, 0x851750)
    require(word & 0xffc003ff == 0xb9000000 | 22 << 5 | 31 and
            (word >> 10 & 4095) * 4 == 0x870, "previous NAG corner")
    for pc, cond, target in [(0x8517c4, 11, 0x8517dc), (0x8517d0, 10, 0x8517dc),
                             (0x8517e4, 12, 0x8517fc), (0x8517f0, 13, 0x8517fc)]:
        word = u32(data, pc)
        require(word & 0xff00001f == 0x54000000 | cond and
                pc + 4 * signed(word >> 5 & 0x7ffff, 19) == target,
                f"NAG corner comparison {pc:#x}")
    for pc in range(0x8518cc, 0x851945, 0x18):
        word = u32(data, pc)
        require(word & 0xfff8001f == 0x37000000 | 15 << 19 and
                pc + 4 * signed(word >> 5 & 0x3fff, 14) == 0x851950,
                f"VBAT ready bit {pc:#x}")
    for pc, val in [
        (0x8518bc, 0x11d2), (0x85195c, 63000), (0x8517bc, 31501),
        (0x8517c8, 31500), (0x8517dc, 31499), (0x852be4, 121),
        (0x852bf0, 0x914), (0x852bfc, 0x910), (0x852c24, 0x919),
        (0x852c34, 0x91a), (0x852c98, 0x91b), (0x852d44, 0x91c),
        (0x852d54, 0x91d), (0x852cb4, 63000), (0x852d88, 63000),
        (0x852dc4, 63000), (0x852e34, 63000), (0xd52d4c, 12),
        (0xd52df4, 0x1000), (0x852a34, 0x7fff), (0x852a4c, 0x916),
        (0x852a5c, 0x918), (0x852a68, 0x917), (0x852aa8, 2),
        (0x852abc, 0x913), (0x852ac4, 0x912),
    ]:
        word = u32(data, pc)
        require(word >> 21 == 0x294 and word >> 5 & 0xffff == val,
                f"MOVZ {pc:#x}")
    for pc, dest in [
        (0x8519b4, 0x85170c), (0xd52d54, 0xd412f8), (0xd52d60, 0xd41920),
        (0xd52d6c, 0xd419d0), (0xd52d78, 0xd41a80), (0xd52dc8, 0xd41870),
        (0xd52df8, 0xd38e9c), (0xd5522c, 0xd41920), (0xd55254, 0xd419d0),
        (0xd5527c, 0xd41a80), (0xd55644, 0xd42518),
    ]:
        word = u32(data, pc)
        require(word >> 26 == 37 and
                pc + signed(word & 0x3ffffff, 26) * 4 == dest, f"BL {pc:#x}")
    print("OK MT6359P: 12 fields, 4 dispatch targets, 3 cache branches, "
          "NAG scaling and interrupt calls")


def run_tests():
    src = Path(__file__).resolve().with_name("test_v.c")
    cc = shlex.split(os.environ.get("HOSTCC", "cc"))
    require(cc, "empty HOSTCC")
    sys.stdout.flush()
    with tempfile.TemporaryDirectory(prefix="gm30-v-") as tmp:
        exe = Path(tmp) / "test_v"
        subprocess.run(cc + ["-std=c11", "-Wall", "-Wextra", "-Werror",
                             "-O2", str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path, metavar="libfgauge_gm30.so")
    parser.add_argument("image", type=Path, metavar="vendor.Image")
    parser.add_argument("--static-only", action="store_true",
                        help="skip compiling and running the synthetic C tests")
    args = parser.parse_args()
    try:
        verify_library(original(args.library, 191680, LIB))
        verify_image(original(args.image, 32860160, IMAGE))
        if not args.static_only:
            run_tests()
    except (OSError, ValueError, KeyError, struct.error,
            subprocess.CalledProcessError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
