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
    assert reader.VERSION.fullmatch("4.19.191-bl8000-0.13.4")
    assert reader.VERSION.fullmatch("4.19.191-bl8000-0.13.5")
    assert reader.VERSION.fullmatch("4.19.191-bl8000-0.13.6")
    assert reader.VERSION.fullmatch("4.19.191-bl8000-0.13.7")
    assert not reader.VERSION.fullmatch("4.19.191-bl8000-0.13.7-iram")
    assert reader.VERSION.fullmatch("4.19.191-bl8000-0.13.8")
    assert not reader.VERSION.fullmatch("4.19.191-bl8000-0.13.8-iram")
    assert reader.VERSION.fullmatch("4.19.191-bl8000-0.13.9")
    assert not reader.VERSION.fullmatch("4.19.191-bl8000-0.13.9-iram")
    assert reader.VERSION.fullmatch("4.19.191-bl8000-0.13.10")
    assert reader.VERSION.fullmatch("4.19.191-bl8000-0.13.11")
    assert reader.VERSION.fullmatch("4.19.191-bl8000-0.13.12")
    assert reader.VERSION.fullmatch("4.19.191-bl8000-0.14")
    assert reader.VERSION.fullmatch("4.19.191-bl8000-0.15")
    assert reader.VERSION.fullmatch("4.19.191-bl8000-0.16")
    assert not reader.VERSION.fullmatch("4.19.191-bl8000-0.17")
    for suffix in ("-lab", "-iram", ".1", ".0", "0"):
        assert not reader.VERSION.fullmatch("4.19.191-bl8000-0.14" + suffix)
        assert not reader.VERSION.fullmatch("4.19.191-bl8000-0.15" + suffix)
        assert not reader.VERSION.fullmatch("4.19.191-bl8000-0.16" + suffix)
    for suffix in ("10-lab", "10-iram", "11-lab", "11-iram", "11.1", "12-lab", "12-iram", "12.1", "13", "010", "100", "10.1"):
        assert not reader.VERSION.fullmatch("4.19.191-bl8000-0.13." + suffix)
    assert not reader.VERSION.fullmatch("4.19.191-bl8000-0.13.6-iram")
    assert not reader.VERSION.fullmatch("4.19.191-bl8000-0.13.5-iram")
    assert not reader.VERSION.fullmatch("4.19.191-bl8000-0.13.4-lab")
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
boundary = "index=0 nvdata=0 start=8 end=135 first=34 last=124960759 disk_last=124960767 extended=1"
rejected = ["nv_indexed=0 nv_fetched=0 scan=-74 stop=0 nv_step=gpt_select nv_detail=entry_range nv_error=-74"]
assert "misc" in " ".join(reader.gpt_range_summary([boundary], rejected))
assert not reader.gpt_range_summary([boundary], ["nv_indexed=137 nv_step=none nv_detail=none"])
assert "PRIVATE_TOKEN" not in " ".join(reader.gpt_range_summary(["PRIVATE_TOKEN"], rejected))
assert "известной" not in " ".join(reader.gpt_range_summary([boundary, boundary], rejected))


def v134(mode, entries, version=b"0.13.4", extra=None):
    steps = STEPS.replace(b"0.13.1", version).replace(b"mode=snapshot", b"mode="+mode.encode())
    tail = "".join(f"end={key} rc=0 uptime_s=124.25\n" for key in entries).encode()
    files = {key + ".log": (line + "\n").encode() for key, line in entries.items()}
    files.update(extra or {})
    files["steps.log"] = steps.replace(b"last=baseline", tail + b"last=baseline")
    files["baseline.txt"] = BASE.replace(b"0.13.1", version)
    return reader.summary(sign(files))


unbound = ["md_power=unprobed", "result=ok"]
summary = reader.report.md_power_summary
assert "не зарегистрирован" in summary(unbound)[0]
assert summary(unbound, before=True)[0].startswith("СТОП.")
idle = ("md_power=bound path=none step=none first_fail=none first_error=0 "
        "undo=none undo_fail=none undo_error=0 cleanup=0 pg_fault=none pg_first=none "
        "pg_last=none pg_reads=0 pg_error=0 pg_step=none last_first=none last_end=none "
        "last_reads=0 last_error=0 settled=0 delay_step=none delay_first=none delay_reads=0 "
        "pg_now=on now_error=0 active=0 adopted=0 handoff_checked=0 held=0 uncertain=0 "
        "flight_owned=0 top_owned=0 rails_dirty=0 release_sent=0")
cycle = ("md_power=bound path=running step=post-release first_fail=none first_error=0 "
         "undo=complete undo_fail=none undo_error=0 cleanup=0 pg_fault=none pg_first=none "
         "pg_last=none pg_reads=0 pg_error=0 pg_step=stop-pg last_first=off last_end=off "
         "last_reads=2 last_error=0 settled=1 delay_step=first-off delay_first=p0s1r0 delay_reads=3 "
         "pg_now=off now_error=0 active=0 adopted=1 handoff_checked=0 held=0 uncertain=0 "
         "flight_owned=0 top_owned=0 rails_dirty=0 release_sent=1")
