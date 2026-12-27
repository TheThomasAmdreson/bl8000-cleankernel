#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Optional host fixture for the BL8000 GPU's regulator handoff. No device I/O."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
SRC = HERE.parents[1] / "drivers/gpu/mediatek/bl8000"


def part(text, a, b):
    i = text.index(a)
    return text[i:text.index(b, i)]


def main():
    hw = (SRC / "bl-gpu.h").read_text()
    supply = (SRC / "supply.c").read_text()
    defs = part(hw, "#define BL_GPU_FLOOR_IDX", "int bl_gpu_policy_init(")
    defs += (SRC / "opp.h").read_text()
    code = part(supply, "static int bl_uV(", "static int bl_one_voltage(")
    code += part(supply, "static int bl_pair_observe(", "/* The floor may be")
    text = (HERE / "gpu-handoff-model.c.in").read_text()
    text = text.replace("/* TYPES */", defs).replace("/* SUPPLIES */", code)
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "check-pair"
        cc = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cc + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2",
                             "-Wno-unused-parameter", "-x", "c", "-", "-o", str(binary)],
                       input=text, text=True, check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
