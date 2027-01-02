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
    (root / "bl8000/net_ms").write_text("1942\n")
    (root / "bl8000/key_ms").write_text("private marker\n")
    (root / "bl8000/pid_ms").write_text("2110\n")
    (root / "uptime").write_text("233.77 734.30\n")
    phone = root / "phone"
    phone.write_text("""#!/bin/sh
echo "$*" >>"$MOCK/commands"
ready='scp=online board=ok ipi=ok layout=ok epoch=2 blocked=0 pending=0 fifo=1 active=-1 stop_err=0 stream_err=0 fifo_err=0'
if [ "$#" = 3 ] && [ "$1 $2" = "sensors sample" ]; then
    if [ "$3" = gyro ] && [ -f "$MOCK/restart" ]; then
        echo "$ready" | sed 's/epoch=2/epoch=3/'
        exit 0
    fi
    if [ "$3" = gyro ] && [ -f "$MOCK/busy" ]; then
        echo "$ready" | sed 's/active=-1/active=3/'
        exit 0
    fi
    if [ "$3" = gyro ] && [ -f "$MOCK/stop_fail" ]; then
        echo 'scp=online blocked=0 fifo=1 active=3 stop_err=-110 stream_err=-110'
        exit 1
    fi
    echo "$ready"
    echo "$3 sample=ok source=fifo"
    exit 0
fi
if [ "$#" = 2 ] && [ "$1 $2" = "gpu limits" ]; then
    echo 'thermal_valid=1 reason=normal inhibit=0 error=0 battery_valid=0 pbm_valid=0'
    exit 0
fi
if [ "$#" = 2 ] && [ "$1 $2" = "modem power-status" ]; then
    echo md_power=unprobed
    exit 0
fi
if [ "$#" = 2 ] && [ "$1 $2" = "wifi roles" ]; then
    echo 'wlan_roles=1 attempt=2 first=none error=0'
    exit 0
fi
[ "$#" = 1 ] || exit 17
case "$1" in
    storage) echo unavailable >&2; exit 33 ;;
    heat|display|battery|charger|power|usb-meter|port|charge|gauge|refresh) echo sample ;;
    trial) echo 'trial=none' ;;
    sleep) echo 'system sequence=0 stage=boot' ;;
    sim) echo 'board=1 shared=1' ;;
    modem) echo 'lk=verified stage=idle ready=0' ;;
    wifi) echo 'state=off driver=1 stage=0 driver_error=0 cleanup=0' ;;
    gpu) echo 'state=off mode=min clients=0 khz=0 ceiling_khz=0 cleanup_error=0' ;;
    sensors)
        if [ -f "$MOCK/initial" ]; then cat "$MOCK/initial"; else echo "$ready"; fi ;;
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
dmesg() {
    echo 'private kernel log marker'
    echo 'BL8000 LU2: ready after reset attention'
    echo 'BL8000 LU2: LK GPT layout verified without MBR'
    echo 'BL8000 LU2: both GPT copies and slot A verified without DiskGUID'
    echo 'BL8000 LU2: displaced backup GPT array verified'
    echo 'BL8000 LU2: EEA misc layout verified'
    echo "vproc1: couldn't disable: -1"
    echo 'probe: Ilitek PID 12345678, IRAM verified 90624 bytes'
    echo 'ufshcd-mtk: fixed VEMC, no VCCQ/VCCQ2 limits, requesting actvIccLevel=0'
    echo 'ufshcd-mtk: Failed reading power descriptor'
    echo 'ufshcd-mtk: Failed configuring bActiveICCLevel = 0'
}
""")
    assert "/run/" not in code and "/sbin/phone" not in code
    def run(v="0.4.2", uid="0", safe="0:755", args=()):
        return subprocess.run(["sh", "-s", "--", *args], input=code, text=True,
                              capture_output=True, env=dict(os.environ, MOCK=tmp, SAFE=safe,
                              UID_FAKE=uid, VERSION="4.19.191-bl8000-" + v))
    for bad in (run("0.4.1"), run("0.6-lab-iram"), run("0.6-lab",args=("pps",)),
                run("0.8.7"), run("0.11.10"), run("0.12-iram-lab"), run("0.12.0"),
                run("0.13-iram-lab"), run("0.13.0"), run("0.17"), run("0.16.0"), run("0.16-iram-lab"), run("0.15.0"), run("0.15-iram-lab"), run("0.14.0"), run("0.14-iram-lab"),
                run("0.13.2-iram-lab"), run("0.13.2.1"),
                run("0.13.3-iram-lab"), run("0.13.3.1"),
                run("0.13.4-iram-lab"), run("0.13.4.1"),
                run("0.13.5-iram-lab"), run("0.13.5.1"),
                run("0.13.6-iram-lab"), run("0.13.6.1"),
                run("0.13.7-iram-lab"), run("0.13.7.1"),
                run("0.13.8-iram-lab"), run("0.13.8.1"),
                run("0.13.9-iram-lab"), run("0.13.9.1"),
                run("0.13.10-iram-lab"), run("0.13.10.1"), run("0.13.11-iram-lab"), run("0.13.11.1"), run("0.13.12-iram-lab"), run("0.13.12.1"),
                run("0.13.13"), run("0.13.100"),
                run(uid="2200"), run(safe="0:777"), run(args=("poweroff",)),
                run("0.5", args=("--meter",)), run("0.5.1",args=("--sensors","--meter"))):
        assert bad.returncode != 0
    assert not list(root.glob("bl8000-report.*")) and not (root / "commands").exists()
    outputs = []
    for version in ("0.4.2", "0.5", "0.5-iram", "0.5.1", "0.5.1-iram",
                    "0.6", "0.6-lab", "0.6-iram", "0.7", "0.7-lab", "0.7-iram", "0.8.1", "0.8.2",
                    "0.9.6", "0.10.4", "0.10.5", "0.11.1", "0.11.9", "0.12", "0.12-lab", "0.12-iram",
                    "0.13", "0.13-lab", "0.13-iram",
                    "0.13.1", "0.13.1-lab", "0.13.1-iram",
                    "0.13.2", "0.13.2-lab", "0.13.2-iram",
                    "0.13.3", "0.13.3-lab", "0.13.3-iram",
                    "0.13.4", "0.13.4-lab", "0.13.4-iram",
                    "0.13.5", "0.13.5-lab", "0.13.5-iram",
                    "0.13.6", "0.13.6-lab", "0.13.6-iram",
                    "0.13.7", "0.13.7-lab", "0.13.7-iram",
                    "0.13.8", "0.13.8-lab", "0.13.8-iram",
                    "0.13.9", "0.13.9-lab", "0.13.9-iram",
                    "0.13.10", "0.13.10-lab", "0.13.10-iram",
                    "0.13.11", "0.13.11-lab", "0.13.11-iram",
                    "0.13.12", "0.13.12-lab", "0.13.12-iram", "0.14", "0.14-lab", "0.14-iram", "0.15", "0.15-lab", "0.15-iram", "0.16", "0.16-lab", "0.16-iram"):
        result = run(version)
        assert not result.returncode, result
        file = Path(result.stdout.split("SFTP: get ")[1].split()[0])
        assert file.parent == root and file not in outputs
        assert file.stat().st_mode & 0o777 == 0o640
        outputs.append(file)
        text = file.read_text()
        assert "end missing_sections=1" in text and "result=unavailable rc=33" in text
        assert sum(line.startswith("t_ms=") for line in text.splitlines()) == 1 and "uptime_s=233.77" in text
        if version.startswith(("0.13.2", "0.13.3", "0.13.4", "0.13.5", "0.13.6", "0.13.7", "0.13.8", "0.13.9", "0.13.10", "0.13.11", "0.13.12", "0.14", "0.15", "0.16")):
            assert "net_ms=1942 acm_ms=na key_ms=na ssh_ms=na pid_ms=2110" in text
            assert "private marker" not in text
        else:
            assert "--- usb startup ---" not in text
        if version == "0.5":
            assert ili_profile.panel_id(file.read_bytes()) == 0x7807a5a5
        expected = "history heat display touch storage"
        if version != "0.4.2":
            expected += " battery charger sensors"
        modern = version.startswith(("0.9.", "0.10.", "0.11.", "0.12", "0.13", "0.14", "0.15", "0.16"))
        if modern or version.startswith(("0.5.1","0.6","0.7","0.8")):
            expected += " power"
            if modern or version.startswith(("0.6", "0.7", "0.8")):
                expected += " port charge gauge refresh trial"
                assert 'trial=none' in text
            if modern or version.startswith(("0.7","0.8")):
                expected += " sleep"
                assert 'system sequence=0 stage=boot' in text
            if modern or version.startswith("0.8"):
                expected += " sim"
            if modern or version == "0.8.2":
                expected += " modem"
                if version.startswith(("0.13.4","0.13.5","0.13.6","0.13.7","0.13.8","0.13.9","0.13.10","0.13.11", "0.13.12", "0.14", "0.15", "0.16")):
                    expected += " modem power-status"
                    assert "md_power=unprobed" in text
                assert "lk=verified stage=idle ready=0" in text
            if version.startswith(("0.10.5", "0.11.", "0.12", "0.13", "0.14", "0.15", "0.16")):
                expected += " wifi"
                if version.startswith(("0.13.12", "0.14", "0.15", "0.16")):
                    expected += " wifi roles"
                    assert "--- phone wifi roles ---" in text
                    assert "--- phone wifi link ---" not in text
            if version.startswith(("0.11.", "0.12", "0.13", "0.14", "0.15", "0.16")):
                expected += " gpu gpu limits"
            assert 'rail_refused=1' in text and 'ili_boot=1' in text
            assert 'pmic_link=0' in text and 'ufs_limits=0 ufs_icc_error=2 ufs_fixed=1' in text
            assert 'lu2_ready_after_reset=1 lu2_lk_gpt=1 lu2_no_disk_guid=1 lu2_sgpt=1 lu2_misc=1 severe=0' in text
            assert 'private kernel' not in text and '12345678' not in text
        assert (root / "commands").read_text().split() == expected.split()
        (root / "commands").write_text("")
    for mode, fault in (("--meter",None),("--sensors",None),("--sensors","restart"),
                        ("--sensors","busy"),("--sensors","stop_fail")):
        if fault:
            (root / fault).touch()
        proc = run("0.5.1", args=(mode,))
        assert not proc.returncode, proc
        cmds=(root / "commands").read_text().splitlines()
        if mode == "--meter":
            assert cmds[-1]=="usb-meter" and not any(x.startswith("sensors ") for x in cmds)
        else:
            names = ["accel","gyro"] if fault else ["accel","gyro","mag","light","proximity"]
            assert [x for x in cmds if x.startswith("sensors ")] == ["sensors sample "+x for x in names]
            assert 'usb-meter' not in cmds
            obj = Path(proc.stdout.split("SFTP: get ")[1].split()[0]).read_text()
            assert ("Sensor series stopped." in proc.stdout) == bool(fault)
            assert ("series_stopped=" in obj) == bool(fault)
            assert ("missing_sections=2" if fault else "missing_sections=1") in obj
            if fault:
                (root / fault).unlink()
        (root / "commands").write_text("")
    valid = "scp=online board=ok ipi=ok layout=ok epoch=2 blocked=0 pending=0 active=-1 stop_err=0 fifo_err=0"
    for bad in ("",valid+"\n"+valid,valid+" epoch=2",valid.replace("online","resetting"),
                valid.replace("active=-1","active=0"),valid.replace("fifo_err=0","fifo_err=-71"),
                valid.replace("blocked=0","blocked=-110"),valid.replace("epoch=2","epoch=x")):
        (root / "initial").write_text(bad+"\n")
        proc=run("0.5.1",args=("--sensors",))
        assert not proc.returncode and "Sensor series stopped." in proc.stdout
        assert "sensors sample" not in (root / "commands").read_text()
        obj=Path(proc.stdout.split("SFTP: get ")[1].split()[0]).read_text()
        assert 'series_stopped=preflight' in obj and 'missing_sections=2' in obj
        (root / "commands").write_text("")
    print("Collector: legacy, redaction, meter, SCP preflight, epoch and stop failures passed.")
