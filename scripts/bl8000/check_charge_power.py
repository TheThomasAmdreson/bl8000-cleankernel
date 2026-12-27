#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Cross-check BL8000 power operations on factory files. No device access."""
import argparse
import hashlib
from pathlib import Path
import re
import struct

root = Path(__file__).resolve().parents[2]
base = 0xffffff8008080000
image_hash = "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35"


def require(eq, label):
    if not eq:
        raise ValueError(label)


def node(text, name):
    key = re.search(r"(?m)^\s*(?:[a-zA-Z_]\w*:\s*)?" + re.escape(name) + r"\s*\{", text)
    require(key, f"missing {name}")
    depth = 1
    for m in re.finditer(r"[{}]", text[key.end():]):
        depth += 1 if m[0] == "{" else -1
        if not depth:
            return text[key.end():key.end() + m.start()]
    raise ValueError(f"unterminated {name}")


def cells(text):
    return {name: [int(v, 0) for v in values.split()] for name, values in
            re.findall(r"(?m)^\s*([\w,.-]+)\s*=\s*<([0-9a-fA-Fx\s]+)>;", text)}


def verify_dts():
    dts = (root / "Documentation/bl8000/factory.dts").read_text()
    dt_dir = root / "arch/arm64/boot/dts/mediatek/bl8000"
    lk = (dt_dir / "mt6877-bl8000-lk.dts").read_text()
    overlay = (dt_dir / "mt6877-bl8000-board.dtso").read_text()
    kernel = root / "drivers/power/supply"
    cfg = (kernel / "bl8000-charge-board.h").read_text()
    policy = (kernel / "bl8000-charge-policy.h").read_text()
    numbers = dict(re.findall(r"^#define (BP_\w+)\s+(\d+)", policy, re.M))
    parts = {
        "input": node(dts, "charger"),
        "chg": node(node(dts, "mt6360_pmu_dts"), "chg"),
        "out": node(dts, "usb-otg-vbus"),
        "limits": node(node(dts, "odm"), "mtk_pe50"),
        "sc": node(dts, "sc8541@6A"),
        "pps": node(node(dts, "odm"), "pca_pps_ta"),
    }
    matched = 0
    for group in ("input", "chg", "out", "limits"):
        fragment = cfg.split("bp_cell " + group + "[] = {", 1)[1].split("};", 1)[0]
        actual = cells(parts[group])
        for name, literal in re.findall(r'\{ "([^"]+)", (\w+) \}', fragment):
            require(actual.get(name) == [int(numbers.get(literal, literal))],
                    f"{group} {name}")
            matched += 1
    require(matched >= 54, "incomplete board policy")
    require('algorithm_name = "SwitchCharging2"' in parts["input"], "algorithm")
    require("enable_pe_5;" in parts["input"], "PE5 capability")
    require("force_cv;" in parts["pps"] and cells(parts["pps"])["ita_min"] == [1000],
            "PPS mode and minimum")
    for key, values in [("ita_level", [3000, 2500, 2000, 1500]),
                        ("rcable_level", [275, 300, 375, 500])]:
        require(cells(parts["limits"])[key] == values, key)
        text = ", ".join(str(x) for x in values)
        require(text in policy and text in cfg, f"live {key} table")
    require('mtk_pe50 = "/fragment@58:target:0";' in overlay, "PE5 overlay")
    limits = cells(node(node(lk, "odm"), "mtk_pe50"))
    patch = cells(node(node(overlay, "fragment@58"), "__overlay__"))
    require(limits["vbat_cv"] == [4480] and patch["vbat_cv"] == [4450],
            "battery ceiling must come from the board overlay")
    limits.update(patch)
    require(limits == cells(parts["limits"]), "LK plus overlay PE5 tables")
    sc = {k: v for k, v in cells(parts["sc"]).items() if k.startswith("sc,sc8541,")}
    require(len(sc) == 37, "SC field count")
    for k in ("tshut-dis", "tsbus-flt-dis", "tsbat-flt-dis", "wd-timeout-dis"):
        require(sc["sc,sc8541," + k] == [1], k)
    require(all(cells(node(lk, "sc8541@6A")).get(k) == v for k, v in sc.items()),
            "SC LK properties")
    require(cells(node(dts, "battery"))["PMIC_MIN_VOL"] == [34000],
            "minimum system voltage")
    require(max(cells(node(dts, "battery"))["g_QMAX_SYS_VOL"]) == 34950,
            "battery reserve")
    print(f"BL8000 DT: {matched} exact profile cells, 37 SC8541 fields, fixed PD 5 V,"
          " PE5 4480 -> 4450 mV board overlay and single-divider cable bands passed.")
    return parts