deferred = cycle.replace("pg_fault=none pg_first=none pg_last=none pg_reads=0 pg_error=0",
                         "pg_fault=first-off pg_first=p0s1r0 pg_last=p0s1r0 pg_reads=24 pg_error=-11")
assert "первый сбой first-off" in " ".join(summary([deferred, "result=ok"]))
assert "СТОП." in " ".join(summary([deferred, "result=ok"], cycle=True))
stop = off + " lk_header=ok lk_bank=ok lk_slots=ok lk_nc=ok lk_cache=ok"
entries = {"md-power-before": idle, "md-power-after": cycle,
           "ccif-run": probe + "\n" + stop, "md-after": stop}
assert not v134("ccif", entries)[2]
for a, b in (("held=0", "held=1"), ("pg_now=off", "pg_now=p0s1r0"),
             ("last_reads=2", "last_reads=25"), ("release_sent=1", "release_sent=0"),
             ("path=running", "path=PRIVATE_TOKEN"), ("pg_fault=none", "pg_fault=stop-pg"),
             ("active=0", "active=0 active=0"), ("delay_step=first-off", "delay_step=none")):
    _, lines, bad = v134("ccif", {**entries, "md-power-after": cycle.replace(a, b)})
    assert bad and "PRIVATE_TOKEN" not in " ".join(lines) and "HS1/HS2 и последующая" not in " ".join(lines)
assert v134("ccif", {k: v for k, v in entries.items() if k != "md-power-before"})[2]
assert not v134("md-power", {"md-after": stop, "md-power-after": cycle})[2]


def v135(mode, entries):
    return v134(mode, entries, b"0.13.5")


initial = idle + (" handoff_pg=none handoff_proof=none handoff_reads=0 handoff_error=0"
                  " fault_proof=none last_proof=none now_proof=on")
returned = (cycle.replace("last_first=off last_end=off", "last_first=p0s1r0 last_end=p0s1r0")
            .replace("pg_now=off", "pg_now=p0s1r0") +
            " handoff_pg=p0s1r0 handoff_proof=isolated handoff_reads=2 handoff_error=0"
            " fault_proof=none last_proof=isolated now_proof=isolated")


def check_boot_readback():
    assert not reader.report.pg_fields_valid(reader.report.fields([initial], "md_power="), True, True)
    for sample, label, valid in ((initial, "none", True), (initial, "readback-1", False),
                                 (returned, "readback-1", True), (returned, "readback-0", True),
                                 (returned, "none", False), (returned, "service-error", False),
                                 (returned, "PRIVATE_TOKEN", False)):
        rows = [sample + " boot_reply=" + label, "result=ok"]
        out = " ".join(summary(rows, qualified=True, boot_required=True))
        assert ("СТОП." not in out) == valid and "PRIVATE_TOKEN" not in out, out
    for label, errno in (("unexpected", "-71"), ("service-error", "-5")):
        failed = returned.replace("step=post-release first_fail=none first_error=0",
                                  "step=boot-up first_fail=boot-up first_error=" + errno)
        rows = [failed + " boot_reply=" + label, "result=ok"]
        out = " ".join(summary(rows, qualified=True, boot_required=True, cycle=True, first=True))
        assert "СТОП." in out and label in out, out


check_boot_readback()
confirmed = stop + " probe_hs1=1 probe_reply=1 probe_hs2=1 early_sys=3 sys_sent=3 hif_wake_error=0"
fs14 = (" requests=8 replies=8 missing=1 denied=0 unsupported=0 nv_write_ops=2 "
        "protect_ops=3 protect_write_ops=1 first_failed_op=4097 first_failed_result=-9")
receipt14 = confirmed + " hs1_missing=-1 dma_mode=none sbp_source=nvm md_profile=eea155 eea_pack=1"
for excerpt, bad_fs in ((fs14, False), ("", True), (fs14.replace("replies=8", "replies=7"), True),
                        (fs14.replace("protect_ops=3", "protect_ops=0"), True),
                        (fs14.replace("4097", "4096"), True),
                        (fs14.replace("4097", "PRIVATE_TOKEN"), True),
                        (fs14.replace("4097", "65535"), False),
                        (fs14.replace("-9", "0"), True), (fs14 + " protect_ops=1", True)):
    details, rejected = reader.ccif_summary([probe + excerpt, receipt14, "result=ok"],
                                            [receipt14, "result=ok"], True, True)
    assert rejected == bad_fs and "PRIVATE_TOKEN" not in " ".join(details), details
cycle135 = {"md-power-before": initial, "md-power-after": returned,
            "ccif-run": probe + "\n" + confirmed, "md-after": confirmed}
