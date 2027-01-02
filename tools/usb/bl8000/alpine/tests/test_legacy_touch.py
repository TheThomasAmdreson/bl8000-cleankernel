#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the SPI touch probe, GPIO, IRAM readback and IRQ logic on a fake bus."""
from pathlib import Path
import os
import shlex
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent))
import pack

src = here.parents[4]
ts = src / "drivers/input/touchscreen"
driver = (ts / "bl8000-ili-legacy.c").read_text()
config = (ts / "Kconfig").read_text()
make = (ts / "Makefile").read_text()
for key in ("TOUCHSCREEN_BL8000_ILI", "TOUCHSCREEN_BL8000_ILI_LEGACY"):
    assert config.count("config " + key + "\n") == 1
    assert make.count("obj-$(CONFIG_" + key + ")") == 1
assert 'in->name = "BL8000 Ilitek main";' in driver
assert 'in->phys = "bl8000-spi1/input0";' in driver
assert driver.index('ili_validate(fw)') < driver.index('devm_gpio_request_one(')
assert 'MODULE_FIRMWARE(ILI_FIRMWARE);' in driver
assert 'CONFIG_TOUCHSCREEN_BL8000_ILI_LEGACY=y' in (src / "arch/arm64/configs/bl8000_factory_defconfig").read_text()
body = driver[driver.index("#define ILI_HEADER"):driver.index("static struct kobj_attribute state_attr")]
fixture = (here / "legacy_touch_io.c.in").read_text().replace("/* DRIVER */", body)
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp)/"probe"
    compiler = shlex.split(os.getenv("HOSTCC","cc"))
    cmd = [
        "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Wformat=2", "-Werror",
        "-Wno-unused-parameter", "-I", str(ts), "-x", "c", "-", "-o", str(exe)]
    data = b""
    if os.getenv("BL8000_BASE") or os.getenv("BL8000_ILI_FIRMWARE"):
        data = pack.touch_payload(Path(os.getenv("BL8000_BASE",".")))
    pm = driver[driver.index("int bl8000_touch_suspend("):]
    pm = pm[:pm.index("#endif")]
    for flags in ([], ["-DCONFIG_BL8000_SYSTEM_SLEEP=1"]):
        source = fixture.replace("/* PM_CALLS */", pm)
        subprocess.run(compiler + flags + cmd, input=source, check=True, text=True)
        subprocess.run([exe], input=data, check=True, timeout=20)
