#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the inactive profile or run the full IRAM model with a pinned local DEF."""
import argparse
from pathlib import Path
import os
import shlex
import struct
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
drivers = here.parents[4] / "drivers/input/touchscreen"
sys.path.insert(0, str(here.parent))
import check_image
import ili_profile

# This value is simulated. It is not a measurement, a firmware match or a user default.
def evidence(pid):
    rows = ["BL8000 snapshot v1", "kernel=4.19.191-bl8000-0.5", "uptime_s=14.20"]
    for name in ("history", "heat", "display", "touch", "storage", "battery", "charger", "sensors"):
        rows += ["", f"--- phone {name} ---"]
        if name == "touch":
            rows += ["dt=ok bus=spi1 cs=0 max_hz=10000000 sample=gpio irq14=0/0/0/1 "
                     "reset25=0/1/1/1 avdd110=0/1/0/0 spi_mux=1/1/1/1",
                     f"running=0 step=identified error=0 lit=1 avdd_added=0 pid={pid:08x} "
                     "core=00000000 format=00 ack=00 header=00 frames=0 rejected=0 dark=0 contacts=0 "
                     "iram=off bound=00000000 used=0 blocked=0"]
        else:
            rows.append("model fixture")
        rows.append("result=ok" if name != "storage" else "result=unavailable rc=1")
    return ("\n".join(rows) + "\n\nend missing_sections=1\n").encode()


def reject(fn, *args):
    try:
        fn(*args)
    except (ValueError, FileExistsError):
        return
    raise AssertionError(f"unrejected input to {fn.__name__}")


def test_profile():
    report = evidence(0x7807a5a5)
    assert ili_profile.panel_id(report) == 0x7807a5a5
    for change in [(b"step=identified", b"step=off"), (b"error=0", b"error=-5"),
                   (b"0.5", b"0.5-iram"), (b"0.5", b"0.4.2"), (b"lit=1", b"lit=0"),
                   (b"result=ok", b"result=unavailable rc=1"), (b"pid=", b"pid=0x"),
                   (b"iram=off", b"iram=manual"), (b"used=0", b"used=1"),
                   (b"blocked=0", b"blocked=1"), (b"dt=ok", b"dt=reject"),
                   (b"end missing_sections=1", b"end missing_sections=71"),
                   (b"blocked=0\nresult=ok", b"blocked=0\nresult=unavailable rc=1\nresult=ok"),
                   (b"--- phone heat ---", b"--- phone charger ---")]:
        reject(ili_profile.panel_id, report.replace(*change))
    for bad in (evidence(0), evidence(0xffffffff), evidence(0x98820001), evidence(0x1234aaaa),
                report[:-20], report + report, b"", b"\xff"):
        reject(ili_profile.panel_id, bad)
    common = "".join(f"CONFIG_{n}=y\n" for n in check_image.REQUIRED).encode()
    common += b"CONFIG_MTK_MD1_SUPPORT=25\n"
    config = common + "".join(f"CONFIG_{n}=y\n" for n in check_image.SPI_TOUCH).encode()
    config += f'CONFIG_LOCALVERSION="-bl8000-{check_image.RELEASE}"\n'.encode()
    full = common + f'CONFIG_LOCALVERSION="-bl8000-{check_image.RELEASE}-iram"\n'.encode() + (b'CONFIG_TOUCHSCREEN_BL8000_ILI=y\n'
                     b'CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM=y\n')
    check_image.check_profile(config)
    check_image.check_profile(full, True)
    reject(check_image.check_profile, full)
    reject(check_image.check_profile, config, True)
    reject(check_image.check_profile, full.replace(b'CONFIG_CRC32=y', b''), True)
    reject(check_image.check_profile, full + b'CONFIG_SPI_MT65XX=y\n', True)
    reject(check_image.check_profile, full + b'CONFIG_TOUCHSCREEN_BL8000_ILI_LEGACY=y\n', True)
    reject(check_image.check_iram, b"kernel" + ili_profile.MAGIC, None)
    print("IRAM profile: clean builds, wrong PID families, partial/duplicate reports passed.")


def strip_includes(data):
    return "\n".join(x for x in data.splitlines() if not x.startswith("#include "))


def test_device(path):
    model = (here / "ili_io.c.in").read_text()
    program = model[:model.index("/* PROTOCOL */")]
    defs, harness = (here / "iram_io.c.in").read_text().split("/* CODE */")
    proto = strip_includes((drivers / "bl8000-ili-proto.h").read_text())
    iram = strip_includes((drivers / "bl8000-ili-iram.h").read_text())
    code = (drivers / "bl8000-ili.c").read_text().split("static struct kobj_attribute state_attr")[0]
    code = code.replace('#include "bl8000-ili-iram.h"', iram)
    program += defs + proto + "\n" + strip_includes(code) + "\n" + harness
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        f = tmp / 'simulated-report'
        header = tmp / 'lab-profile.h'
        f.write_bytes(evidence(0x7807a5a5))
        image = ili_profile.profile(f, path)
        assert image[:12] == b"BL8I050\0" + struct.pack("<I", 0x7807a5a5)
        check_image.check_iram(b"x" + image + b"y", image)
        reject(check_image.check_iram, image + image, image)
        reject(check_image.check_iram, image[:-1], image)
        reject(check_image.check_iram, b"unrelated", image)
        reject(check_image.check_iram, image, None)
        corrupt = tmp / 'bad.def'
        corrupt.write_bytes(b'wrong')
        reject(ili_profile.profile, f, corrupt)
        exe = tmp / "test-loader"
        for pid in (0x7807a5a5, 0x988117c3, 0x98811866, 0x9883cafe):
            f.write_bytes(evidence(pid))
            blob = ili_profile.profile(f, path)
            ili_profile.write_header(header, blob)
            reject(ili_profile.write_header, header, blob)
            subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                           ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread",
                            f"-DTEST_PID=0x{pid:08x}U", "-Wno-unused-parameter",
                            "-I", str(tmp), "-I", str(drivers), "-x", "c", "-", "-o", str(exe)],
                           input=program, text=True, check=True)
            subprocess.run([exe], check=True)
            header.unlink()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--firmware", type=Path)
    args = parser.parse_args()
    test_profile()
    if args.firmware:
        test_device(args.firmware)
