#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the ACM collector against private files, no shell on the target."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[5] / "scripts/bl8000"))
import ili_profile

script = Path(__file__).resolve().parents[1] / "phone-collect"
subprocess.run(["sh", "-n", script], check=True)
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "bl8000").mkdir()
    (root / "uptime").write_text("233.77 734.30\n")
    phone = root / "phone"
    phone.write_text("""#!/bin/sh
[ "$#" = 1 ] || exit 17
echo "$1" >>"$MOCK/commands"
case "$1" in
    storage) echo unavailable >&2; exit 33 ;;
    heat|display|battery|charger|sensors) echo sample ;;
    touch)
        echo 'dt=ok bus=spi1 cs=0 max_hz=10000000 sample=gpio irq14=0/0/0/1 reset25=0/1/1/1 avdd110=0/1/0/0 spi_mux=1/1/1/1'
        echo 'Control fields: mux/dir/output/input. SPI1 mux: CLK/CS/MI/MO.'
        echo 'Board description and GPIO sample. No new touch command sent.'
        echo 'running=0 step=identified error=0 lit=1 avdd_added=0 pid=7807a5a5 core=00000000 format=00 ack=00 header=00 frames=0 rejected=0 dark=0 contacts=0 iram=off bound=00000000 used=0 blocked=0'
        ;;
    history) echo 't_ms=54000 phase=guard' ;;
    *) exit 18 ;;
esac
""")
    phone.chmod(0o700)
    code = (script.read_text().replace("/sbin/phone", '"$MOCK/phone"')
            .replace("/run/", '"$MOCK"/').replace(" /run)", ' "$MOCK")')
            .replace("/proc/uptime", '"$MOCK/uptime"'))
    code = code.replace("set -eu", """set -eu
id() { echo "$UID_FAKE"; }
uname() { if [ "$1" = -r ]; then echo "$VERSION"; else echo aarch64; fi; }
stat() { echo "$SAFE"; }
chgrp() { [ "$1" = 2200 ] && [ -f "$2" ]; }
sha256sum() { [ -f "$1" ]; }
""")
    assert "/run/" not in code and "/sbin/phone" not in code
    def run(v="0.4.2", uid="0", safe="0:755", args=()):
        return subprocess.run(["sh", "-s", "--", *args], input=code, text=True,
                              capture_output=True, env=dict(os.environ, MOCK=tmp, SAFE=safe,
                              UID_FAKE=uid, VERSION="4.19.191-bl8000-" + v))
    for bad in (run("0.4.1"), run(uid="2200"), run(safe="0:777"), run(args=("poweroff",))):
        assert bad.returncode != 0
    assert not list(root.glob("bl8000-report.*")) and not (root / "commands").exists()
    outputs = []
    for version in ("0.4.2", "0.5", "0.5-iram"):
        result = run(version)
        assert not result.returncode, result
        file = Path(result.stdout.split("SFTP: get ")[1].split()[0])
        assert file.parent == root and file not in outputs
        assert file.stat().st_mode & 0o777 == 0o640
        outputs.append(file)
        text = file.read_text()
        assert "end missing_sections=1" in text and "result=unavailable rc=33" in text
        assert text.count("t_ms=") == 1 and "uptime_s=233.77" in text
        if version == "0.5":
            assert ili_profile.panel_id(file.read_bytes()) == 0x7807a5a5
        expected = "history heat display touch storage"
        if version != "0.4.2":
            expected += " battery charger sensors"
        assert (root / "commands").read_text().split() == expected.split()
        (root / "commands").write_text("")
    print("Collector: 0.4.2, 0.5, 0.5-iram, privileges, missing sections, unique files passed.")