def extend(value, bits):
    return (value ^ (1 << (bits-1))) - (1 << (bits-1))


def verify_image(path, parts):
    img = path.read_bytes()
    require(hashlib.sha256(img).hexdigest() == image_hash, "unrecognized stock Image")

    def w(at):
        return struct.unpack_from("<I", img, at)[0]

    def pointer(at):
        return struct.unpack_from("<Q", img, at)[0] - base

    def string(at):
        require(0 < at < len(img), "string pointer")
        return img[at:img.index(0, at)].decode("ascii")

    def branch(pc, target, link=True):
        value = w(pc)
        disp = extend(value & 0x3ffffff, 26)
        require(value >> 26 == (0x25 if link else 5) and pc+4*disp == target,
                f"branch {pc:#x} -> {target:#x}")

    def mov(pc, reg, value):
        require(w(pc) == 0x52800000 | (value << 5) | reg, f"mov w{reg} at {pc:#x}")

    for slot, target in [(0x20, 0x86e410), (0x48, 0x86e6b0), (0x70, 0x86ea64),
                         (0x178, 0x86f588), (0x188, 0x86f80c), (0x238, 0x870d3c)]:
        branch(pointer(0x1a34450 + slot), target, False)

    for pc, target in [(0xb27be8, 0xd58cbc), (0xb27bf8, 0xd58dcc),
                       (0xb27c08, 0xd58cbc), (0xb27b6c, 0xd58cbc),
                       (0x86ed14, 0x868c58), (0x871834, 0x868c58),
                       (0xb15a4, 0xa258a8), (0xbe808, 0xd710e0),
                       (0xbe8c0, 0xd7041c), (0xafa38, 0xb3c5b4),
                       (0xafa58, 0xb3c5b4), (0xafa94, 0xaf1f0),
                       (0xd6f6a0, 0xd5acdc), (0xd5f56c, 0xd57c04),
                       (0xd6ad1c, 0xd576a0), (0xbacb0, 0xbb7d8),
                       (0xbad38, 0xd707a4), (0xbb8cc, 0xd7091c),
                       (0xbb9b4, 0xd709d4), (0xbba0c, 0xd70a8c),
                       (0xbba50, 0xd70e04), (0xd72820, 0xdf3970),
                       (0xd73694, 0x829978), (0xd733a4, 0x829978),
                       (0xd73474, 0x829978), (0xd73578, 0x82b5a8),
                       (0xd72e20, 0x829978)]:
        branch(pc, target)

    for site, reg, mask in [(0x86f5d0, 0x1d, 128), (0x86f660, 0x11, 1),
                            (0x86f8d0, 0x1a, 7), (0x86e484, 0x12, 1),
                            (0x86e72c, 0x17, 252), (0x86ebf0, 0x13, 252)]:
        mov(site, 1, reg)
        mov(site + 4, 2, mask)
        branch(site + (12 if site in (0x86f5d0, 0x86f660, 0x86f8d0) else 8), 0x868e08)
    mov(0x86ed10, 1, 0x11)
    mov(0x871830, 1, 0x11)
    mov(0xafa2c, 2, 5000)
    mov(0xafa30, 3, 3000)
    require(string(0x1870251) == "primary_chg", "extcon charger")
    require(w(0xb27bf0) == 0x52909001 and w(0xb27bf4) == 0x72a003c1,
            "stock 2000000 uA request")
    require(struct.unpack_from("<8I", img, 0x196f2e0) ==
            (500000, 700000, 1100000, 1300000, 1800000, 2100000, 2400000, 3000000),
            "boost table")
    for pos, value in [(0xd5ad18, 0xb903de83), (0x8721bc, 0x2a1f03e0),
                       (0xd5f524, 0x51032108), (0xd5f550, 0x51032129),
                       (0x86f5cc, 0x13000274)]:
        require(w(pos) == value, f"switching path {pos:#x}")
    require(string(0x182925a) == "%s: BATSYSUV occurred\n", "battery fault")
    print("Factory Image: OTG charger class, enable/watchdog, charge limits, dynamic MIVR,"
          " switcher, PE5 SOC gate, APDO and 5 V authentication verified.")

    # Recover the 37 (property-name, destination) pairs written on the
    # stack in sc8541_charger_probe, then match each destination to its
    # hardware field in sc8541_init_device. The chip status is separate.
    values = {20: 0x3000000}
    stack = {}
    for pc in range(0xd7259c, 0xd72808, 4):
        insn = w(pc)
        dst, src = insn & 31, insn >> 5 & 31
        if insn & 0x9f000000 == 0x90000000:
            imm = ((insn >> 5 & 0x7ffff) << 2) | (insn >> 29 & 3)
            values[dst] = (pc & ~4095) + (extend(imm, 21) << 12)
        elif insn & 0xffc00000 == 0x91000000 and src in values:
            values[dst] = values[src] + ((insn >> 10) & 4095)
        elif src == 31 and insn & 0xffc00000 == 0xa9000000:
            offset = ((insn >> 15) & 127) * 8
            stack[offset], stack[offset+8] = values[dst], values[insn >> 10 & 31]
        elif src == 31 and insn & 0xffc00000 == 0xf9000000:
            stack[(insn >> 10 & 4095)*8] = values[dst]
    require(len(stack) == 74, "SC8541 property pairs")
    index = {}
    ids = list(range(26)) + list(range(32,41)) + [50,51]
    for n in range(37):
        name = string(stack[n*16])
        offset = stack[n*16+8] - 0x3000000
        require(offset == 0x1c8+4*n, f"SC8541 structure {n}")
        index[name] = ids[n]
    require(set(index) == {k for k in cells(parts["sc"]) if k.startswith('sc,sc8541,')},
            "SC8541 names")
    for prop, num, reg, lo, hi in [("tshut-dis",16,10,7,7),("tsbus-flt-dis",17,10,3,3),
                                  ("tsbat-flt-dis",18,10,2,2),("wd-timeout-dis",34,16,2,2),
                                  ("vbat-ovp",1,0,0,6),("ibat-ocp",5,2,0,6),
                                  ("vbus-ovp",11,6,0,6),("ibus-ocp",15,8,0,4),
                                  ("ibus-ucp-dis",8,5,7,7),("vbus-in-range-dis",9,5,2,2),
                                  ("vbus-pd-en",10,6,7,7),("vout-ovp-dis",38,18,7,7)]:
        require(index['sc,sc8541,'+prop] == num, f"SC8541 index {prop}")
        require(struct.unpack_from('<3I',img,0x1aa4990+20*num)==(reg,lo,hi), prop)
    for num, reg, bit in [(28,15,4),(41,23,6),(42,23,4),(43,23,3),(45,35,7)]:
        require(struct.unpack_from('<3I',img,0x1aa4990+20*num)==(reg,bit,bit), str(num))
    for pos, field in [(0xd7367c,28),(0xd736f4,41),(0xd73cd0,43),(0xd7338c,45),
                       (0xd737f8,15),(0xd738cc,11),(0xd73990,5),(0xd73a60,1)]:
        insn = w(pos)
        require(insn & 0xffc0001f == 0xf9400000 and
                ((insn >> 10) & 4095) == field+3, f"SC8541 field load {pos:#x}")
    require(struct.unpack_from("<10I",img,0x1aa5058)==(25,375,5,5,125,125,3125,9766,9766,5),
            "SC8541 ADC numerators")
    require(struct.unpack_from("<10I",img,0x1aa5080)==(10,100,1,1,100,100,1000,100000,100000,10),
            "SC8541 ADC denominators")
    require([w(0x1aa50c0+136*n) for n in range(5)]==list(range(0x18,0x1d)), "IRQ banks")
    print("SC8541: decoded 37 DT destinations, checked 17 control/status fields,"
          " ADC units and 5 interrupt banks. Actual hardware state unmeasured.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, nargs="?")
    args = parser.parse_args()
    parts = verify_dts()
    if args.image:
        verify_image(args.image, parts)