assert not v135("ccif", cycle135)[2]
cycle14 = {"md-power-before": initial + " boot_reply=none",
           "md-power-after": returned + " boot_reply=readback-1",
           "ccif-run": probe + fs14 + "\n" + receipt14, "md-after": receipt14}
assert not v134("ccif", cycle14, b"0.14")[2]
assert not v134("ccif", cycle14, b"0.15")[2]
assert not v134("ccif", cycle14, b"0.16")[2]
assert v134("ccif", cycle135, b"0.14")[2]
for name, old, new in [("md-after", "sbp_source=nvm", "sbp_source=error"),
                       ("md-after", "hs1_missing=-1", "hs1_missing=9"),
                       ("md-power-after", "readback-1", "unexpected"),
                       ("md-power-before", " boot_reply=none", ""),
                       ("ccif-run", "requests=8", "requests=9")]:
    assert v134("ccif", {**cycle14, name: cycle14[name].replace(old, new)}, b"0.14")[2]
assert v134("ccif", cycle135)[2]
assert v135("ccif", entries)[2]
normal_off = returned.replace("p0s1r0", "off").replace("isolated", "off")
assert not v135("ccif", {**cycle135, "md-power-after": normal_off})[2]
for a, b in (("handoff_pg=p0s1r0", "handoff_pg=p1s0r0"), ("handoff_reads=2", "handoff_reads=1"),
             ("now_proof=isolated", "now_proof=off"), ("last_proof=isolated", "last_proof=provider"),
             ("handoff_proof=isolated", "handoff_proof=owner"), ("now_proof=isolated", "now_proof=PRIVATE_TOKEN"),
             ("now_error=0", "now_error=-11"), ("handoff_error=0", "handoff_error=-11")):
    _, lines, bad = v135("ccif", {**cycle135, "md-power-after": returned.replace(a, b)})
    assert bad and "PRIVATE_TOKEN" not in " ".join(lines)
for a, b in (("probe_hs1=1", "probe_hs1=0"), ("probe_reply=1", "probe_reply=0"),
             ("probe_hs2=1", "probe_hs2=0"), ("early_sys=3", "early_sys=2"),
             ("sys_sent=3", "sys_sent=0"), ("hif_wake_error=0", "hif_wake_error=-5")):
    wrong = confirmed.replace(a, b)
    assert v135("ccif", {**cycle135, "md-after": wrong, "ccif-run": probe + "\n" + wrong})[2]

wifi_idle = ("state=off bound=1 driver=1 registered=0 grant=0 power=0 stage=0 "
             "driver_error=0 error=0 cleanup=0 reset=-61 recoveries=0 parked=0 resumes=0 "
             "attempt=0 first_step=none first_error=0 first_driver=0 nv_step=none nv_error=0 ")
checked = wifi_idle.replace("attempt=0", "attempt=1") + (
    "cal_mode=check cal_check=ok cal_detail=ok cal_path=range")
checks = {"wifi-before": wifi_idle + "cal_mode=none cal_check=unread cal_detail=none cal_path=none",
          "wifi-cal": checked, "wifi-after": checked}
assert not v134("wifi-cal", checks)[2]
for key in ("power", "grant", "first_error", "cleanup", "driver_error"):
    assert v134("wifi-cal", {**checks, "wifi-after": checked.replace(" "+key+"=0", " "+key+"=1")})[2]
for detail in ("fem_overlap", "PRIVATE_TOKEN"):
    mismatch = checked.replace("cal_check=ok cal_detail=ok cal_path=range",
                               "cal_check=failed cal_detail=" + detail + " cal_path=none")
    _, lines, bad = v134("wifi-cal", {**checks, "wifi-cal": mismatch})
    assert bad and ("PRIVATE_TOKEN" not in " ".join(lines))
    if detail == "fem_overlap":
        assert detail in " ".join(lines)
closed = checked.replace("cal_mode=check", "cal_mode=start").replace("attempt=1", "attempt=2")
running = closed.replace("state=off", "state=on").replace("registered=0 grant=0 power=0",
                                                          "registered=1 grant=1 power=1")
session = {"wifi-before": checked, "wifi-start": running, "wifi-running": running,
           "wifi-stop": closed, "wifi-final": closed, "wifi-after": closed}
assert not v134("wifi", session)[2]
assert v134("wifi", {**session, "wifi-final": checked})[2]
assert v134("wifi", {**session, "wifi-start": running.replace("range", "tail")})[2]

