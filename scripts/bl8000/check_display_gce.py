#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline BL8000 GCE tests. No hardware, DMA, IRQ, or execution of factory code."""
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
DRIVER = ROOT / "drivers/video/fbdev"
IMAGE_SHA = "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35"


def require(ok, label):
    if not ok:
        raise ValueError("GCE verification failed: " + label)


def section(text, start, end):
    begin = text.index(start)
    return text[begin:text.index(end, begin)]


def device_tree(text):
    def numbers(block, prop):
        data = re.search(r"^\s*" + re.escape(prop) + r"\s*=\s*<([^>]+)>;", block, re.M)
        require(data, prop)
        return [int(x, 0) for x in data.group(1).split()]

    def strings(block, prop):
        data = re.search(r"^\s*" + re.escape(prop) + r"\s*=\s*([^;]+);", block, re.M)
        require(data, prop)
        return re.findall('"([^"]+)"', data.group(1))

    ctrl = section(text, "gce_mbox@10228000 {", "};")
    client = section(text, "dispsys_config@14000000 {", "};")
    ovl = section(text, "disp_ovl0_2l@14006000 {", "};")
    dsi = section(text, "dsi@14013000 {", "};")
    hub, = numbers(ctrl, "phandle")
    require(strings(ctrl, "compatible") == ["mediatek,mt6877-gce"] and
            numbers(ctrl, "reg") == [0, 0x10228000, 0, 0x4000] and
            numbers(ctrl, "interrupts") == [0, 247, 4, 0, 248, 4] and
            "iommus" not in ctrl, "controller and SPI")
    require(numbers(ctrl, "clocks") == [0x45, 5, 0x45, 19] and
            strings(ctrl, "clock-names") == ["gce", "gce-timer"], "clock list")
    require(numbers(client, "mediatek,mailbox-gce") == [hub] and
            strings(client, "gce-client-names")[0] == "CLIENT_CFG0" and
            numbers(client, "mboxes")[:4] == [hub, 0, 0, 4] and
            numbers(client, "gce-subsys")[:3] == [hub, 0x14000000, 1], "display client")
    clients = strings(client, "gce-client-names")
    require(len(clients) == 6 and clients.index("CLIENT_DSI_CFG0") == 5 and
            numbers(client, "mboxes")[20:] == [hub, 6, 0, 3], "VFP client, thread and priority")
    require(strings(dsi, "compatible") == ["mediatek,dsi0", "mediatek,mt6877-dsi"] and
            numbers(dsi, "reg") == [0, 0x14013000, 0, 0x1000] and
            "gce-subsys" not in dsi, "DSI0 full-address command descriptor")
    events = strings(client, "gce-event-names")
    ids = numbers(client, "gce-events")
    require(len(ids) == 24 and len(events) == 12 and len(set(events)) == 12, "event count")
    for idx, name, event in ((4, "disp_dsi0_eof", 0x19a), (11, "disp_dsi0_sof0", 0x18e)):
        require(events[idx] == name and ids[idx*2:idx*2+2] == [hub, event], name)
    require("mediatek,mt6877-disp-ovl" in strings(ovl, "compatible") and
            numbers(ovl, "reg") == [0, 0x14006000, 0, 0x1000] and
            "gce-subsys" not in ovl, "OVL0_2L")
    return True


