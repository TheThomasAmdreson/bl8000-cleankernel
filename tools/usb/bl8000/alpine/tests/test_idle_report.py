#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
from pathlib import Path
import subprocess
import tempfile
import sys

scripts = Path(__file__).resolve().parents[5] / 'scripts/bl8000'
sys.path.insert(0, str(scripts))
import idle_report as report


def row(t, phase, usage, cap, **updates):
    values = dict(t_ms=t*1000, trial=12000, phase=phase, role='none', changes=5,
                  cpus='ff', uses=f'100,120,15,{usage}', time3_us=usage*1400,
                  held_us=cap, effective_us=cap or 2000000000, edge=0, abort=0,
                  guard_err=0, soc_mc=36500, dram=1600, detect=0,
                  added_stream='0,0', added_ovl='0,0', golden='lk60', sodi='match',
                  infra='different', extra='PRIVATE')
    values.update(updates)
    return ' '.join(f'{k}={v}' for k,v in values.items())


rows = [row(100, 'first', 1, 350), row(103, 'first', 1, 350),
        row(113, 'open', 2, 0), row(118, 'open', 19, 0, added_stream='0,10'),
        row(135, 'last', 21, 350), row(140, 'last', 21, 350)]
parsed = [report.sample(s) for s in rows]
assert all(parsed)
assert report.sample(row(141, 'guard', 21, 350, added_stream='-', added_ovl='-'))
assert not report.sample('t_ms=1 truncated')
assert not report.sample(rows[0] + ' uses=0,0,0,0')
assert not report.stable(parsed[0], parsed[2])
for key, value in [('abort', 1), ('edge', 1), ('changes', 6), ('cpus', 'fb'),
                   ('guard_err', -1), ('trial', 2000), ('role', 'device')]:
    last = report.sample(row(118, 'open', 19, 0, **{key: value}))
    assert not report.stable(parsed[2], last), key
text = '\n'.join(report.describe(parsed))
assert 'интервалы 17' in text and 'неполное' not in text and '0x10' in text
interrupted = parsed[:2] + [report.sample(row(118, 'open', 19, 0, edge=1))]
assert 'неполное' in '\n'.join(report.describe(interrupted))
wired = [report.sample(row(120, 'cabled', 21, 0, role='device', irq_usb=10, rx=8, tx=6)),
         report.sample(row(126, 'cabled', 21, 0, role='device', irq_usb=88, rx=70, tx=17))]
assert '78 прерываний' in '\n'.join(report.describe(wired))
wired[-1].changes += 2
assert '78 прерываний' not in '\n'.join(report.describe(wired))
edge = [report.sample(row(151, 'settle', 30, 350, detect=1, handoff='wait', remain_ms=8000)),
        report.sample(row(152, 'settle', 30, 350, role='device', udc='configured',
                          detect=1, handoff='stable', remain_ms=7000)),
        report.sample(row(154, 'cabled', 30, 0, role='device', handoff='ready', detect=1))]
text = '\n'.join(report.describe(edge))
assert 'неожиданный' not in text and 'UDC сохранял configured' in text and 'configured на 152.000' in text
gap = [edge[0], report.sample(row(551, 'cabled', 33, 0, role='device', handoff='ready', detect=1))]
text = '\n'.join(report.describe(gap))
assert 'разрыв журнала' in text and 'UDC сохранял' not in text
new_window = report.sample(row(152, 'settle', 30, 350, detect=1, handoff='wait', remain_ms=8000))
assert 'разрыв журнала' in '\n'.join(report.describe([edge[0], new_window]))
assert 'конец отсутствует' in '\n'.join(report.describe(edge[:2]))
edge[1].remain = 8001
edge[2].handoff = 'PRIVATE'
text = '\n'.join(report.describe(edge))
assert 'неожиданный' in text and 'PRIVATE' not in text
def video(sec, frames, **change):
    fields = dict(type=4, detect=1, policy='auto', eligible=1, layout=1,
                  hz=120, rate_changes=0, rdma_uf=0, rdma_abnormal=0, dsi_uf=0,
                  dsi_relay=0, touch_frames=frames, touch_epoch=2, touch_rejected=1)
    fields.update(change)
    return report.sample(row(sec, 'cabled', 35, 350, **fields))
guarded = [video(150, 2),video(157, 12, rdma_uf=1),video(163, 20, hz=90, rate_changes=1)]
assert report.stable(*guarded[:2]) and not report.stable(*guarded[1:])
current = '\n'.join(report.describe(guarded))
assert all(part in current for part in ('10 корректных', '90, 120', 'BC1.2 DCP',
           'RDMA underflow', '157.000', 'неподтверждённых ограничений 350 мкс 0'))
assert 'неожиданный' not in current
assert not video(152, 4, policy='PRIVATE')
assert not report.stable(guarded[0],video(151,3,type=1))
assert not report.stable(guarded[0],video(151,3,rate_changes=2))
bad = video(151, 4, touch_epoch=3, effective_us=1500)
check = '\n'.join(report.describe([guarded[0],bad]))
assert 'Первый пропуск' in check and 'корректных кадров' not in check
assert 'счётчик state3' not in current
bad = video(151, 4, uses='1,2,3,39')
assert 'счётчик state3' in '\n'.join(report.describe([guarded[0],bad]))
# Idle reports from older kernels lack these optional history tokens.
assert not report.infra_lines(parsed)
evidence = video(181, 21, infra="unavailable", infra_invalid=3,
                 infra_cause="all_ones", infra_dcm_boot="reference")
note = "\n".join(report.describe([evidence]))
assert "0x178 и 0x17c" in note and "0xffffffff" in note
assert "совпали с заводским образцом" in note and "не подтверждено" in note
assert evidence.infra == "unavailable" and evidence.eligible
for bit, where in ((1, "0x178"), (2, "0x17c")):
    single = video(182, 22, infra="unavailable", infra_invalid=bit, infra_cause="all_ones")
    assert where in "\n".join(report.infra_lines([single]))
mapped = video(184, 25, infra="unavailable", infra_invalid=0, infra_cause="mapping")
assert "доступа к паре" in "\n".join(report.infra_lines([mapped]))
invalid = video(186, 27, infra="match", infra_invalid=3,
                infra_cause="all_ones", infra_dcm_boot="PRIVATE")
assert not report.infra_lines([invalid])
assert "PRIVATE" not in "\n".join(report.describe([invalid]))
other = video(187, 29, infra="unavailable", infra_dcm_boot="all_ones")
assert "расходятся" in "\n".join(report.infra_lines([evidence, other]))
for tag in ("reference", "other", "partial", "all_ones", "all_zero", "unknown"):
    known = video(189, 31, infra="unavailable", infra_dcm_boot=tag)
    assert known.infra_dcm_boot == tag and report.infra_lines([known])

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)/"history.txt"
    path.write_text('androidboot.serialno=PRIVATE\n' + '\r\n'.join(rows))
    proc = subprocess.run([sys.executable, '-B', scripts/'idle_report.py', path],
                          capture_output=True, check=True)
    assert b'PRIVATE' not in proc.stdout + proc.stderr
    path.write_text('\r\n'.join(rows[::-1]))
    proc = subprocess.run([sys.executable, '-B', scripts/'idle_report.py', path],
                          capture_output=True)
    assert proc.returncode == 2
print('RAM history report: phases, transitions, missing samples and redaction passed.')
