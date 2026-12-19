#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-side control-flow checks on the actual driver, using fake I/O."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
src = here.parents[4] / "drivers/soc/mediatek/mt6877-scp"
dvfs = (src / "dvfs.c").read_text()
header = (src / "scp.h").read_text()
defines = re.findall(r"^#define SCP_(?:OPP_COUNT|CORE_(?:CURRENT|EXPECTED)|CFG_SPM_OPP)\s+\S+",
                     header, re.M)
if len(defines) != 4:
    raise RuntimeError("review SCP constants")
constants = dvfs[dvfs.index("#define SCP_BOOT_FEATURE"):dvfs.index("/*\n * +1be5d04")]
functions = dvfs[dvfs.index("static int scp_check_gear"):]
source = (here / "scp_io.c.in").read_text().replace("/* DRIVER */", constants + functions)
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "scp"
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-x", "c", "-", "-o", str(path)], check=True,
                   text=True, input="\n".join(defines) + "\n" + source)
    subprocess.run([path], check=True)
