#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""BL8000 main display timing, measured transitions and rollback. No phone I/O."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
tree = here.parents[4]
fb = tree / "drivers/video/fbdev"


def require(value, label):
    if not value:
        raise ValueError(label)


def extract(data, start, end):
    off = data.index(start)
    return data[off:data.index(end, off)]


def verify_stock(path):
    data = path.read_bytes()
    require(hashlib.sha256(data).hexdigest() ==
            "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35", "stock Image")

    def word(o):
        return struct.unpack_from("<I", data, o)[0]

    def label(o, term):
        require(term in data[o:o+100].split(b"\0")[0], f"Image string +{o:x}")

    def target(o, dest, link=True):
        v = word(o)
        require((v >> 26) == (0x25 if link else 5), f"branch opcode +{o:x}")
        off = o + 4 * (((v & 0x3ffffff) ^ 0x2000000) - 0x2000000)
        require(off == dest, f"branch target +{o:x}")

    # mtk_dsi_fps_change_index, mtk_dsi_io_cmd and mtk_ddp_write_relaxed.
    # Bits 2/1 would require a data-rate or horizontal change, respectively.
    for addr, opcode in {
        0x758d1c: 0xb9407d4b, 0x758d20: 0xb9407d2c, 0x758d24: 0xb940694a,
        0x758d28: 0xb9406929, 0x758d58: 0x6b0a013f, 0x758dac: 0xb912aa97,
        0x762bc4: 0x2951733a, 0x762c30: 0xb952aa99, 0x762ca0: 0x371010f9,
        0x762ca4: 0x37085cf9, 0x762ca8: 0x36006eb9, 0x762cd0: 0xb9480e81,
        0x762cdc: 0xb9480e81, 0x762cf8: 0x4b1a0397, 0x762d08: 0xb9405d08,
        0x762d3c: 0xb90abe77, 0x762d7c: 0x52800502, 0x762d84: 0x2a1703e1,
        0x73baa8: 0x90008178, 0x73bacc: 0x91125f18, 0x73bc4c: 0xaa1803e2,
        0x73bca4: 0xb907e100, 0x725d00: 0x37180554, 0x725d04: 0x37200794,
        0x766180: 0x36600495, 0x766210: 0x377002b5,
    }.items():
        require(word(addr) == opcode, f"unexpected Image instruction +{addr:x}")
    target(0x762cd4, 0x652810)
    target(0x762ce0, 0x653038)
    target(0x762d8c, 0x75289c)
    target(0x762d90, 0x763a7c, False)
    target(0x7528c0, 0x651d58)
    target(0x72697c, 0x723400)
    require(0x73baec + data[0x1a084ae + 11] * 4 == 0x73bc40, "event dispatch")
    require(0x7e0 + 11 * 4 == ((word(0x762cd0) >> 10) & 0xfff) * 4, "event offset")
    label(0x1767497, b"disp_dsi0_sof%d")
    label(0x18e74e2, b"DSI_VFP")
    label(0x18e75d0, b"change VFP")
    label(0x17ec961, b"abnormal!")
    label(0x17b4f14, b"underflow!")
    label(0x181465b, b"buffer underrun")
    label(0x18d472c, b"input relay unfinish")
    rows = (fb / "bl8000-panel.c").read_text()
    for ident, start, ext, pclk, hfp in (
            ("ls", 0x1d18290, (0x1d169b0, 0x1d17270, 0x1d17a80), 339927, 22),
            ("dj", 0x1d19f00, (0x1d18620, 0x1d18ee0, 0x1d196f0), 341644, 18)):
        table = extract(rows, f"{ident}_modes[] = {{", "};").splitlines()[1:]
        require(len(table) == 3, "mode count")
        for i, (hz, porch) in enumerate(((120, 40), (90, 889), (60, 2584))):
            m = start + i * 0xf0
            e = ext[i]
            h = struct.unpack_from("<5I", data, m+0x58)
            v = struct.unpack_from("<4I", data, m+0x70)
            require(h == (pclk, 1080, 1080+hfp, 1084+hfp, 1084+2*hfp), "horizontal")
            require(v == (2460, 2460+porch, 2462+porch, 2500+porch), "vertical")
            require(word(m+0xd4) == hz, "nominal rate")
            require(word(e+4) == 876 and not word(e+0x48) and not word(e+0x5c)
                    and not word(e+0x80) and word(e+0x74) == 120, "panel extensions")
            decoded = tuple(int(n) for n in re.findall(r"\d+", table[i]))
            require(decoded == (pclk,1080,hfp,4,hfp,2460,porch,2,38,876,hz), "C timings")
    for name in ("Documentation/bl8000/factory.dts",
                 "arch/arm64/boot/dts/mediatek/bl8000/mt6877-bl8000-lk.dts"):
        dt = (tree / name).read_text()
        labels = re.findall(r'"([^"]+)"', extract(dt, "gce-event-names =", ";"))
        pins = re.findall(r"0x[0-9a-f]+", extract(dt, "gce-events =", ";"))
        require(int(pins[labels.index("disp_dsi0_sof0")*2+1],16) == 0x18e, "DSI0 SOF")
    # The same one-hot level must satisfy display VCORE and HRT DDR.
    # Regenerate all thirty pairs from the two instruction sequences.
    tool = tree / "scripts/bl8000/dvfsrc_tables.py"
    table = tree / "drivers/soc/mediatek/mt6877-dvfsrc/tables.h"
    decoded = subprocess.check_output([sys.executable, "-B", tool, path])
    require(decoded == table.read_bytes(), "DVFSRC VCORE and DDR mappings")
    print("Image: six modes, VFP-only branch, SOF event, IRQ definitions and DVFSRC tables verified.")


