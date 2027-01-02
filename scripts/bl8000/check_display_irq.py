#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Validate the BL8000 DSI0 frame IRQ with no hardware access."""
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
TREE = HERE.parents[1]
FB = TREE / "drivers/video/fbdev"


def require(cond, where):
    if not cond:
        raise ValueError("DSI0 frame IRQ: " + where)


def section(src, start, end):
    pos = src.index(start)
    return src[pos:src.index(end, pos)]


def stock(path):
    image = path.read_bytes()
    require(hashlib.sha256(image).hexdigest() ==
            "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35",
            "factory Image identity")

    def word(pos):
        return struct.unpack_from("<I", image, pos)[0]

    def pointer(pos):
        return struct.unpack_from("<Q", image, pos)[0] - 0xffffff8008080000

    def branch(pos, link):
        code = word(pos)
        require(code >> 26 == (0x25 if link else 5), f"branch at +{pos:x}")
        return pos + 4 * (((code & 0x3ffffff) ^ 0x2000000) - 0x2000000)

    entry = 0x1a0ce48
    require(image.startswith(b"mediatek,mt6877-dsi\0", entry + 64),
            "mtk_dsi_of_match")
    data = pointer(entry + 0xc0)
    require(data == 0x1a0d488 and pointer(data + 0x10) == 0x11eee48 and
            branch(pointer(data + 0x10), False) == 0x766088, "IRQ dispatch")
    # Matched SoC data, IRQ handler, separate video vs command enable,
    # frame clear mask, video branch and unrelated OVL opt predicate.
    ops = {
        0x75ca18: 0xf9406008, 0x75ca20: 0xf9057ec8,
        0x75cd34: 0xf9457ec8, 0x75cd3c: 0xf9400902,
        0x75951c: 0x7100081f, 0x75952c: 0x396a4268, 0x759530: 0x7200011f,
        0x76252c: 0x52800204, 0x762534: 0x91002102, 0x762538: 0x2a1f03e3,
        0x765614: 0x396a4268, 0x765618: 0x37000068, 0x76561c: 0x528a0088,
        0x765624: 0x528a0208, 0x76562c: 0xf9453669, 0x765634: 0x91002129,
        0x765638: 0xb9000128, 0x7660c8: 0xf9453668, 0x7660cc: 0x91003108,
        0x7660d0: 0xb9400108, 0x766160: 0x529ffbc8, 0x766164: 0x6a080295,
        0x766174: 0x2a3503e9, 0x766178: 0x91003108, 0x76617c: 0xb9000109,
        0x766180: 0x36600495, 0x766210: 0x377002b5, 0x766220: 0x37100655,
        0x76647c: 0x36200515, 0x7664fc: 0x360000c8, 0x766508: 0x34000068,
        0x71fb48: 0x52800381, 0x71fb58: 0x35000060,
    }
    for pos, opcode in ops.items():
        require(word(pos) == opcode, f"opcode +{pos:x}")
    require(branch(0x766510, True) == branch(0x71fb60, True) == 0x73ac94 and
            branch(0x73ace4, True) == 0x701984, "vblank calls")
    require(image.startswith(b"%s():dsi frame done\n\0", 0x183b077) and
            b"te_rdy irq" in image[0x1887f2a:0x1887f50], "DSI labels")
    require(word(0x1a0ee88) == 28 and
            image.startswith(b"MTK_DRM_OPT_COMMIT_NO_WAIT_VBLANK\0",
                             pointer(0x1a0ee90)), "OVL opt")
    print("Factory MT6877 DSI driver selection, enable, W0C, IRQ and DRM calls checked.")


def description():
    tree = (TREE / "Documentation/bl8000/factory.dts").read_text()
    block = section(tree, "dsi0: dsi@14013000 {", "ports {")
    require('compatible = "mediatek,dsi0", "mediatek,mt6877-dsi";' in block and
            'reg = <0x00 0x14013000 0x00 0x1000>;' in block and
            'interrupts = <0x00 0x139 0x04>;' in block and
            'compatible = "arm,gic-v3";' in tree, "DSI0 IRQ binding")
    names = re.findall(r'"([^"]+)"', section(tree, "helper-name =", ";"))
    values = [int(x, 16) for x in re.findall(r"0x[\da-f]+", section(tree, "helper-value = <", ">"))]
    require(len(names) == len(values) and values[names.index(
        "MTK_DRM_OPT_COMMIT_NO_WAIT_VBLANK")] == 1, "factory OVL policy")


def model():
    src = (FB / "bl8000-dsi.c").read_text()
    drv = (FB / "bl8000-dsi-irq.inc").read_text()
    hdr = (FB / "bl8000-panel.h").read_text()
    modes = (FB / "bl8000-panel.c").read_text()
    require('#include "bl8000-dsi-irq.inc"' in src and
            'sysfs_create_file(dir, &dsi_irq_attr.attr)' in src, "DSI integration")
    require("bl_irq_owns_link()" in section(src, "static int rate_execute(",
                                             "static ssize_t refresh_store(") and
            "bl_irq_owns_link()" in section(src, "int bl8000_dsi_retention(", "#endif"),
            "rate and retention exclusion")
    require("bl_irq_owns_link()" in section(src, 'static int bl8000_send_vm(',
                                             'static const struct bl8000_panel_ops'),
            'VM exclusion')
    require(re.findall(r'\bwritel\(([^;]+)\);', drv) ==
            ['(u32)~BL_DSI_FRAME, dsi + DSI_INTSTA', 'f->saved, enable',
             'mask, dsi + BL_DSI_INTEN'], 'IRQ register write targets')
    require(not re.search(r'\b(?:enable_irq_wake|irq_set_irq_wake|irq_set_status_flags|'
                          r'irq_modify_status|request_threaded_irq|IRQF_SHARED)\b', drv),
            "unowned IRQ or wake operation")
    parts = {
        "PANEL": section(hdr, "enum bl8000_panel_id {", "/* Logical levels") +
                 section(modes, "static const struct bl8000_panel_mode ls_modes[]",
                         "static const u8 common_page_1") +
                 section(modes, "static bool panel_known(", "/* A callback returning"),
        "LINK": section(src, "#define BL_DSI_BASE", "static int pin_field("),
        "SNAPSHOT": section(src, "static void capture_timing(", "/*\n * Image +75ec9c"),
        "RATE": section(src, "struct bl8000_refresh {", "static int rate_guard("),
        "FRAME": drv,
        "BLANK": section(src, "int bl8000_dsi_screen(", "static ssize_t panel_show("),
    }
    fixture = (HERE / "display-irq-model.c.in").read_text()
    for name, body in parts.items():
        mark = "/* " + name + " */"
        require(fixture.count(mark) == 1, "missing fixture " + name)
        fixture = fixture.replace(mark, body)
    with tempfile.TemporaryDirectory() as temp:
        target = Path(temp) / "irq-check"
        cmd = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cmd + ["-O2", "-std=gnu11", "-UNDEBUG", "-Wall", "-Wextra",
                              "-Wformat=2", "-Werror", "-Wno-unused-parameter",
                              "-x", "c", "-", "-o", str(target)],
                       input=fixture, text=True, check=True)
        subprocess.run([target], timeout=15, check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, help="optional factory ARM64 Image")
    args = parser.parse_args()
    if args.image:
        stock(args.image)
    description()
    model()