def compare_image(path):
    require(path.is_file() and path.stat().st_size == 32860160, "factory size")
    raw = path.read_bytes()
    require(hashlib.sha256(raw).hexdigest() == IMAGE_SHA, "factory SHA-256")

    def word(off):
        return struct.unpack_from("<I", raw, off)[0]

    def dest(off):
        value = word(off)
        require(value >> 26 == 0x25, "AArch64 BL")
        return off + 4 * (((value & 0x3ffffff) ^ 0x2000000) - 0x2000000)

    # Follow the exact OF matches in the raw Linux Image.
    for name, entry, desc in ((b"mediatek,mt6877-gce", 0x1a44730, 0x1aaf438),
                              (b"mediatek,mt6877-disp-ovl", 0x1a063d8, 0x1a06868)):
        require(raw.startswith(name + b"\0", entry) and
                struct.unpack_from("<Q", raw, entry + 128)[0] == 0xffffff8008080000 + desc,
                "OF driver data")
    require(word(0x1aaf438) == 24 and raw[0x1aaf43c] == 3 and
            word(0x1a06868) == 0xf40, "threads, address shift and OVL selector")
    require(dest(0x71f3d0) == 0x752f04 and dest(0x753088) == 0x650444 and
            raw.startswith(b"gce-subsys\0", 0x1872f0b), "OVL component descriptor")
    require(dest(0x7210b8) == 0x651d58, "OVL L0_CON via CMDQ")
    require(dest(0x7228e4) == 0x651d58 and dest(0x651e00) == 0x651ab8 and
            all(dest(a) == 0x65141c for a in
                (0x651b00, 0x651b70, 0x652854, 0x6528a8, 0x65307c, 0x653234, 0x653270)),
            "packet helper calls")
    require([0x73baec + 4*raw[0x1a084ae+i] for i in (0, 11)] == [0x73baec, 0x73bc40]
            and raw.startswith(b"disp_%s_eof\0", 0x176748b)
            and raw.startswith(b"disp_dsi0_sof%d\0", 0x1767497), "display event selection")
    # CRTC +7a0 is not the ordinal of CLIENT_DSI_CFG0 in the DT.
    # Find the symbolically indexed client via the separate Image table.
    byte_offset = ((word(0x762bb0) >> 10) & 0xfff) * 8
    require(byte_offset == 0x7a0 and ((word(0x73ba20) >> 10) & 0xfff) * 8 == 0x780,
            "CRTC client field")
    slot = 0x1a088d8 + byte_offset - 0x780
    name, = struct.unpack_from("<Q", raw, slot)
    require(raw.startswith(b"CLIENT_DSI_CFG\0", name - 0xffffff8008080000)
            and raw.startswith(b"%s%d\0", 0x18bc981)
            and raw.startswith(b"gce-client-names\0", 0x19203fa), "DSI client name")
    require(dest(0x73b9f0) == 0xdf3bb8 and dest(0x73ba10) == 0x65054c and
            dest(0x75cc74) == 0x752f04 and dest(0x762c9c) == 0x73002c and
            dest(0x762cd4) == 0x652810 and dest(0x762ce0) == 0x653038 and
            dest(0x762d8c) == 0x75289c and dest(0x7528c0) == 0x651d58 and
            dest(0x763aa0) == 0x655014, "VFP client, wait-no-clear, write and submit")
    for off, expected in (
            (0x73b97c, 0xb000967c), (0x73b994, 0x9123639c), (0x73b9ac, 0xf87b6b99),
            (0x73ba20, 0xf903c100), (0x73ba28, 0x9100237b), (0x75cc60, 0xf94186a1),
            (0x762bb0, 0xf943d297), (0x762c98, 0xaa1703e2), (0x762cd0, 0xb9480e81),
            (0x762cdc, 0xb9480e81), (0x762cf8, 0x4b1a0397), (0x762d3c, 0xb90abe77),
            (0x762d7c, 0x52800502), (0x762d84, 0x2a1703e1), (0x7528ac, 0xf9402c01),
            (0x7528b0, 0x12800004), (0x7528b4, 0x8b224122), (0xe1dbe0, 0xb940142a),
            (0xe1dbe4, 0xb900992a), (0xe1e7f0, 0xb9409a88), (0xe1e7f8, 0x12000908),
            (0xe1e7fc, 0x91010129), (0xe1e800, 0xb9000128),
            # Opaque linear XR24 disables per-pixel alpha in L0_CON.
            (0x720bb0, 0x39439268), (0x720bbc, 0x7103fd1f), (0x720be8, 0x528a4b0a),
            (0x720c0c, 0x72a6864a), (0x720c18, 0x2a1f03e9), (0x720c9c, 0x528a4b0b),
            (0x720ca0, 0x72a6864b), (0x720cac, 0xf240015f), (0x720cb8, 0x5284000b),
            (0x720cbc, 0x1a8a016a), (0x720efc, 0x33185d28), (0x720f0c, 0x2a0a0108),
            (0x7210a4, 0x1100c2e9), (0x7210ac, 0x12800004), (0x7210b4, 0x2a1b03e3),
            (0x71f3b8, 0xf94186e1), (0x753090, 0xf9002e60), (0x6504d4, 0x39040275),
            (0x651d7c, 0x39440028), (0x651d80, 0xb4000388), (0x6514a0, 0xaa0cdd4a),
            (0x6514a4, 0xaa08e148), (0x651ad8, 0xd350fc21), (0x651adc, 0xd360fea2),
            (0x651ae0, 0x52801408), (0x651ae4, 0x52800027), (0x651ae8, 0x2a1f03e3),
            (0x651aec, 0x2a1f03e4), (0x651af0, 0x2a1f03e5), (0x651af4, 0x2a1f03e6),
            (0x651b48, 0x52801208), (0x651b4c, 0x321f02a3), (0x651b5c, 0x2a1f03e4),
            (0x651b68, 0x2a1f03e7), (0x652834, 0x52800408), (0x652838, 0x52900002),
            (0x65288c, 0x52900021), (0x652890, 0x52900002), (0x653060, 0x52900021),
            (0x65320c, 0x52800808), (0x653244, 0x52800109), (0x653254, 0x52800208),
            (0x7308ec, 0xb947e260), (0x73bca4, 0xb907e100), (0xe1ce74, 0x39401003),
            (0xe1d348, 0x52802019), (0xe1d3e0, 0x91020339), (0xe1e814, 0xb946712b),
            (0xe1e824, 0x9acb2508), (0xe1e840, 0x9ac92508), (0xe1e854, 0x52800269),
            (0xe1e86c, 0x52800029), (0xe1ad48, 0x2a3603e9), (0xe190d8, 0xb9000109),
            (0xe1ac60, 0x37080169), (0xe1c324, 0xb9000128)):
        require(word(off) == expected, f"Image +{off:#x}")
    print("GCE Image: MT6877 descriptors, OVL0_2L, DSI0 VFP client, event selection, packet, IRQ and thread instructions match.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, help="optional BL8000 raw vendor.Image")
    opts = parser.parse_args()
    for fn in ("Documentation/bl8000/factory.dts",
               "arch/arm64/boot/dts/mediatek/bl8000/mt6877-bl8000-lk.dts"):
        data = (ROOT / fn).read_text()
        device_tree(data)
        for token in ("CLIENT_CFG0", "CLIENT_DSI_CFG0", "disp_dsi0_sof0", "disp_dsi0_eof",
                      "gce-timer", "mediatek,mt6877-dsi"):
            try:
                device_tree(data.replace(token, "unexpected"))
            except ValueError:
                continue
            raise ValueError("unexpected DT acceptance: " + token)
    if opts.image:
        compare_image(opts.image)

    code = (DRIVER / "bl8000-gce.c").read_text()
    native = (ROOT / "include/linux/soc/mediatek/bl8000-native.h").read_text()
    model = (HERE / "display-gce-model.c.in").read_text()
    pieces = {
        "NATIVE_CONSTANTS": section(native, "#define BL_NATIVE_WIDTH", "struct bl8000_native_pool"),
        "STATE": section(code, "#define GCE_BASE", "static bool gce_regs("),
        "DRIVER": section(code, "static int gce_clock_on(", "/* Let the platform bus"),
    }
    for k, part in pieces.items():
        tag = "/* " + k + " */"
        require(model.count(tag) == 1, k)
        model = model.replace(tag, part)
    with tempfile.TemporaryDirectory(prefix="gce-host-") as d:
        out = Path(d) / "gce"
        cc = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cc + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wformat=2", "-O2",
                             "-I", str(DRIVER), "-x", "c", "-", "-o", str(out)],
                       input=model, text=True, check=True)
        subprocess.run([out], timeout=30, check=True)


if __name__ == "__main__":
    main()
