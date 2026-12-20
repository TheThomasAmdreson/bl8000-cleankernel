#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Bind a separate lab kernel to one observed PID and the stock BL8000 payload."""
import argparse
from pathlib import Path
import re
import stat
import struct
import sys
import verify_ctpm as stock

MAGIC = b"BL8I050\0"
KERNEL = "4.19.191-bl8000-0.5"
IMAGE_SIZE = 12 + 0x16200


def bounded(path, limit):
    m = path.stat()
    stock.need(stat.S_ISREG(m.st_mode) and 0 < m.st_size <= limit, "expected bounded regular file")
    with path.open("rb") as f:
        data = f.read(limit + 1)
    stock.need(len(data) == m.st_size, "file changed during read")
    return data


def panel_id(report):
    """Use one unmodified phone-collect report from the non-loader profile."""
    rows = report.decode("ascii").splitlines()
    stock.need(len(rows) >= 4 and rows[:2] == ["BL8000 snapshot v1", "kernel=" + KERNEL]
               and re.fullmatch(r"uptime_s=\d+(?:\.\d+)?", rows[2]),
               "collect on the standard 0.5 build")
    names = ("history", "heat", "display", "touch", "storage", "battery", "charger", "sensors")
    indices = [i for i, line in enumerate(rows) if line.startswith("---")]
    stock.need([rows[i] for i in indices] == [f"--- phone {x} ---" for x in names] and
               rows[3:indices[0]] == [""] and not any(
                   x.startswith(("kernel=", "uptime_s=", "BL8000 snapshot", "end "))
                   for x in rows[3:-1]), "expected one complete report")
    missing = 0
    lines = []
    for name, pos, end in zip(names, indices, indices[1:] + [len(rows)-1]):
        section = rows[pos + 1:end]
        results = [x for x in section if x.startswith("result=")]
        stock.need(len(results) == 1 and section[-2:] == [results[0], ""],
                   f"inconsistent {name} result")
        if results[0] != "result=ok":
            stock.need(name != "touch" and re.fullmatch(r"result=unavailable rc=[1-9]\d{0,2}", results[0]),
                       f"no valid {name} section")
            missing += 1
        if name == "touch":
            lines = [x for x in section if x.startswith("running=")]
            stock.need(len(lines) == 1 and section[-3] == lines[0] and
                       section[0].startswith("dt=ok bus=spi1 cs=0 max_hz=10000000 sample=gpio "),
                       "missing successful phone touch")
    stock.need(rows[-1] == f"end missing_sections={missing}", "incorrect report summary")
    matches = re.fullmatch(
        r"running=0 step=identified error=0 lit=1 avdd_added=0 pid=([a-f0-9]{8}) "
        r"core=00000000 format=00 ack=00 header=00 frames=0 rejected=0 dark=0 contacts=0"
        r" iram=off bound=00000000 used=0 blocked=0", lines[0])
    stock.need(matches, "run phone touch identify, then phone-collect on standard 0.5")
    pid = int(matches[1], 16)
    # These are family hints in MP, NOT a binding of a PID to DEF.
    # Do not accept the 9882 DDI exception or unrecognized families.
    stock.need(pid >> 16 in (0x7807, 0x9881, 0x9883),
               "PID requires additional chip/board analysis, no IRAM build")
    return pid


def payload(src):
    size = src.stat().st_size
    if size == stock.SIZE:
        data = bounded(src, stock.SIZE)
    else:
        data = stock.check_image(bounded(src, 256 * 1024 * 1024))
    stock.inspect(data)
    blocks = [data[stock.HEADER + first:stock.HEADER + last + 1]
              for _, mode, first, last, _, _ in stock.BLOCKS if mode == 1]
    result = b"".join(blocks)
    stock.need(len(blocks) == 3 and len(result) == 0x16200, "invalid IRAM blocks")
    return result


def profile(report, src):
    pid = panel_id(bounded(report, 512 * 1024))
    return MAGIC + struct.pack("<I", pid) + payload(src)


def write_header(path, blob):
    stock.need(len(blob) == IMAGE_SIZE and blob.startswith(MAGIC), "bad lab header")
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("x", encoding="ascii") as f:
        f.write("/* Generated locally from the pinned BL8000 factory firmware. */\n")
        f.write("static const u8 bl8000_ili_def[] __used __aligned(4) = {\n")
        for i in range(0, len(blob), 16):
            f.write("\t" + ", ".join(f"0x{x:02x}" for x in blob[i:i+16]) + ",\n")
        f.write("};\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--report", type=Path, required=True)
    parser.add_argument("--firmware", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        blob = profile(args.report, args.firmware)
        write_header(args.output, blob)
    except (OSError, ValueError, struct.error) as error:
        parser.error(str(error))
    print("Experimental manual-only IRAM image, expected PID %08x, mode-1 payload %d bytes" %
          (struct.unpack_from("<I", blob, 8)[0], len(blob) - 12))


if __name__ == "__main__":
    main()
