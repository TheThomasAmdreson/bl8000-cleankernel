#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Controlled sysfs fixture, synthetic monotonic clock and fake latency handle."""
import json
import os
from pathlib import Path
import shlex
import struct
import subprocess
import tempfile

here = Path(__file__).resolve().parent
code = (here / "monitor_io.c.in").read_text()
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    files = {
        'sys/class/power_supply/charger/online': '1',
        'sys/class/power_supply/primary_chg/device/cable_state': 'attach=1 online=1 detected=1 type=1',
        'sys/class/power_supply/primary_chg/device/chg_state': 'state=progress code=1 raw=42',
        'sys/class/power_supply/primary_chg/usb_type': 'Unknown [SDP] CDP DCP',
        'sys/class/udc/usb0/device/link_state': 'role=device phys=1 clocks=1 transitions=2 error=0',
        'sys/class/udc/usb0/current_speed': 'high-speed',
        'sys/class/udc/usb0/state': 'configured',
        'sys/class/net/usb0/statistics/rx_bytes': '5000000000',
        'sys/class/net/usb0/statistics/tx_bytes': '125',
        'proc/interrupts': (' 196: 84 16 12 14 12 11 100 101 GICv3 160 Level     usb0\n'
                            ' 342: 1 1 1 2 mt6360_pmu_irqs 35 Edge wdtmri\n'
                            ' 344: 4 5 5 6 mt6360_pmu_irqs 48 Edge attachi\n'
                            ' 345: 5 5 5 7 mt6360_pmu_irqs 60 Edge chrdet_ext_evt\n'
                            ' 400: 7 8 9 10 Other 1 Edge wdtmri'),
        'sys/class/thermal/thermal_zone0/type': 'mtktscpu',
        'sys/class/thermal/thermal_zone0/temp': '37000',
        'sys/class/thermal/thermal_zone1/type': 'mtktspmic',
        'sys/class/thermal/thermal_zone1/temp': '34000',
        'sys/class/backlight/bl8000/actual_brightness': '96',
        'sys/class/backlight/bl8000/bl_power': '0',
        'sys/devices/system/cpu/cpuidle/current_governor_ro': 'mtk_menu',
        'sys/kernel/bl8000_display/idle': 'eligible=1 sample=ok hz=120 sodi=different infra=different golden=lk60 irq=67,3,3 rdma_uf=0 rdma_abnormal=0 infra_dcm_boot=reference',
        'sys/kernel/bl8000_display/refresh': 'available=1 hz=120 changes=0 dsi_uf=0 dsi_relay=1',
        'sys/kernel/bl8000_touch/state': 'running=1 frames=831 rejected=2 epoch=5',
        'sys/kernel/bl8000_display/stream': 'check=040 status=live low=7cf,111 added=0,0',
        'sys/kernel/bl8000_display/planes': 'stage=linux status=live retired=1 added=0,0',
        'sys/kernel/bl8000_display/bandwidth': 'dram=1600 hw=0 level=10000 hrt30=100 srt100=34',
    }
    for cpu in (0, 1, 6, 7):
        for i, t in enumerate([1, 150, 350, 1500]):
            state = f'sys/devices/system/cpu/cpu{cpu}/cpuidle/state{i}'
            files[f'{state}/name'] = ['wfi', 'cpuoff_l', 'clusteroff_l', 'mcusysoff'][i]
            files[f'{state}/latency'] = str(t)
            files[f'{state}/usage'] = str(100 + i)
            files[f'{state}/time'] = str(1000 + i)
    for rel, value in files.items():
        dest = root / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(value + '\n')
    (root / 'dev').mkdir()
    (root / 'run/bl8000').mkdir(parents=True)
    (root / 'dev/cpu_dma_latency').write_bytes(struct.pack('=i', 2000000000))
    cmd = shlex.split(os.environ.get("HOSTCC", "cc")) + [
        "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Wformat=2", "-Werror",
        '-DBL_TEST_ROOT=' + json.dumps(str(root)), "-I", str(here.parent),
        "-x", "c", "-", "-o", str(root / "monitor")]
    subprocess.run(cmd, input=code, text=True, check=True)
    output = subprocess.run([root / "monitor"], text=True, capture_output=True)
    if output.returncode:
        raise RuntimeError(output.stderr)
    assert 'SoC_mC=37000 MT6359P_mC=34000' in output.stdout
    assert 'state=progress code=1' in output.stdout
    assert 'irq_usb=350 wdt=5 attach=20 detect=22 rx=5000000000 tx=125' in output.stdout
    rows = [dict(t.split("=", 1) for t in s.split()) for s in output.stdout.splitlines()
            if s.startswith('t_ms=')]
    assert len(rows) == 112, len(rows)
    assert all(int(b['t_ms']) >= int(a['t_ms']) for a, b in zip(rows, rows[1:]))
    assert rows[0]['t_ms'] == '2000'
    assert rows[0]['infra_dcm_boot'] == 'reference'
    assert rows[0]['infra'] == 'different' and 'infra_cause' not in rows[0]
    assert rows[-1]['phase'] == 'cabled'
    assert all(r['irq_usb'] == '350' and r['rx'] == '5000000000' for r in rows if r['role'] == 'device')
    assert all(r['irq_usb'] == '-1' for r in rows if r['role'] == 'none')
    assert rows[0]['role']=='device' and rows[0]['held_us']=='350'
    assert all(r['held_us'] == '0' for r in rows if r['policy']=='observe')
    assert all(r['held_us'] == '350' for r in rows if r['policy']=='auto'
               and r['layout']=='1' and r['eligible']=='1' and r['guard_err']=='0')
    assert rows[0]['hz']=='120' and rows[0]['rdma_uf']=='0' and rows[0]['dsi_relay']=='1'
    assert rows[0]['level']=='10000' and rows[0]['added_stream']==rows[0]['added_ovl']=='0,0'
    saved=[r for r in rows if r['stream_view']=='saved']
    assert saved and all(r['bw_err']=='-5' and r['level']==r['hrt30']==r['srt100']=='-' and
                         r['added_stream']==r['added_ovl']==r['fifo']==r['retired']=='-' for r in saved)
    assert all(r['touch_frames']=='831' and r['touch_rejected']=='2' and r['touch_epoch']=='5' for r in rows)
    assert all(r['held_us'] == '350' and 0 < int(r['remain_ms']) <= 8000 and
               r['handoff'] in ('wait', 'stable') for r in rows if r['phase'] == 'settle')
    assert any(r['phase'] == 'settle' and r['role'] == 'none' for r in rows)
    assert any(r['handoff'] == 'ready' and r['held_us'] == '350' for r in rows)
    assert all(r['cpus'] == 'c3' and r['time3_us'] == '4012' for r in rows)
    assert all(r['uses'] == '400,404,408,412' and r['soc_mc'] == '37000' for r in rows)
    assert (root / 'run/bl8000/display.history').stat().st_size == 112 * 1024
    print("Monitor: startup, data, DCP, unknown port, host, 350 us display guard, A/B, lost video and history passed.")