# No inference of an EEA tail subtype from older records.
old_tail = {key: value.replace("cal_path=range", "cal_path=tail") for key, value in checks.items()}
assert not v134("wifi-cal", old_tail)[2]
assert v135("wifi-cal", old_tail)[2]
for path, subtype in (("plain", "none"), ("range", "none"), ("tail", "marker"),
                      ("tail", "records"), ("both", "records")):
    entry = {key: value.replace("cal_path=range", "cal_path="+path) + " cal_tail=" +
             ("none" if key == "wifi-before" else subtype) for key, value in checks.items()}
    active = {key: value.replace("cal_path=range", "cal_path="+path) + " cal_tail="+subtype
              for key, value in session.items()}
    assert not v135("wifi-cal", entry)[2]
    assert not v135("wifi", active)[2]
    for bad_type in ("PRIVATE_TOKEN", "marker" if subtype == "none" else "none"):
        altered = active["wifi-stop"].replace("cal_tail="+subtype, "cal_tail="+bad_type)
        _, note, bad = v135("wifi", {**active, "wifi-stop": altered})
        assert bad and "PRIVATE_TOKEN" not in " ".join(note)
assert set(reader.report.WIFI_DRIVER) == set(range(71))
failure = (checked.replace("first_step=none first_error=0 first_driver=0",
                           "first_step=gen4m first_error=-74 first_driver=38") +
           " cal_tail=none")
assert "передача секций N9" in " ".join(reader.report.wifi_summary([failure], True))

# A WMT session alone cannot prove a fresh pool check or in-band replies.
mem_idle = "wlan_emi=idle action=none origin=none detail=none error=0 ack=0 lock=none checks=0 fault=0"
mem_verified = "wlan_emi=ready action=verify origin=driver detail=ok error=0 ack=3 lock=requested checks=1 fault=0"
active = {key: value + " cal_tail=none" for key, value in session.items()}
memory = {**active, "wifi-memory-before": mem_idle, "wifi-memory-after": mem_verified}
window = b"BL8000 Wi-Fi SW-WFDMA window: register=0xab713400 offset=0x713400 size=0x1908\n"
assert not v134("wifi", active, b"0.13.6", {
    "wifi-window.log": b"[   54.500639] " + window, "wifi-tx.log": b"legacy\n"})[2]
tx = ["attempt=2"]
for seq in (1, 2):
    for point, done in (("published", 0), ("reply", 1)):
        tx.append(f"point={point} seq={seq} set_query=0 port=3 cidx={seq} didx={seq-1+done} "
                  f"idx={seq-1} done={done} base_match=1 count_match=1 bus_failed=0")
trace = {"wifi-tx.log": ("\n".join(tx)+"\n").encode(), "wifi-reset.log": b"", "wifi-window.log": window}
assert not v134("wifi", memory, b"0.13.7", trace)[2]
assert v134("wifi", active, b"0.13.7", trace)[2]
assert v134("wifi", memory, b"0.13.7")[2]
visible = mem_verified.replace("origin=driver", "origin=existing").replace(
    "ack=3 lock=requested", "ack=0 lock=visible")
assert not v134("wifi", {**memory, "wifi-memory-after": visible}, b"0.13.7", trace)[2]
for change in ("fault=1", "ack=2", "lock=none", "checks=0", "checks=2", "action=bind",
               "error=-5", "detail=PRIVATE_TOKEN", "wlan_emi=blocked"):
    subject = change.split("=", 1)[0] + "="
    row = " ".join(change if x.startswith(subject) else x for x in mem_verified.split())
    _, out, bad = v134("wifi", {**memory, "wifi-memory-after": row}, b"0.13.7", trace)
    assert bad and "PRIVATE_TOKEN" not in " ".join(out)
for a, b in [(b"attempt=2", b"attempt=1"), (b"seq=2", b"seq=1"), (b"port=3", b"port=4"),
             (b"point=reply", b"point=timeout"), (b"cidx=1", b"cidx=0"),
             (b"done=1", b"done=PRIVATE_TOKEN"), (b"base_match=1", b"base_match=0")]:
    bad_trace = {**trace, "wifi-tx.log": trace["wifi-tx.log"].replace(a, b)}
    _, out, bad = v134("wifi", memory, b"0.13.7", bad_trace)
    assert bad and "PRIVATE_TOKEN" not in " ".join(out)
assert v134("wifi", memory, b"0.13.7", {**trace, "wifi-reset.log": b"reset\n"})[2]
assert v134("wifi", memory, b"0.13.7", {**trace, "wifi-window.log": window + window})[2]

# 0.13.8 exposes the current AXI assignment separately from the EMI rule.
mem8 = {**active, "wifi-memory-before": mem_idle + " pool=none chunks=0",
        "wifi-memory-after": mem_verified + " pool=platform chunks=5"}
