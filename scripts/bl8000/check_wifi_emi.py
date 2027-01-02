#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Bench-only host fixture. No BL8000, firmware, kernel build or I/O driver."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def part(text, start, stop):
    a = text.index(start)
    return text[a:text.index(stop, a)]


def main():
    soc = ROOT / "drivers/soc/mediatek"
    emi = (soc / "mt6877-emi.c").read_text()
    wifi = (soc / "mt6877-wlan-emi.h").read_text()
    api = (ROOT / "include/linux/soc/mediatek/mt6877-emi.h").read_text()
    pieces = {
        "TYPES": part(api, "#define MT6877_WLAN_POOL_BYTES", "int mt6877_emi_bind_wlan(") +
                 part(emi, "#define EMI_MPU_SMC", "struct emi_policy {") +
                 part(emi, "static const u32 ap_apc[", "static const u32 emi_dump[") +
                 part(emi, "struct emi_observed {", "static u32 emi_read("),
        "POLICY": part(emi, "static int emi_set_region(", "static int emi_protect_share_locked(") +
                  part(emi, "static u32 emi_read(", "\n#endif") +
                  part(wifi, "static const u32 wlan_apc[", "static bool emi_wlan_exclusive(") +
                  part(wifi, "static bool emi_wlan_matches(", "\n#endif"),
    }
    source = (HERE / "wifi-emi-model.c.in").read_text()
    for name, fragment in pieces.items():
        marker = f"/* {name} */"
        if source.count(marker) != 1:
            raise ValueError(name)
        source = source.replace(marker, fragment)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "wifi-emi"
        cc = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cc + ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                             "-Wformat=2", "-x", "c", "-", "-o", str(exe)],
                       input=source, text=True, check=True)
        subprocess.run([exe], cwd=tmp, check=True, timeout=12)


if __name__ == "__main__":
    main()
