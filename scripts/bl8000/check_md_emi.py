#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Bench-only check of MD1 policy functions. No device or firmware I/O."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def part(source, start, stop):
    a = source.index(start)
    return source[a:source.index(stop, a)]


def main():
    md = ROOT / "drivers/misc/mediatek/ccci_util"
    lk = (md / "bl8000-lk.c").read_text()
    emi = (ROOT / "drivers/soc/mediatek/mt6877-emi.c").read_text()
    header = (ROOT / "include/linux/soc/mediatek/mt6877-emi.h").read_text()
    defs = (md / "ccci_util_lib_main.h").read_text()
    code = (
        part(header, "struct mt6877_md_emi_rule {", "#if defined(CONFIG_MEDIATEK_EMI)") +
        part(defs, "struct _free_padding_block {", "#define MAX_MD_NUM_AT_LK") +
        part(lk, "struct lk_bank {", "static struct lk_md lk ") +
        "static struct lk_md lk;\n" +
        part(lk, "static bool __init eea_slot_args(", "bool bl8000_lk_eea_pack(") +
        part(lk, "static int md_dma_verdict(", "static int md_check_bank(") +
        part(lk, "static int ccif_probe_result(", "int bl8000_lk_ccif_probe_check(") +
        part(lk, "static int __init reject(", "static bool __init separate(") +
        part(lk, "static bool __init owned_interval(", "static int __init check_slots(") +
        part(lk, "static bool __init md_rule_owned(", "static int __init check_nc(") +
        part(emi, "static const u32 ap_apc[", "static const u32 emi_dump[") +
        part(emi, "struct emi_observed {", "static u32 emi_read(") +
        part(emi, "static bool emi_md_absolute(", "static int emi_md_policy(") +
        part(emi, "static int emi_md_policy(", "/* Process context only. Check both")
    )
    source = (HERE / "md-emi-model.c.in").read_text().replace("/* POLICY */", code)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "md-policy"
        cc = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cc + ["-std=gnu11", "-Wall", "-Wextra", "-Werror",
                             "-O2", "-x", "c", "-", "-o", str(exe)],
                       input=source, text=True, check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