assert not v134("wifi", mem8, b"0.13.8", trace)[2]
assert v134("wifi", memory, b"0.13.8", trace)[2]
assert v134("wifi", mem8, b"0.13.7", trace)[2]
for source in ("driver", "platform"):
    after = mem_verified + f" pool={source} chunks=5"
    row = {**mem8, "wifi-memory-after": after}
    assert not v134("wifi", row, b"0.13.8", trace)[2]
    again = {**row, "wifi-memory-before": after,
             "wifi-memory-after": after.replace("checks=1", "checks=2")}
    assert not v134("wifi", again, b"0.13.8", trace)[2]
    for change in ("chunks=0", "chunks=4", "pool=none", "pool=PRIVATE_TOKEN", "pool=driver pool=platform"):
        key = change.split("=", 1)[0] + "="
        wrong = " ".join(change if w.startswith(key) else w for w in after.split())
        _, note, bad = v134("wifi", {**row, "wifi-memory-after": wrong}, b"0.13.8", trace)
        assert bad and "PRIVATE_TOKEN" not in " ".join(note)
assert v134("wifi", {**again, "wifi-memory-before": after.replace("platform", "driver")}, b"0.13.8", trace)[2]
# Bind refusal must not be labelled a TX timeout or a successful pool check.
early = wifi_idle.replace("attempt=0", "attempt=2").replace(
    "first_step=none first_error=0 first_driver=0", "first_step=bind first_error=-16 first_driver=58")
early += "cal_mode=start cal_check=unread cal_detail=none cal_path=none cal_tail=none"
aborted = {"wifi-before": mem8["wifi-before"], "wifi-start": early, "wifi-after": early,
           "wifi-memory-before": mem8["wifi-memory-before"],
           "wifi-memory-after": mem8["wifi-memory-before"]}
_, note, bad = v134("wifi", aborted, b"0.13.8", {"wifi-tx.log": b"attempt=2\n"})
assert bad and "проверка владельца" in " ".join(note)
assert "ожидание ответа не начиналось" in " ".join(note).lower()
assert "повторно сверены" not in " ".join(note)

# Classify a complete N9 receipt and keep early/mismatched attempts closed.
receipt = ("wlan_caps=ready attempt=2 firmware=v10 profile=n9 count=20 bytes=476 "
           "sku=0 phy=1 mac=1 mismatch=0 domain=queued queued=5 ch2=11 ch5=0")
normal9 = {**mem8, "wifi-caps": receipt}
assert not v134("wifi", normal9, b"0.13.9", trace)[2]
assert not v134("wifi", {**mem8, "wifi-caps": receipt.replace("v10", "eea")}, b"0.13.9", trace)[2]
assert v134("wifi", mem8, b"0.13.9", trace)[2]
sku_row = receipt.replace("profile=n9", "profile=sku").replace("sku=0", "sku=1").replace("queued=5", "queued=1")
assert not v134("wifi", {**mem8, "wifi-caps": sku_row}, b"0.13.9", trace)[2]
for key, changed in (
        ("ready", "format"), ("ready", "unsupported"), ("attempt=2", "attempt=1"),
        ("v10", "PRIVATE_TOKEN"), ("v10", "none"), ("n9", "none"),
        ("count=20", "count=19"), ("bytes=476", "bytes=480"), ("sku=0", "sku=1"),
        ("phy=1", "phy=0"), ("mac=1", "mac=0"), ("mismatch=0", "mismatch=19"),
        ("domain=queued", "domain=error"), ("queued=5", "queued=4"), ("ch2=11", "ch2=0"),
        ("ch5=0", "ch5=26"), ("ch5=0", "ch5=0 ch5=0")):
    _, text9, bad = v134("wifi", {**mem8, "wifi-caps": receipt.replace(key, changed)}, b"0.13.9", trace)
    assert bad and "PRIVATE_TOKEN" not in " ".join(text9)


# Explicit connection modes. The four client rows describe one attempt.
# Test both the post-cleanup presentation and the independent progress.
def join_record(**updates):
    values = {field: 0 for field in reader.JOIN_COUNTERS}
    values.update(updates)
    return ("wlan_join=1 attempt=2 first=none error=0 " +
            " ".join(f"{k}={v}" for k, v in values.items()))


def connected(mode):
    return "\n".join((
        f"wlan=online profile={mode} internet=0 up=1 associated=1 dhcp=1 address=1 subnet=1 default=0 dns=none error=0 cleanup=0",
        f"wlan_attempt=2 mode={mode} phase=online step=online selected=1 up=1 last=COMPLETED peak=COMPLETED "
        "samples=10 carrier=1 associated=1 dhcp=1 lease=bound address=1",
        "wlan_time_ms=4200 setup=200 join=3000 dhcp=1000 cleanup=0",
        "wlan_events=1 scan=1 results=1 scan_fail=0 not_found=0 auth_reject=0 assoc_reject=0 disabled=0 connected=1 lost=0",
    ))


