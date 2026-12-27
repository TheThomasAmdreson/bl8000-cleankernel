#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the BL8000 direct and active sensor paths against fake mailboxes, never hardware."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
src = here.parents[4] / "drivers/soc/mediatek/mt6877-scp"
sensors = (src / "sensors.c").read_text()
ipi = (src / "ipi.c").read_text()
header = (src / "scp.h").read_text()
defs = re.findall(r"^#define (?:SCP_(?:MBOXES|IPIS|BLOCKS|LEGACY_\w+|"
                  r"SENSOR_\w+|CFG_IRQ_SET|AWAKE_KEY)|INFRA_IRQ_\w+)\s+\S+",
                  header + ipi, re.M)
if len(defs) != 17:
    raise RuntimeError("Review sensor transport constants")
wire = ipi[ipi.index("static bool scp_can_send"):
           ipi.index("/* The VCORE transaction")]
driver = sensors[sensors.index("#define SENSOR_TIMEOUT_MS"):
                 sensors.index("static struct kobj_attribute status_attr")]
driver = driver.replace('#include "sensor-stream.h"', (src / "sensor-stream.h").read_text())
fixture = (here / "nanohub_io.c.in").read_text()
fixture = fixture.replace("/* STREAM */", (here / "nanohub_stream.c.in").read_text())
program = "\n".join(defs) + "\n" + fixture.replace("/* DRIVER */", wire + driver)
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "nanohub"
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-x", "c", "-", "-o", str(path)],
                   check=True, text=True, input=program)
    subprocess.run([path], check=True)