def check_model():
    panel = (fb / "bl8000-panel.c").read_text()
    header = (fb / "bl8000-panel.h").read_text()
    dsi = (fb / "bl8000-dsi.c").read_text()
    owner = (fb / "bl8000-lk.c").read_text()
    kms = (tree / "drivers/gpu/drm/bl8000-kms.c").read_text()
    light = (tree / "drivers/video/backlight/bl8000.c").read_text()
    controls = extract(dsi, "struct bl8000_refresh {", "static struct kobj_attribute refresh_attr")
    # The IRQ implementation has a separate model. Exercise the ownership
    # checks here, plus the complete GCE rate transaction and recovery.
    require(controls.count('#include "bl8000-vfp.inc"') == 1 and
            controls.count('#include "bl8000-dsi-irq.inc"') == 1, "native DSI hooks")
    controls = controls.replace('#include "bl8000-vfp.inc"', (fb / "bl8000-vfp.inc").read_text())
    controls = controls.replace('#include "bl8000-dsi-irq.inc"', '')
    require(re.findall(r"\b(?:write[blwq]|iowrite\w+|regmap_write)\s*\(([^;]*)\);",
                       controls) == ["next->vfp, l->dsi + DSI_VFP"], "write whitelist")
    require("bl8000_rate_planes_begin" in controls and "bl8000_rate_bandwidth" in controls,
            "timing prerequisites")
    parts = {
        "MODES": extract(header, "enum bl8000_panel_id {", "/* Logical levels") +
                 extract(panel, "static const struct bl8000_panel_mode ls_modes[]",
                         "static const u8 common_page_1") +
                 extract(panel, "static bool panel_known(", "/* A callback returning"),
        "DSI": extract(dsi, "#define DSI_START", "struct bl8000_scan {"),
        "MODE": extract(dsi, "int bl8000_display_mode(", "#endif"),
        "LIGHT": extract(light, "static DEFINE_MUTEX(light_lock)", "static int bl8000_update_status"),
        "CONSOLE": extract(owner, "int bl8000_console_begin(", "static enum bl8000_panel_id"),
        "KMS": extract(kms, "static DEFINE_MUTEX(bl_access)", "static void bl_buffer_free("),
        "CONTROLS": controls,
    }
    fixture = (here / "rate_io.c.in").read_text()
    for key, text in parts.items():
        pattern = "/* " + key + " */"
        require(fixture.count(pattern) == 1, "fixture " + key)
        fixture = fixture.replace(pattern, text)
    with tempfile.TemporaryDirectory() as temp:
        binary = Path(temp) / "rate"
        cmd = shlex.split(os.environ.get("HOSTCC","cc"))
        cmd += ["-std=gnu11","-O2","-Wall","-Wextra","-Wformat=2","-Werror",
                "-Wno-unused-parameter","-x","c","-","-o",str(binary)]
        subprocess.run(cmd, text=True, input=fixture, check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, help="optional uncompressed BL8000 factory Image")
    args = parser.parse_args()
    if args.image:
        verify_stock(args.image)
    check_model()