for join_profile in ("wpa2", "wpa3"):
    sae = int(join_profile == "wpa3")
    run = {**normal9, "wifi-join-before": join_record(),
           "wifi-client": connected(join_profile), "wifi-link": connected(join_profile),
           "wifi-join": join_record(open=1, down=1, scan=1, scan_ok=1, scan_done=1, bss=2,
                                    connect=1, policy=1, infra=1, auth_mode=1, cipher=1, submitted=1,
                                    search=1, channel=1, queued=1, ch_event=1, grant=1, auth=1-sae,
                                    auth_rx=1-sae, external=sae, ext_tx=sae, ext_rx=sae, ext_reply=sae,
                                    assoc=1, assoc_rx=1, media=1, lost=1, eapol_rx=2, eapol_tx=2,
                                    key=2, key_done=1)}
    join_mode = "wifi-" + join_profile
    _, desc, bad = v134(join_mode, run, b"0.13.10", trace)
    assert not bad and "дважды" in " ".join(desc)
    for name, old, altered in [
            ("wifi-join-before", "open=0", "open=1"),
            ("wifi-join", "attempt=2", "attempt=3"),
            ("wifi-join", "grant=1", "grant=0"),
            ("wifi-join", "key=2", "key=0"),
            ("wifi-join", "key_done=1", "key_done=1 key_done=1"),
            ("wifi-join", "auth_done=0", "auth_done=65536"),
            ("wifi-join", "first=none", "first=PRIVATE_TOKEN"),
            ("wifi-client", "wlan_attempt=2", "wlan_attempt=3"),
            ("wifi-client", "mode="+join_profile, "mode=PRIVATE_TOKEN"),
            ("wifi-client", "peak=COMPLETED", "peak=PRIVATE_TOKEN"),
            ("wifi-client", "step=online", "step=PRIVATE_TOKEN"),
            ("wifi-client", "results=1", "results=1 ssid=PRIVATE_TOKEN"),
            ("wifi-client", "internet=0", "internet=1"),
            ("wifi-client", "cleanup=0", "cleanup=-1"),
            ("wifi-link", "dhcp=1 ", "dhcp=0 "),
            ("wifi-link", "wlan_time_ms=4200", "wlan_time_ms=3000")]:
        assert old in run[name]
        _, desc, bad = v134(join_mode, {**run, name: run[name].replace(old, altered)}, b"0.13.10", trace)
        assert bad and "PRIVATE_TOKEN" not in " ".join(desc)
    assert v134(join_mode, normal9, b"0.13.10", trace)[2]
    try:
        v134(join_mode, run, b"0.13.9", trace)
    except ValueError:
        pass
    else:
        raise AssertionError("join mode was accepted on an older kernel")

off = "wlan=off profile=none internet=0 up=0 associated=0 dhcp=0 address=0 subnet=0 default=0 dns=none error=-110 cleanup=0"
wait = ("wlan_attempt=2 mode=wpa2 phase=joining step=join selected=1 up=1 last=SCANNING peak=ASSOCIATING "
        "samples=44 carrier=0 associated=0 dhcp=0 lease=none address=0")
ev = "wlan_events=1 scan=2 results=2 scan_fail=0 not_found=0 auth_reject=0 assoc_reject=0 disabled=0 connected=0 lost=0"
waiting = [off, wait, "wlan_time_ms=30100 setup=100 join=30000 dhcp=0 cleanup=200", ev]
pending = {"wifi-join-before.log": [join_record()], "wifi-client.log": waiting,
           "wifi-join.log": [join_record(open=1, down=1, connect=1, submitted=1, channel=1, queued=1)]}
hint = " ".join(reader.wifi_join_summary(pending, "wpa2", 2))
assert "подтверждения канала" in hint and "СТОП." in hint
leasing = [off, "wlan_attempt=2 mode=wpa2 phase=dhcp step=lease selected=1 up=1 last=COMPLETED peak=COMPLETED "
           "samples=55 carrier=1 associated=1 dhcp=1 lease=deconfig address=0",
           "wlan_time_ms=22000 setup=100 join=3900 dhcp=18000 cleanup=200", ev]
hint = " ".join(reader.wifi_join_summary({**pending, "wifi-client.log": leasing,
                                        "wifi-join.log": [run["wifi-join"]]}, "wpa2", 2))
assert "Запуск DHCP был" in hint and "СТОП." in hint
assert not v134("wifi", normal9, b"0.13.10", trace)[2]
assert v134("wifi", mem8, b"0.13.10", trace)[2]



# A clean refusal at wifi-preflight has no new V2, TX or client receipts.
classify = reader.wifi_skipped
preflight = {"gpu-before", "wifi-before", "md-before", "power-before",
             "charge-before", "gpu-limits", "wifi-after", "heat-after", "wifi-memory-after", "wifi-caps"}
