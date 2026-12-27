#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the actual BL8000 power policy on host-only PMU and TCPC fixtures."""
from pathlib import Path
import json
import os
import re
import shlex
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[4]
drivers = root / "drivers/power/supply"
sys.path.insert(0, str(root / "scripts/bl8000"))
import check_charge_power as stock


def fixture_properties():
    parts = stock.verify_dts()
    result = []
    for idx, name in enumerate(("input", "chg", "out", "limits", "pps")):
        raw = parts[name]
        if name == "chg":
            raw = raw.split("usb-otg-vbus {", 1)[0]
        for key, values in stock.cells(raw).items():
            if len(values) > 4:
                continue
            line = ", ".join(f"0x{x:x}U" for x in values)
            result.append(f"{{ {idx}, {json.dumps(key)}, {len(values)}, {{ {line} }}, NULL }},")
        for key, value in re.findall(r'(?m)^\s*([\w,.-]+)\s*=\s*"([^"]+)";', raw):
            result.append(f"{{ {idx}, {json.dumps(key)}, 0, {{0}}, {json.dumps(value)} }},")
        for key in re.findall(r"(?m)^\s*([\w,.-]+);", raw):
            result.append(f"{{ {idx}, {json.dumps(key)}, 0, {{0}}, NULL }},")
    return '\n'.join(result)


def source(path):
    return re.sub(r'^#include [<"].*[>"]$', '', path.read_text(), flags=re.M)


policy = '\n'.join(source(path) for path in [
    root / 'include/linux/power/bl8000-power.h',
    drivers / 'mt6360-bc12-internal.h',
    drivers / 'bl8000-power-internal.h',
    drivers / 'bl8000-charge-policy.h',
    drivers / 'bl8000-charge-board.h',
    drivers / 'bl8000-charge-pmu.h',
    drivers / 'bl8000-charge-pump.h',
    drivers / 'bl8000-charge-pps.h',
    drivers / 'bl8000-power.c',
])
bindings = (root / 'include/linux/power/mt6360-bc12.h').read_text()
enum = bindings[bindings.index('enum mt6360_charger_type {'):bindings.index('};')+2]
fixture = (here / 'charge_session.c.in').read_text()
program = (fixture.replace('/* INSERT_ENUM */', enum)
           .replace('/* INSERT_DT */', fixture_properties())
           .replace('/* INSERT_DRIVERS */', policy))
if '/* INSERT_' in program:
    raise RuntimeError('fixture markers not resolved')

if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix='bl8000-power-') as tmp:
        for lab, soc in ((0, 1), (1, 0), (1, 1)):
            exe = Path(tmp) / f'policy-{lab}-{soc}'
            cc = shlex.split(os.environ.get("HOSTCC", "cc"))
            subprocess.run(cc + [
                '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wformat=2',
                '-Wno-unused-parameter', f'-DTEST_LAB={lab}', f'-DTEST_SOC={soc}',
                '-x', 'c', '-', '-o', str(exe),
            ], input=program, text=True, check=True)
            subprocess.run([exe], check=True)
