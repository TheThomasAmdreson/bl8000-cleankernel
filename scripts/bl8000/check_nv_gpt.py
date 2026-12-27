#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the actual BL8000 GPT parser against in-memory metadata on the build host."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
SRC = HERE.parents[1] / "drivers/scsi/ufs/bl8000-nv-lun.c"


def section(text, first, after):
    start = text.index(first)
    return text[start:text.index(after, start)]


def main():
    nv = SRC.read_text()
    code = (HERE / "nv-gpt-model.c.in").read_text()
    code = code.replace("/* CONSTANTS */",
                        section(nv, "#define BL_GPT_HEADER", "struct bl_nv_lun_private {") +
                        section(nv, "struct bl_nv_table {", "static DEFINE_MUTEX(bl_nv_mutex)"))
    code = code.replace("/* PARSER */", section(nv, "static int nv_protective_mbr(",
                                                "static void nv_free("))
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "gpt-check"
        cc = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cc + ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                             "-x", "c", "-", "-o", str(binary)],
                       input=code, text=True, check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
