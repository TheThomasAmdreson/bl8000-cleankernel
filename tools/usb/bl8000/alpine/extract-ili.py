#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Extract and verify the three volatile blocks used by the BL8000 SPI driver."""
import argparse
from pathlib import Path
import sys

import pack

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "scripts/bl8000"))
import ili_profile


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("stock", type=Path, help="uncompressed factory Image or verified CTPM_FW_DEF")
    p.add_argument("output", type=Path, help="new bl8000-ili.bin, outside the source tree")
    args = p.parse_args()
    try:
        data = pack.check_touch(ili_profile.payload(args.stock))
        pack.publish(args.output, data)
    except (ValueError, OSError) as exc:
        p.error(str(exc))
    print(f"{pack.TOUCH_SHA256}  {args.output}")


if __name__ == "__main__":
    main()
