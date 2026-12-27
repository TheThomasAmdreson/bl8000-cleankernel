#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Link real TCPC and power code against coordinated virtual peers and registers."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

import test_charge_session as power
import test_tcpc as port


def replace_once(s, old, new):
    if s.count(old) != 1:
        raise ValueError("fixture interface changed: " + old)
    return s.replace(old, new, 1)


def inject(body, fixture):
    body = replace_once(body, "int main(void)", f"int component_{fixture}_tests(void)")
    extra = Path(__file__).with_name(f"charge_port_{fixture}.c.in").read_text()
    return body + "\n" + extra


# Only the original physical adapters are modelled. No double for a
# bl8000_power, vbus or sink call may remain at the inter-driver boundary.
link = power.source(power.root / 'include/linux/power/bl8000-power.h') + r'''
void pm_start(bool reliable);
void pm_levels(bool vbus);
void pm_input(int mv, int ma);
bool pm_active(void);
void pm_period(unsigned ms);
void pm_cleanup(void);
bool pm_pump(void);
void pm_fault(int mode);
static int bl8000_usb_host(bool enable, bool cc2)
{
    if (enable) {
        assert(bl8000_vbus_ready() && bl8000_vbus_active());
        host_starts++;
        if (fault_host) return fault_host;
    } else {
        assert(!bl8000_vbus_active());
        host_stops++;
    }
    as_host = enable;
    return 0;
}
'''
a = port.fixture.index("static int bl8000_power_idle(")
b = port.fixture.index("static void *devm_kzalloc(", a)
tcpc = port.fixture[:a] + link + port.fixture[b:]
tcpc = replace_once(tcpc, '    now_ms+=msec;', '    now_ms+=msec; pm_period(msec);')
cc = '    regs[TCPC_CC_STATUS]=cc1|(cc2<<2);'
tcpc = replace_once(tcpc, cc, '    pm_levels(vbus);\n' + cc)
with tempfile.TemporaryDirectory(prefix='bl8000-charge-port-') as tmp:
    directory = Path(tmp)
    (directory/'pd.h').write_text(port.strip(port.proto))
    (directory/'port.c').write_text(inject(tcpc, 'port'))
    (directory/'power.c').write_text(inject(power.program, 'power'))
    exe = directory/'combined'
    subprocess.run(shlex.split(os.getenv('HOSTCC', 'cc')) + [
        '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wformat=2',
        '-Wno-unused-parameter', '-DTEST_SOC=1', '-DTEST_LAB=1', '-I', tmp,
        directory/'power.c', directory/'port.c', '-o', exe,
    ], check=True)
    subprocess.run([exe], check=True)
