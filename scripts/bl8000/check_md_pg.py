#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Bench PC only. Use the real MD1 observation and unwind with fake providers."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
MT = ROOT / "drivers/misc/mediatek/eccci/mt6853"
CLOCK = ROOT / "drivers/clk/mediatek"


def main():
    driver = (MT / "md_sys1_platform.c").read_text()

    def section(start, stop):
        a = driver.index(start)
        return driver[a:driver.index(stop, a)]

    code = (section("struct md1_power_trace {", "struct mt6877_md_power {") +
            section("struct mt6877_md_power {", "static struct mt6877_md_power *md1_context") +
            section("static int md1_confirm_pg(", "/* Read only the AP power") +
            section("static int md1_drop_gate(", "/* +91fb50"))
    # No generated kernel headers. Only the test's stub types are visible.
    header = (ROOT / "include/linux/soc/mediatek/mt6877-md-power.h").read_text()
    types = header[header.index("struct mt6877_md1_pg_sample {"):
                   header.index("int mt6877_md1_pg_read(")]
    source = (HERE / "md-pg-model.c.in").read_text()
    for key, value in (("/* SAMPLE */", types), ("/* POLICY */", code)):
        if source.count(key) != 1:
            raise ValueError(key)
        source = source.replace(key, value)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "md-pg"
        cc = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cc + ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                             "-I", str(MT), "-I", str(CLOCK), "-x", "c", "-", "-o", str(exe)],
                       input=source, text=True, check=True)
        subprocess.run([exe], check=True, timeout=12)


if __name__ == "__main__":
    main()
