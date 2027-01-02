#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline BL8000 display comparisons. The two supplied inputs are read only."""
import argparse
import gzip
import hashlib
from pathlib import Path
import re
import stat
import struct

TREE = Path(__file__).resolve().parents[2]
IMAGE = "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35"
LK = "dedaa4eb4057930e494572cde3dc46a7b1e72931bf06ec502f4911804c30e1bc"
CORE = "be91c7c1827e84b7937f0c1d6e92786cb7a068bc72d13e605e532d801f486564"


def check(ok, label):
    if not ok:
        raise ValueError("display evidence mismatch: " + label)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def stock(path, size, expected):
    st = path.lstat()
    check(stat.S_ISREG(st.st_mode) and st.st_size == size, path.name)
    data = path.read_bytes()
    check(len(data) == size and digest(data) == expected, path.name)
    return data


def word(b, pos):
    return struct.unpack_from("<I", b, pos)[0]


def call(b, pos, target):
    inst = word(b, pos)
    delta = ((inst & 0x3ffffff) ^ 0x2000000) - 0x2000000
    check(inst >> 26 == 37 and pos + 4 * delta == target, "BL at %#x" % pos)


def node(dts, label):
    match = re.search(r"^\s*(?:\w+: )?" + re.escape(label) +
                      r" \{\n(.*?)^\s*\};", dts, re.M | re.S)
    check(match, label)
    return match.group(1)


def words(body, field):
    match = re.search(r"^\s*" + re.escape(field) + r" = <([^>]+)>;", body, re.M)
    check(match, field)
    return [int(x, 0) for x in match[1].split()]


def strings(body, field):
    match = re.search(r"^\s*" + re.escape(field) + r" = (.*?);", body, re.M)
    check(match, field)
    return re.findall(r'"([^"]*)"', match[1])


def dt():
    data = (TREE / "Documentation/bl8000/factory.dts").read_bytes()
    check(digest(data) == "46e96ab304e16218600453869e56c1eb574ee18db048c58bd3c5012d0a604858",
          "factory DTS")
    d = data.decode()
    dis = node(d, "dispsys_config@14000000")
    helpers = dict(zip(strings(dis, "helper-name"), words(dis, "helper-value")))
    for opt in ("USE_CMDQ", "USE_M4U", "COMMIT_NO_WAIT_VBLANK"):
        check(helpers.get("MTK_DRM_OPT_" + opt) == 1, opt)
    larb = node(d, "smi_larb1@14004000")
    m4u = node(d, "m4u@14016000")
    ovl = node(d, "disp_ovl0_2l@14006000")
    check(words(larb, "mediatek,larb-id") == [1] and
          words(larb, "phandle") == words(ovl, "mediatek,larb") == [0x7f], "LARB1")
    check(words(m4u, "phandle") == [0x7e] and words(m4u, "mediatek,larbs")[1] == 0x7f and
          words(ovl, "iommus") == [0x7e, 33, 0x7e, 32], "OVL0_2L ports")
    gce = node(d, "gce_mbox@10228000")
    check(words(gce, "reg") == [0, 0x10228000, 0, 0x4000], "GCE range")
    handle, = words(gce, "phandle")
    evt = words(dis, "gce-events")
    check(handle == 0x76 and all(x == handle for x in evt[::2]), "GCE owner")
    ids = dict(zip(strings(dis, "gce-event-names"), evt[1::2]))
    check(ids["disp_dsi0_sof0"] == 0x18e and ids["disp_dsi0_eof"] == 0x19a, "DSI events")
    check(strings(dis, "gce-client-names")[0] == "CLIENT_CFG0" and
          words(dis, "mboxes")[:4] == [handle, 0, 0, 4], "CFG0")
    check(words(node(d, "dsi@14013000"), "interrupts") == [0, 313, 4], "DSI0 IRQ")
    print("DT: primary OVL, LARB1, two M4U ports, DSI0 IRQ and display GCE verified")


def image(b):
    start = b.index(b"IKCFG_ST") + 8
    end = b.index(b"IKCFG_ED", start)
    config = gzip.decompress(b[start:end])
    check(digest(config) == "4c767b981a6e8a4ec212a66ada3045b72b15e020f9d8f4c5ba43952783e3851d",
          "stock IKCONFIG")
    for key in ("DRM_MEDIATEK", "MTK_IOMMU_V2", "MTK_CMDQ_MBOX_EXT",
                "MTK_PSEUDO_M4U", "MTK_SMI_EXT"):
        check(("CONFIG_" + key + "=y").encode() in config.splitlines(), key)
    check(b.startswith(b"iommus\0", 0x18d37fd) and
          [word(b, p) for p in (0x75343c, 0x75345c, 0x753460, 0x753464, 0x75346c)] ==
          [0x12001108, 0x52800023, 0x52800024, 0x531e7508, 0x910e0102], "LARB enable")
    for offset in (0x753478, 0x7228e4, 0x722904):
        call(b, offset, 0x651d58)
    check(word(b, 0x1a06868) == 0xf40 and word(b, 0x7228f8) == 0x913f0102,
          "MT6877 OVL address and compression control")
    check(word(b, 0x1a0ee88) == 28 and
          b.startswith(b"MTK_DRM_OPT_COMMIT_NO_WAIT_VBLANK\0", 0x190d9dc), "OVL IRQ gate")
    check(word(b, 0x765624) == 0x528a0208 and b.startswith(b"%s():dsi frame done\n\0", 0x183b077),
          "DSI video IRQ path")
    call(b, 0x766510, 0x73ac94)
    call(b, 0x73ace4, 0x701984)
    print("Image: config, OVL, LARB and DSI0 frame IRQ to DRM checked")


def lk(data):
    core = data[512:512 + 1416376]
    check(digest(core) == CORE, "LK Thumb payload")
    for begin, end, stamp in (
            (0x17ff4, 0x18066, "7857aa4add90466c306faed9ee28f58a6244c19bfb4c1878f0ae3f8e001826ff"),
            (0x94a4, 0x95c8, "edf2ad12cf4be92b778f8161d4f8099abeeaf390ff3095176093ea016bfebf8d"),
            (0x9a32, 0x9af0, "c7e38e6164185732b73bd9fd12b58d6efcc9d2d4a7e0463a781e79057b454546"),
            (0x4ee4, 0x4fc8, "588967cdb2256e813e46e6f7cba09e978e466f065dbd7a25cfb7d889af29483b")):
        check(digest(core[begin:end]) == stamp, "LK block %#x" % begin)
    print("LK: exact boot tag, three-slot calculation and overlay setup blocks matched")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--lk", type=Path, required=True)
    args = parser.parse_args()
    try:
        dt()
        image(stock(args.image, 32860160, IMAGE))
        lk(stock(args.lk, 2097152, LK))
    except (OSError, KeyError, ValueError, struct.error) as exc:
        parser.error(str(exc))
    print("Static comparison only. No live address, frame or interrupt was observed.")


if __name__ == "__main__":
    main()
