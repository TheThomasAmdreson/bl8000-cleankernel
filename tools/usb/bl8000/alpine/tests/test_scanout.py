#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the BL8000 handoff and bandwidth policy against a simulated MMIO window."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
fb = here.parents[4] / "drivers/video/fbdev"
ovl = (fb / "bl8000-ovl.c").read_text()
qos = (fb / "bl8000-bandwidth.c").read_text()
panel = (fb / "bl8000-panel.h").read_text()
modes = (fb / "bl8000-panel.c").read_text()
source = (here / "scanout_io.c.in").read_text()


def section(text, start, end):
    return text[text.index(start):text.index(end, text.index(start))]


source = source.replace("/* MODES */",
                        section(panel, "struct bl8000_panel_mode {", "/* Logical levels") +
                        section(modes, "static const struct bl8000_panel_mode ls_modes[]",
                                "static const u8 common_page_1"))
source = source.replace("/* OVL */", section(ovl, "#define MMSYS_BASE", "static ssize_t cadence_show(")
                        + section(ovl, "static int __init inspect_planes(",
                                  "void __init bl8000_scanout_init("))
source = source.replace("/* BANDWIDTH */",
                        section(qos, "struct bl8000_votes {", "static ssize_t bandwidth_show("))
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'scanout'
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-x", "c", "-", "-o", str(exe)], text=True, input=source, check=True)
    subprocess.run([exe], check=True)
