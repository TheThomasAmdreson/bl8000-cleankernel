#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline bench examples. Do not invoke phone, read devices or unpack archives."""
import hashlib
import io
from pathlib import Path
import sys
import tarfile
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[5] / "scripts/bl8000"))
import check_report as reader

BASE = b"""BL8000 snapshot v1
kernel=4.19.191-bl8000-0.13.1
uptime_s=123.44
--- phone history ---
private=PRIVATE_TOKEN
--- phone heat ---
--- phone display ---
--- phone storage ---
--- phone touch ---
--- phone power ---
vproc2 enabled 750000 on 0
vsram_md enabled 750000 on 0
result=ok
end missing_sections=0
"""
STEPS = b"""BL8000 diagnostics v1
kernel=4.19.191-bl8000-0.13.1 mode=snapshot uptime_s=123.44
snapshot=baseline uptime_s=124.21
last=baseline result=0 cleanup_failed=0 signal=0 uptime_s=124.30
"""


def sign(rows):
    rows = dict(rows)
    rows["SHA256SUMS"] = "".join(
        f"{hashlib.sha256(v).hexdigest()}  {'./' if k.endswith('.log') else ''}{k}\n"
        for k, v in rows.items()).encode()
    return rows


def archive(path, rows):
    with tarfile.open(path, "w:gz") as tar:
        d = tarfile.TarInfo("run.123abc/")
        d.type = tarfile.DIRTYPE
        tar.addfile(d)
        for name, data in rows.items():
            ent = tarfile.TarInfo("run.123abc/" + name)
            ent.size = len(data)
            tar.addfile(ent, io.BytesIO(data))


def fails(call, *args):
    try:
        call(*args)
    except ValueError:
        return
    raise AssertionError("invalid archive accepted")


with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "input.tgz"
    sample = sign({"steps.log": STEPS, "baseline.txt": BASE})
    archive(path, sample)
    group = reader.read_groups(path)["run.123abc"]
    at, lines, bad = reader.summary(group)
    assert not bad and at == 123.44 and "750000" in "\n".join(lines)
    assert "PRIVATE_TOKEN" not in "\n".join(lines)
    timing = (b"--- usb startup ---\nnet_ms=1712 acm_ms=2015 key_ms=PRIVATE_TOKEN "
              b"ssh_ms=1801 pid_ms=1902\n")
    v132 = BASE.replace(b"0.13.1", b"0.13.2").replace(b"end missing", timing + b"end missing")
    _, startup, error = reader.summary(sign({
        "baseline.txt": v132, "steps.log": STEPS.replace(b"0.13.1", b"0.13.2")}))
    assert not error and "сеть 1712" in "\n".join(startup) and "PRIVATE_TOKEN" not in "\n".join(startup)
    assert reader.VERSION.fullmatch("4.19.191-bl8000-0.13.3")
    assert not reader.VERSION.fullmatch("4.19.191-bl8000-0.13.4")
    assert not reader.VERSION.fullmatch("4.19.191-bl8000-0.13.2-lab")
    fails(reader.summary, {**sample, "baseline.txt": BASE + b"\n"})
    archive(path, {**sample, "../unexpected": b""})
    fails(reader.read_groups, path)

    data = {"steps.log": STEPS.replace(b"mode=snapshot", b"mode=nvdata").replace(
        b"last=baseline result=0", b"end=md-nv rc=1 uptime_s=125.0\n"
        b"end=md-after rc=0 uptime_s=126.1\nlast=md-nv result=1"),
        "baseline.txt": BASE, "md-after.log": b"lk=header-v6 lk_error=-8 stage=idle\n",
        "md-nv.log": b"nv_indexed=0 nv_fetched=0 scan=-74 stop=0 nv_step=gpt_primary "
                     b"nv_detail=header_crc nv_error=-74\n",
        "gpt-range.log": b"index=6 nvdata=1 start=661120 end=677503 first=4 last=262139 "
                         b"disk_last=262143 extended=1\n"}
    archive(path, sign(data))
    group = reader.read_groups(path)["run.123abc"]
    assert group["gpt-range.log"].startswith(b"index=6 nvdata=1 ")
    at, lines, bad = reader.summary(group)
    assert bad and "header_crc" in "\n".join(lines)
    data["steps.log"] = data["steps.log"].replace(
        b"last=md-nv", b"ufs_after=1 lu2_no_disk_guid=1\nlast=md-nv")
    assert "DiskGUID" in "\n".join(reader.summary(sign(data))[1])
    print("Report parsing, per-file hashes and incomplete/error paths checked.")

