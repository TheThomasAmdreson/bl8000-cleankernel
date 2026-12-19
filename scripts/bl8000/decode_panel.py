#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Read BL8000 factory Linux Image and print the table block of bl8000-panel.c.

Inputs: vendor.Image, symbols (VA, file offset, symbol), optionally --lk
lk-a-core.bin for a separate byte-level comparison. No disassembler, target
execution or write access required. Prefix messages on stderr are provenance,
not C output.
"""
import argparse
from hashlib import sha256
from pathlib import Path
import struct
import sys


def require(condition, msg):
    if not condition:
        raise ValueError(msg)


def signed(n, bits):
    return n - ((n >> (bits - 1)) << bits)


def symbol_offsets(path):
    names = {}
    for line in path.read_text().splitlines():
        if line.startswith("0x"):
            va, off, name = line.split(maxsplit=2)
            names[name.split("$")[0]] = int(off, 16)
    return names


def decode(image, symbols, start, end):
    """Trace direct BL calls and check ADRP/ADD X1, MOV W2 and SUB X0."""
    writers = {symbols["mipi_dsi_dcs_write_buffer"]: "DCS",
               symbols["mipi_dsi_generic_write"]: "GEN"}
    packets = []
    for pc in range(symbols[start], symbols[end], 4):
        word, = struct.unpack_from("<I", image, pc)
        if word >> 26 != 0b100101:
            continue
        target = pc + 4 * signed(word & 0x3ffffff, 26)
        if target not in writers:
            continue
        adrp, add, mov, sub = struct.unpack_from("<4I", image, pc - 16)
        require(adrp & 0x9f00001f == 0x90000001 and
                add & 0xffc003ff == 0x91000021 and
                mov & 0xffe0001f == 0x52800002 and sub == 0xd1002100,
                f"unexpected DSI setup at Image+{pc:#x}")
        page = ((adrp >> 5) & 0x7ffff) << 2 | ((adrp >> 29) & 3)
        address = ((pc - 16) & ~4095) + 4096 * signed(page, 21)
        address += (add >> 10) & 0xfff
        size = (mov >> 5) & 0xffff
        data = image[address:address + size]
        require(1 <= len(data) == size <= 175, f"invalid length at {pc:#x}")
        packets.append((writers[target], data))
    return packets


def report(name, packets):
    stream = b"".join(bytes((int(kind == "DCS"), len(data))) + data
                      for kind, data in packets)
    print(f"{name}: {len(packets)} packets, {sum(len(p) for _, p in packets)} bytes,"
          f" tagged SHA256 {sha256(stream).hexdigest()}", file=sys.stderr)


def compare_lk(lk, name, addr, count, packets):
    from difflib import SequenceMatcher

    reference = []
    for i in range(count):
        off = addr + 208 * i
        command, size = struct.unpack_from("<IB", lk, off)
        if command == 0xfffc:
            continue  # delay
        require(command < 256 and size <= 200, f"bad LK row at {off:#x}")
        reference.append(bytes((command,)) + lk[off + 5:off + 5 + size])
    print(f"{name}: differing zero-based half-open spans, Image / LK"
          " (delay rows excluded)", file=sys.stderr)
    diff = SequenceMatcher(None, [p for _, p in packets], reference, autojunk=False)
    for tag, i, j, k, l in diff.get_opcodes():
        if tag != "equal":
            print(f"  [{i},{j}) / [{k},{l})", file=sys.stderr)


def commands(name, packets):
    print(f"static const u8 {name}[] = {{")
    for kind, data in packets:
        if data.startswith(b"\xff\x78\x07") and len(data) == 4:
            print(f"\t/* Page {data[-1]:#04x} */")
        values = [f"0x{v:02x}" for v in data]
        header = f"\t{kind}, {len(values)},"
        if len(values) <= 8:
            print(header + " " + ", ".join(values) + ",")
        else:
            print(header)
            for i in range(0, len(values), 10):
                print("\t    " + ", ".join(values[i:i+10]) + ",")
    print("};\n")


def modes(image, symbols, name, suffixes, ext):
    print(f"static const struct bl8000_panel_mode {name}_modes[] = {{")
    for hz, suffix, ex in zip((120, 90, 60), suffixes, ext):
        addr = symbols[f"default_mode_{hz}hz{suffix}"]
        clock, x, hs, he, ht, skew, y, vs, ve, vt = struct.unpack_from(
            "<10I", image, addr + 0x58)
        refresh, = struct.unpack_from("<I", image, addr + 0xd4)
        rate, = struct.unpack_from("<I", image, ex + 4)
        require(refresh == hz and skew == 0 and rate == 876, "mode mismatch")
        numbers = (clock, x, hs-x, he-hs, ht-he, y, vs-y, ve-vs, vt-ve, rate, hz)
        print("\t{ " + ", ".join(map(str, numbers)) + " },")
    print("};\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("symbols", type=Path)
    parser.add_argument("--lk", type=Path)
    args = parser.parse_args()
    image = args.image.read_bytes()
    require(sha256(image).hexdigest() ==
            "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35",
            "expected the BL8000 factory ARM64 Image")
    sym = symbol_offsets(args.symbols)
    ls = decode(image, sym, "lcm_panel_init", "lcm_probe.1360")
    dj = decode(image, sym, "lcm_panel_init.1416", "emiisu_probe")
    sleep = decode(image, sym, "lcm_unprepare", "lcm_prepare")
    sleep_dj = decode(image, sym, "lcm_unprepare.1404", "lcm_prepare.1405")
    require(sleep == sleep_dj == [("DCS", b"\x28"), ("DCS", b"\x10")],
            "sleep commands changed")
    require((len(ls), len(dj)) == (306, 493), "unexpected packet count")
    for name, packets in (("LS", ls), ("DJ", dj)):
        report(name, packets)
    if args.lk:
        lk = args.lk.read_bytes()
        require(sha256(lk).hexdigest() ==
                "be91c7c1827e84b7937f0c1d6e92786cb7a068bc72d13e605e532d801f486564",
                "expected the BL8000 LK core")
        compare_lk(lk, "LS", 0xbe44c, 304, ls)
        compare_lk(lk, "DJ", 0xcded8, 495, dj)
    # Split only at page boundaries verified in both call streams.
    require(ls[:168] == dj[:168] and ls[228:230] == dj[268:270] and
            ls[228] == ("GEN", b"\xff\x78\x07\x17"), "common pages differ")
    require(ls[-4] == dj[-3] == ("GEN", b"\xff\x78\x07\x00") and
            ls[-3] == ("DCS", b"\x35\x00") and
            ls[-2:] == dj[-2:] == [("DCS", b"\x11"), ("DCS", b"\x29")],
            "display-on commands differ")
    print("/* BEGIN factory panel tables (decode_panel.py) */")
    modes(image, sym, "ls", ("", "", ""), (0x1d169b0, 0x1d17270, 0x1d17a80))
    modes(image, sym, "dj", (".1408", ".1409", ".1410"),
          (0x1d18620, 0x1d18ee0, 0x1d196f0))
    commands("common_page_1", ls[:168])
    commands("ls_before_dsc", ls[168:228])
    commands("dj_before_dsc", dj[168:268])
    commands("common_dsc", ls[228:230])
    commands("ls_after_dsc", ls[230:-4])
    commands("dj_after_dsc", dj[270:-3])
    commands("page_zero", dj[-3:-2])
    commands("ls_tear_on", ls[-3:-2])
    for name, packet in zip(("exit_sleep", "display_on", "display_off", "enter_sleep"),
                            ls[-2:] + sleep):
        commands(name, [packet])
    print("/* END factory panel tables */")


if __name__ == "__main__":
    main()
