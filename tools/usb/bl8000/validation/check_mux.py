#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Reproduce the CMUX wire-format test on Linux with a local socket pair."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[3] / "scripts/bl8000"))
from check_md_factory import eea_profile, sha, stock_elf

FCS_SHA = "e3478bb7e14296dca307b6f9b1e04bb09c95c0415ba156f0c3c3d425967db625"


def stock_table(path):
    if eea_profile.regular(path, eea_profile.EEA_BYTES) != eea_profile.EEA_BYTES:
        raise ValueError("EEA vendor.img length")
    with path.open("rb") as f:
        eea_profile.digest(f, eea_profile.EEA_BYTES, eea_profile.EEA_SHA, "vendor.img")
    data = stock_elf(path)["bin/gsm0710muxd"][0x5030:0x5130]
    if len(data) != 256 or sha(data) != FCS_SHA:
        raise ValueError("EEA muxd FCS table")
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vendor", type=Path, required=True)
    parser.add_argument("--cc", default=os.environ.get("HOSTCC", "cc"))
    args = parser.parse_args()
    try:
        table = stock_table(args.vendor)
        with tempfile.TemporaryDirectory(prefix="bl8000-cmux-") as tmp:
            target = Path(tmp) / "mux-local-only"
            subprocess.run([args.cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-Wformat=2", "-UNDEBUG", str(HERE / "eea_mux.c"), "-o",
                            str(target)], check=True, timeout=180)
            subprocess.run([str(target)], input=table, check=True, timeout=45)
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