probe = ("ccif_test=ok step=ready hs2=1 result=0 stop=0 released=1 "
         "nv_indexed=5 nv_fetched=1 nv_step=none nv_detail=none nv_error=0")
off = ("lk=verified lk_error=0 stage=stopped state=1 ready=0 prepared=0 fs=0 power=0 "
       "power_error=0 grant=0 session=1 failed_at=none error=0 cleanup=0 lk_dpmaif=guarded "
       "ccif_probe=0 dma_check=emi-swlock-shape dma_error=-95 ccif_only=0")
ok = [probe, off, "result=ok"]
assert not reader.ccif_summary(ok, [off, "result=ok"])[1]
full = off.replace("emi-swlock-shape dma_error=-95", "ok dma_error=0")
assert not reader.ccif_summary([probe, full, "result=ok"], [full, "result=ok"])[1]
for label in ("emi-off", "emi-coverage", "emi-md-d1", "unread"):
    denied = off.replace("emi-swlock-shape", label)
    assert reader.ccif_summary([probe, denied, "result=ok"], [denied, "result=ok"])[1]
before = off.replace("stage=stopped", "stage=idle").replace("failed_at=none", "failed_at=probe-emi")
before = before.replace("emi-swlock-shape", "emi-off")
assert "до запуска" in reader.ccif_summary([before], [before, "result=ok"])[0][0]
for change in ("grant=0", "power=0", "ccif_probe=0", "cleanup=0"):
    assert reader.ccif_summary(ok, [off.replace(change, change[:-1]+"1"), "result=ok"])[1]
assert reader.ccif_summary(ok, [off.replace("session=1", "session=2"), "result=ok"])[1]
assert reader.ccif_summary([probe.replace("hs2=1", "hs2=0"), off, "result=ok"], [off, "result=ok"])[1]
assert reader.ccif_summary([probe, off], [off, "result=ok"])[1]
assert reader.ccif_summary([probe, "result=ok"], [off, "result=ok"])[1]

frame = ("gpu_frame=ok stage=verified result=0 renderer=jm-fragment planned=72 submitted=72 "
         "completed=72 event=1 pending=0 pixels=1 guards=1 shown=1 released=1 slots=1 match=1 cleanup=0")
display = ("display       stage=active result=0 link=0 kms_front=0 kms_error=0 "
           "preview=0 shows=4 match=0")
prior = [display, "planes   slots=1", "result=ok"]
presented = [display.replace("shows=4 match=0", "shows=5 match=1"), "planes   slots=1", "result=ok"]
stopped = ["state=off clients=0 error=0 cleanup_error=0", "result=ok"]
assert not reader.frame_summary([frame, "result=ok"], prior, presented, stopped)[1]
for k in ("pending=0", "pixels=1", "guards=1", "released=1", "match=1", "submitted=72", "event=1"):
    wrong = frame.replace(k, k.split("=")[0] + "=3")
    assert reader.frame_summary([wrong, "result=ok"], prior, presented, stopped)[1]
assert reader.frame_summary([frame, "result=ok"], prior, prior, stopped)[1]
assert reader.frame_summary([frame, "result=ok"], prior, presented, [])[1]
assert reader.frame_summary([], ["actual      0"], prior, stopped)[1]
