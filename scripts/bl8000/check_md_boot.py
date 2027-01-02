#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the real MD1 return decoder with an inert SMCCC provider."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
PLATFORM = HERE.parents[1] / "drivers/misc/mediatek/eccci/mt6853"


def main():
    source = (PLATFORM / "md_sys1_platform.c").read_text()
    part = source[source.index("static int md1_power_call("):
                  source.index("static int flight_mode_set_by_atf(")]
    api = (PLATFORM / "modem_secure_base.h").read_text()
    ids = api[api.index("enum CCCI_SECURE_REQ_ID"):api.index("#endif", api.index("enum MD_POWER_CONFIG_ID"))]
    code = (HERE / "md-boot-model.c.in").read_text()
    for marker, text in (("/* IDs */", ids), ("/* DECODER */", part)):
        if code.count(marker) != 1:
            raise ValueError(marker)
        code = code.replace(marker, text)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "md-boot"
        cc = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cc + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2",
                             "-x", "c", "-", "-o", str(exe)],
                       input=code, text=True, check=True)
        subprocess.run([exe], cwd=tmp, timeout=10, check=True)


if __name__ == "__main__":
    main()
