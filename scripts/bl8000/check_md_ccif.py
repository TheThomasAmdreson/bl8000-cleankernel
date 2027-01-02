#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline Arch bench. Exercise MD1 handshake decisions and IRQ ownership in memory."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
DRIVER = HERE.parents[1] / "drivers/misc/mediatek/eccci"


def part(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a)]


def main():
    fsm = (DRIVER / "fsm/ccci_fsm.c").read_text()
    hif = (DRIVER / "hif/ccci_hif.c").read_text()
    parts = {
        "TRACE": part(fsm, "static struct {\n\tbool hs1;", "static atomic_t stop_reason"),
        "DEADLINE": part(fsm, "static bool phase_expired(", "int bl8000_md_start_permit("),
        "CONTROL": part(fsm, "static const unsigned int early_requests[]", "int bl8000_md_service("),
        "WAKE": part(hif, "static int release_wake_line(", "int bl_hif_clocks("),
    }
    source = (HERE / "md-ccif-model.c.in").read_text()
    for key, code in parts.items():
        marker = "/* " + key + " */"
        if source.count(marker) != 1:
            raise ValueError(marker)
        source = source.replace(marker, code)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "ccif-policy"
        cmd = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cmd + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2",
                              "-x", "c", "-", "-o", str(exe)],
                       input=source, text=True, check=True)
        subprocess.run([exe], cwd=tmp, timeout=12, check=True)


if __name__ == "__main__":
    main()
