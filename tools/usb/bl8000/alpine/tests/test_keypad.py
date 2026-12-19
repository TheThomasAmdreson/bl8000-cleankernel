#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the actual KPD mapping and scan code against the decoded board map."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
tree = here.parents[4]
driver = (tree / "drivers/input/keyboard/mt6877-kpd.c").read_text()
dts = (tree / "Documentation/bl8000/factory.dts").read_text()
dtso = (tree / "arch/arm64/boot/dts/mediatek/bl8000/mt6877-bl8000-board.dtso").read_text()


def read_map(source):
    text = re.search(r"mediatek,kpd-hw-init-map\s*=\s*<([^>]+)>", source)
    return [int(word, 0) for word in text[1].split()]


keys = read_map(dts)
if keys != read_map(dtso) or keys != [115, 114] + [0] * 70:
    raise RuntimeError("BL8000 keypad wiring differs from factory map")
section = driver[driver.index("#define KPD_MEM("):driver.index("static irqreturn_t")]
source = (here / "keypad_io.c.in").read_text()
source = source.replace("/* MAPPING */", ", ".join(map(str, keys)))
source = source.replace("/* DRIVER */", section)
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "keypad"
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-x", "c", "-", "-o", str(path)], text=True,
                   input=source, check=True)
    subprocess.run([path], check=True)
