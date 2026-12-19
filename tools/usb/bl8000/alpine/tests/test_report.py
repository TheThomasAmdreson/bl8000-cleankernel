#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Sanitized diagnostic fixtures. No phone, input archives or registers required."""
from pathlib import Path
import subprocess
import sys
import tempfile

tool = Path(__file__).resolve().parents[5] / "scripts/bl8000/display_report.py"
legacy = """display        stage=power-clock result=-19 link=-19 panel=unknown fps100=0
panel          No such file or directory
display        stage=active result=0 link=0 panel=DJ fps100=12046
panel          state=unavailable path=pwm-only stage=timing err=-67 vfp=0 table_hz=0 done=0
"""
active = """display   stage=active result=0 panel=DJ fps100=12025 preview=0 shows=1 match=4
panel     state=video-only path=pwm-only
stream    check=040 added=1000,10
planes    stage=linux slots=4 retired=1 added=4,20
bandwidth vote=0 clock_vote=0 vopp=1 hw=0 srt=3492 hrt=2990 srt100=34 hrt30=100 req=30
cadence   rdma_est100=11980 wraps=4 gap_us=128
"""
bad = (active.replace("panel=DJ", "panel=PRIVATE").replace("stage=linux", "stage=keep-option")
        .replace("match=4", "match=0").replace("req=30", "req=10").replace("retired=1", "retired=0")
        .replace("srt100=34", "srt100=17").replace("check=040", "check=PRIVATE"))
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / 'log.txt'

    def inspect(data, status=0):
        path.write_bytes(data.replace('\n', '\r\r\n').encode())
        proc = subprocess.run([sys.executable, "-B", tool, path], capture_output=True)
        assert proc.returncode == status, proc.stderr
        assert b"PRIVATE" not in proc.stdout + proc.stderr
        return proc.stdout.decode()

    text = inspect(legacy)
    assert "PG_DISP" in text and "120.46" in text and "vfp=0" in text
    assert "119.80" not in text
    text = inspect(active)
    assert "119.80" in text and "совпали" in text and "отключение" in text
    assert "ниже" not in text and text.count("новые флаги") == 4
    text = inspect(bad + "androidboot.serialno=PRIVATE\n")
    assert "отличались" in text and "контрольный" in text and text.count("ниже") == 2
    assert "не обнаружены" in inspect("PRIVATE\n", 1)
    assert "в видеопамять заблокирована" in inspect(active.replace("slots=4", "slots=0"))
print("BL8000 ACM diagnostic parsing, variants and redaction passed.")
