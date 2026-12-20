#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the production protocol and session code against a simulated ILITEK."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
drivers = here.parents[4] / "drivers/input/touchscreen"
driver = (drivers / "bl8000-ili.c").read_text()
protocol = (drivers / "bl8000-ili-proto.h").read_text()
def body(s):
    return "\n".join(l for l in s.splitlines() if not l.startswith("#include "))

code = (here / "ili_io.c.in").read_text()
code = code.replace("/* PROTOCOL */", body(protocol))
code = code.replace("/* DRIVER */", body(driver.split("static struct kobj_attribute state_attr")[0]))
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "ilitek"
    cmd = shlex.split(os.environ.get("HOSTCC", "cc")) + [
        "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
        "-I", str(drivers), "-x", "c", "-", "-o", str(exe)]
    subprocess.run(cmd, check=True, text=True, input=code)
    subprocess.run([exe], check=True)
