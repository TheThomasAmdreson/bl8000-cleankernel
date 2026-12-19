#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host checks on extracted C functions. No target execution or memory mapping."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
src = here.parents[4]
fb = src / 'drivers/video/fbdev'
bl = (src / 'drivers/video/backlight/bl8000.c').read_text()
layout = (fb / 'bl8000-layout.h').read_text()
driver = (fb / 'bl8000-lk.c').read_text()
panel = (fb / 'bl8000-panel.h')
enums = ''
if panel.exists():
    enums = panel.read_text()
    enums = enums[enums.index('enum bl8000_panel_id {'):].split('};', 1)[0] + '};\n'
layout = '\n'.join(line for line in layout.splitlines() if not line.startswith('#include '))
width = bl[bl.index('static u32 bl8000_width('):bl.index('static int bl8000_level(')]
copy = driver[driver.index('static void bl8000_copy_rows('):driver.index('static void bl8000_copy(')]
source = (here / 'display_io.c.in').read_text()
source = source.replace('/* LAYOUT */', enums + layout)
source = source.replace('/* WIDTH */', width).replace('/* COPY */', copy)

with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'display'
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-I", str(here.parent), "-x", "c", "-", "-o", str(exe)],
                   text=True, input=source, check=True)
    subprocess.run([exe], check=True)