codes = dict.fromkeys(preflight, 0)
rows = {key + ".log": ["sample"] for key in preflight}
rows["gpu-limits.log"] = ["thermal_valid=1 inhibit=0 error=0"]
rows["wifi-before.log"] = rows["wifi-after.log"] = [normal9["wifi-after"]]
halt = {"result": "1", "last": "gpu-limits", "signal": "0", "cleanup_failed": "0"}
assert classify(rows, codes, [], halt)
assert not classify({k: row for k, row in rows.items() if k != "heat-after.log"}, codes, [], halt)
assert classify(rows, codes, [], {**halt, "last": "wifi-preflight"})
assert not classify(rows, codes, ["begin=wifi-start uptime_s=10"], halt)
assert not classify(rows, {**codes, "gpu-limits": 1}, [], halt)
assert not classify(rows, codes, [], {**halt, "result": "0"})
assert not classify(rows, codes, [], {**halt, "cleanup_failed": "1"})
assert not classify({**rows, "wifi-after.log": ["state=off"]}, codes, [], halt)
assert not classify({**rows, "wifi-start.log": ["error=-1"]}, codes, [], halt)
assert not classify({**rows, "gpu-limits.log": ["thermal_valid=1 inhibit=1 error=0"]},
                    codes, [], halt)

# A profile scan never claims an association. Refuse spliced or cross-mode data.
passive = {**normal9, "wifi-join-before": join_record(),
           "wifi-join": join_record(open=1, down=1, scan=1, scan_ok=1, scan_done=1, bss=6),
           "wifi-profile": ("wifi_profile=1 attempt=2 hits=1 two=1 five=0 rsn=1 "
                            "group_ccmp=0 group_tkip=1 pair_ccmp=1 psk=1 sae=0 pmf=0 "
                            "wpa2=0 wpa3=0 unclear=0")}
_, description, bad = v134("wifi-profile", passive, b"0.13.10", trace)
assert not bad and any("групповым TKIP" in text for text in description)
for name, old, altered in (
        ("wifi-profile", "attempt=2", "attempt=4"),
        ("wifi-profile", "two=1", "two=0"),
        ("wifi-profile", "wpa2=0", "wpa2=1"),
        ("wifi-profile", "hits=1", "hits=PRIVATE_TOKEN"),
        ("wifi-profile", "psk=1", "psk=1 psk=1"),
        ("wifi-profile", "unclear=0", "unclear=0 ssid=PRIVATE_TOKEN"),
        ("wifi-join", "connect=0", "connect=1"),
        ("wifi-join", "aborted=0", "aborted=1"),
        ("wifi-join-before", "open=0", "open=1")):
    assert old in passive[name]
    _, desc, bad = v134("wifi-profile", {**passive, name: passive[name].replace(old, altered)},
                        b"0.13.10", trace)
    assert bad and "PRIVATE_TOKEN" not in " ".join(desc)
for mode, version, other in (("wifi-profile", b"0.13.9", {}),
                             ("wifi-wpa2", b"0.13.10", {}),
                             ("wifi-profile", b"0.13.10", {"wifi-client": connected("wpa2")})):
    try:
        v134(mode, {**passive, **other}, version, trace)
    except ValueError:
        pass
    else:
        raise AssertionError("wrong version or cross-mode profile data accepted")


# 0.13.11 keeps the individual cipher fixed in all station modes.
def group_record(legacy=False, active=False):
    counts = dict.fromkeys(reader.GROUP_COUNTERS, 0)
    if active:
        counts["gtk_tkip" if legacy else "gtk_ccmp"] = 1
    return "".join(f" {k}={v}" for k, v in counts.items())


for name in ("wpa2", "wpa3", "wpa2-group-tkip"):
    legacy = name == "wpa2-group-tkip"
    sae = int(name == "wpa3")
    ciphers = "wlan_security=verified pairwise=ccmp group=" + ("tkip" if legacy else "ccmp")
    record = connected(name) + "\n" + ciphers
    kernel11 = join_record(open=1, down=1, connect=1, submitted=1, grant=1,
                           external=sae, ext_reply=sae, media=1, eapol_rx=2, eapol_tx=2, key=2)
    current11 = {**normal9, "wifi-join-before": join_record()+group_record(),
                 "wifi-client": record, "wifi-link": record,
                 "wifi-join": kernel11+group_record(legacy, True)}
    mode11 = "wifi-" + name
    assert not v134(mode11, current11, b"0.13.11", trace)[2]
    assert not v134(mode11, current11, b"0.13.12", trace)[2]
    for step11, value11 in (
            ("wifi-client", record.replace("pairwise=ccmp", "pairwise=tkip")),
            ("wifi-client", connected(name)),
            ("wifi-link", record.replace("verified", "pending")),
            ("wifi-join", kernel11 + group_record(not legacy, True)),
            ("wifi-join", kernel11 + group_record()),
            ("wifi-join", current11["wifi-join"].replace("gtk_mic=0", "gtk_mic=1"))):
        assert v134(mode11, {**current11, step11: value11}, b"0.13.11", trace)[2]
        assert v134(mode11, {**current11, step11: value11}, b"0.13.12", trace)[2]
    if legacy:
        try:
            v134(mode11, current11, b"0.13.10", trace)
        except ValueError:
            pass
        else:
            raise AssertionError("legacy group accepted without the new driver")

profile11 = {**passive,
             "wifi-join-before": passive["wifi-join-before"] + group_record(),
             "wifi-join": passive["wifi-join"] + group_record(),
             "wifi-profile": passive["wifi-profile"].replace("wifi_profile=1", "wifi_profile=2") + " mixed=1"}
_, res11, bad11 = v134("wifi-profile", profile11, b"0.13.11", trace)
assert not bad11 and any("wpa2-group-tkip" in line for line in res11)
assert v134("wifi-profile", {**profile11, "wifi-profile": profile11["wifi-profile"].replace(
    "group_tkip=1", "group_tkip=0")}, b"0.13.11", trace)[2]

# A live cellular snapshot is passive. It must not be interpreted as a
# failed shutdown, mix two boots or leak subscriber text into the summary.
def cell_reports():
    power = (initial.replace("path=none step=none", "path=running step=post-release")
             .replace("active=0 adopted=0", "active=1 adopted=1")
             .replace(" held=0 ", " held=1 ").replace("release_sent=0", "release_sent=1")
             + " boot_reply=readback-1")
    md = (receipt14.replace("stage=stopped state=1 ready=0 prepared=0 fs=0 power=0",
                           "stage=ready state=4 ready=1 prepared=1 fs=1 power=1")
          .replace("grant=0", "grant=1").replace("dma_mode=none", "dma_mode=eea")
          .replace("dma_check=emi-swlock-shape dma_error=-95", "dma_check=eea-visible dma_error=0"))
    service = ("radio=attached primary=1 session=1 malformed=0 stray=0 ccif_only=0\n"
               "slot=1 card=ready generation=2 cs=1 ps=1 eps=1 nr=0 ims=1 rings=1\n"
               "slot=2 card=absent generation=3 cs=-1 ps=-1 eps=-1 nr=-1 ims=-1 rings=0\n"
               "cell_ims=1 slot=1 ims_reg=1 ims_enabled=1 vops=1 voice_cap=1 sms_cap=1 bearer_error=0\n"
               "cell_sms=1 slot=1 enabled=1 failure=0 mode_unknown=0 ack_errors=0\n"
               "cell_ims=2 slot=2 ims_reg=-1 ims_enabled=-1 vops=-1 voice_cap=-1 sms_cap=-1 bearer_error=0\n"
               "cell_sms=2 slot=2 enabled=0 event_ready=0\n"
               "voice=closed local_pcm=0\n"
               "cell_data=configured slot=1 contexts=2 routes=3 resolver=1 error=0 cleanup=0 uncertain=0")
    cell = {"md-before": md, "md-after": md, "md-power-after": power, "cell-service": service}
    fs = {"cell-fs.log": ("fs_snapshot=last fs_error=0 nv_indexed=5 nv_fetched=1" + fs14 + "\n").encode()}
    _, lines, bad = v134("cell", cell, b"0.14", fs)
    assert not bad and "SIM 1" in " ".join(lines), lines
    for source, label in (("manual", "вручную"), ("manual-one", "один канал"),
                          ("es3g", "Два канала"), ("PRIVATE_TOKEN", "")):
        tagged = service.replace("primary=1 ", "primary=1 primary_source=" + source + " ")
        _, messages, rejected = v134("cell", {**cell, "cell-service": tagged}, b"0.14", fs)
        assert rejected == (not label) and label in " ".join(messages)
        assert "PRIVATE_TOKEN" not in " ".join(messages)
    for file, old, new in (("md-after", "session=1", "session=3"),
                           ("md-power-after", "active=1", "active=0"),
                           ("cell-service", "session=1", "session=2"),
                           ("cell-service", "ims_reg=1", "ims_reg=0"),
                           ("cell-service", "card=ready", "card=PRIVATE_TOKEN"),
                           ("cell-service", "routes=3", "routes=0"),
                           ("cell-service", "enabled=1 failure=0", "enabled=1 failure=1"),
                           ("cell-service", "cell_data=configured", "cell_data=PRIVATE_TOKEN")):
        assert old in cell[file]
        _, lines, bad = v134("cell", {**cell, file: cell[file].replace(old, new)}, b"0.14", fs)
        assert bad and "PRIVATE_TOKEN" not in " ".join(lines), lines
    assert v134("cell", cell, b"0.14")[2]
    fails(v134, "snapshot", cell, b"0.14", fs)
    fails(v134, "cell", cell, b"0.13.12", fs)
    idle_md = {**cell, "md-before": receipt14, "md-after": receipt14, "cell-service": "radio=offline",
               "md-power-after": returned + " boot_reply=readback-1"}
    assert not v134("cell", idle_md, b"0.14", {"cell-fs.log": b"fs_snapshot=none\n"})[2]


cell_reports()
