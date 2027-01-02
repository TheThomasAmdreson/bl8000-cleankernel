#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Sanitized old/new captures, incomplete sensor streams and unlike power samples."""
from pathlib import Path
import sys

here = Path(__file__).resolve().parent
sys.path.insert(0,str(here.parents[4] / "scripts/bl8000"))
import bench_report as report

old = """BL8000 snapshot v1
kernel=4.19.191-bl8000-0.5
uptime_s=492.15
--- phone history ---
t_ms=1234 uid=PRIVATE_TOKEN
--- phone heat ---
cable   attach=1 online=1 detected=1 type=1
speed    high-speed
--- phone display ---
actual    255
bl_power    0
--- phone touch ---
dt=ok bus=spi1 cs=0 max_hz=10000000 sample=gpio irq14=0/0/0/1 reset25=0/1/0/0 avdd110=0/1/0/0 spi_mux=1/1/1/1
running=0 step=lines error=-67 lit=1 pid=00000000
--- phone storage ---
--- phone battery ---
voltage_uv=3852000 current_ua=-149400 temp_decic=271 voltage_err=0 current_err=0 temp_err=0
--- phone charger ---
state=progress ichg_set_ua=500000 aicr_set_ua=500000 thermal_regulation=0
--- phone sensors ---
scp=online sent=11 replies=10 blocked=0
accel id=0 model=icm4n607_acc info=ok iio=0 sample=none hf_div=1000 err=-61 remote=0 iio_err=0
end missing_sections=0"""
log = ["couldn't disable: -1"] * 28 + ["serial=PRIVATE_TOKEN","Failed to get hci_rst: -517",
                                      "ufshcd-mtk Regulator capability was not set, actvIccLevel=0"]
out, pre = report.describe(old.splitlines(), log)
out = "\n".join(out)
assert '−61' in out and 'GPIO25' in out and 'PRIVATE' not in out
assert 'регулятор — 28' in out and '-0.575' in out and '-149.4' in out
assert 'параметрах питания UFS — 1' in out and 'сбои чтения' not in out
assert pre.power is None and 'Измерения входа USB нет' in out
assert 'не подтверждена' in out
bound = ['UFS controller 11270000.ufshci bound to ufshcd-mtk.', 'host=0 state=running',
         *(f"  lun={i} type=0 state=running block_dir=absent" for i in range(3)), 'result=ok']
assert 'в состоянии running' in report.storage_line(bound)
for incomplete in (bound[:-1], bound[1:], bound[:3]+bound[4:], bound+[bound[2]],
                   [x.replace('lun=2', 'lun=1') for x in bound],
                   [x.replace('state=running', 'state=blocked') for x in bound]):
    assert 'не подтверждена' in report.storage_line(incomplete)
for bad in ('', old[5:], old+'\n'+old, old.replace('--- phone touch ---', '--- phone storage ---')):
    try:
        report.describe(bad.splitlines())
    except ValueError:
        pass
    else:
        raise AssertionError('accepted invalid report')

current = old.replace('-0.5\n','-0.5.1\n').replace('scp=online','scp=online epoch=3').replace('--- phone heat ---',
    '--- phone heat ---\nUSB profile   profile=dt layout=bl8000 phys=2 u3_drd=1 u3_mask=0')
current = current.replace('running=0 step=lines error=-67 lit=1 pid=00000000',
    'running=1 step=running error=0 lit=1 pid=78071c05 backend=spi1 iram=probe verified=90624 frames=123 rejected=0 blocked=0')
current = current.replace('end missing_sections=0',"""--- boot counters ---
log_rows=312 rail_refused=0 pmic_link=0 mt6360_meta=0 ufs_reset=0 ufs_limits=0 ufs_icc_error=0 ufs_fixed=1 usb_dummy=0 ili_boot=1 usb_fault=0 severe=0
--- phone usb-meter ---
stage=ok error=0 blocked=0 die_c=38 vbus_uv=4950000 ibus_ua=400000 online=1
result=ok
end missing_sections=0""")
lines, a=report.describe(current.splitlines())
assert '90 624' in '\n'.join(lines) and a.power==1.98
assert 'сбои чтения' not in '\n'.join(lines)
assert 'сбои чтения' in '\n'.join(report.describe(current.replace('ufs_icc_error=0','ufs_icc_error=1').splitlines())[0])
for bad in ('pid=78071c04', 'step=irq-fault', 'verified=512', 'iram=off'):
    key=bad.split('=')[0]
    previous={'pid':'78071c05','step':'running','verified':'90624','iram':'probe'}[key]
    assert '90 624' not in '\n'.join(report.describe(current.replace(key+'='+previous,bad).splitlines())[0])
hs = current.replace('profile=dt layout=bl8000 phys=2 u3_drd=1 u3_mask=0',
                     'profile=usb2 layout=bl8000 phys=1 u3_drd=0 u3_mask=1').replace('400000 online','300000 online')
_, b=report.describe(hs.splitlines())
assert '-0.495' in report.compare(a,b)
assert '-0.495' in report.compare(b,a)
for incompatible in (hs.replace('255','90'),hs.replace('u3_drd=0','u3_drd=1'),
                     hs.replace('500000','300000'),hs.replace('attach=1','attach=0'),
                     hs.replace('thermal_regulation=0','thermal_regulation=1'),current):
    assert 'не выполняется' in report.compare(a,report.describe(incompatible.splitlines())[1])
assert 'не выполняется' in report.compare(b,report.describe(current.replace('phys=2','phys=1').splitlines())[1])
assert 'Не хватает' in report.compare(a,pre)
for bad in ('blocked=1','error=-110','stage=restore'):
    assert report.describe(current.replace('stage=ok error=0 blocked=0',bad).splitlines())[1].power is None
captures=[]
for key in report.NAMES:
    axes="0,1,-1" if key in report.NAMES[:3] else "0"
    captures.append(f"--- phone sensors sample {key} ---\nscp=online epoch=3 active=-1 last=0 stop_err=0 blocked=0 fifo=1 fifo_err=0 stream_err=0\n"
                    f"{key} model=example info=ok sample=ok err=0 remote=0 source=fifo stamp_state=ok stamp=40 raw={axes}\nresult=ok")
series=current.replace('end missing_sections=0','\n'.join(captures)+'\nend missing_sections=0')
assert '5 из 5' in '\n'.join(report.describe(series.splitlines())[0])
denied=current.replace('end missing_sections=0','--- sensor series ---\nseries_stopped=preflight\nend missing_sections=1')
assert 'не начинался' in '\n'.join(report.describe(denied.splitlines())[0])
resumed=series.replace('epoch=3 active=-1','epoch=4 active=-1',1)
assert 'Сеанс SCP изменился' in '\n'.join(report.describe(resumed.splitlines())[0])
assert '5 из 5' not in '\n'.join(report.describe(resumed.splitlines())[0])
for bad in ('stamp=0','source=direct','stop_err=-110','raw=bad','stream_err=-110','fifo=0'):
    key=bad.split('=')[0]
    previous={'stamp':'40','source':'fifo','stop_err':'0','raw':'0,1,-1','stream_err':'0','fifo':'1'}[key]
    assert '5 из 5' not in '\n'.join(report.describe(series.replace(key+'='+previous,bad).splitlines())[0])
print('Offline BL8000 summary: 0.5, serial redaction, 0.5.1, USB comparison and confirmed FIFO stop passed.')

# Keep the first port sample deliberately from a different source.
import port_report as pr

pdo = "0001912c,0002d12c,0003c0fa,0004b0c8,00064096,c0dc213c"
port = ("mode=sink phase=idle session=12 blocked=0 error=0 lab=1 cc1=0 cc2=0 vbus=0 "
        "source=0 host=0 pd=0 pps=0 seen=52 peak_mv=5000 peak_ma=1000 "
        f"pdo_rev=2 pdos={pdo} probe_mv=5000 probe_ma=450 deny=none")
pm = ("lab=1 owner=none stage=pd-done session=12 generation=6 active=0 detected=0 source=0 "
      "blocked=0 error=0 cleanup=0 sourcing=0 off_unknown=0 wdt_inhibit=0 valid=1 "
      "age_ms=80 sample_gen=6 divider_error=0 sc_dis=f probe5=1 fixed_again=1")
refresh = ("available=1 hz=90 boot_hz=120 vfp=889 measured_mhz=90345 error=0 "
           "blocked=0 changes=1 requested=0 live=1 read_err=0 applied_hz=90 "
           "at_ms=3100 vram_match=1 rdma_uf=1 dsi_uf=0 rdma_abnormal=0 dsi_relay=0")
body = f"""trial_version=1 op=pps start_ms=2000 original=4
ms=2000 group=port mode=sink phase=idle session=11 seen=8 peak_mv=9000
ms=2000 group=charge generation=4 detected=1 source=1
ms=2000 group=touch frames=25 rejected=0 epoch=5
ms=2100 group=edge event=1 mask=3 target_ms=0 offset_ms=0
ms=2100 group=bandwidth hw=0 dram=1600 mm=273000000
ms=2124 group=edge event=1 mask=3 target_ms=20 offset_ms=24
ms=2124 group=bandwidth hw=-5 dram=10 mm=0
ms=3100 group=port mode=pps phase=caps session=12
ms=3100 group=refresh {refresh}
ms=3100 group=touch frames=29 rejected=0 epoch=5
ms=4000 group=port {port}
ms=4000 group=charge {pm}
trial_end_ms=4001 op=pps error=0 stop_result=0
result=ok"""
latest = current.replace("-0.5.1\n", "-0.6-lab\n").replace("end missing_sections=0", f"""--- phone port ---
{port}
role=device phys=1 clocks=1 transitions=2 error=0
result=ok
--- phone charge ---
{pm}
result=ok
--- phone gauge ---
sample=ok error=0 age_ms=179000 car_deci_mah=-200 estimate=80 live_soc=-1
result=ok
--- phone refresh ---
{refresh}
result=ok
--- phone trial ---
{body}
end missing_sections=0""")
def output(text):
    return "\n".join(report.describe(text.splitlines())[0])
o = output(latest)
assert "Номиналы совпали с HJ-C6-33-EU/US" in o and "СТОП" not in o
assert "Возврат на фиксированные 5 В подтверждён" in o and "9000 мВ" not in o
assert "TShut, TSBUS, TSBAT, watchdog" in o and "0,1 мА" in o
assert "90.345 Гц" in o and "RDMA UF на 3100 мс" in o and "интервалов 4" in o
assert "450 мА" in o and "5000/3000" in o and "20000/1500" in o
assert "событий 1, снимков 2" in o and "DRAM 1600–1600" in o and "273–273" in o
for a,b in (('seen=52','seen=20'),('fixed_again=1','fixed_again=0'),
            ('session=11','session=12'),('probe_ma=450','probe_ma=550'),
            ('peak_mv=5000','peak_mv=11000'),('stop_result=0','stop_result=-5'),
            ('off_unknown=0','off_unknown=1'),('error=0 stop_result','error=-5 stop_result'),
            ('group=touch frames=25','group=touch ms=10 frames=25'),
            ('ms=3100 group=port','ms=9999 group=port'),('phase=caps session=12','phase=caps session=13'),
            ('trial_end_ms','incomplete'),('op=pps','op=PRIVATE_TOKEN')):
    o=output(latest.replace(body,body.replace(a,b)))
    assert "Возврат на фиксированные 5 В подтверждён" not in o and "PRIVATE" not in o, (a,b,o)
assert "СТОП" in output(latest.replace("lab=1","lab=0"))
assert "СТОП" in output(latest.replace("0.6-lab","0.6-iram"))
assert "ещё выполнялась" in output(latest.replace(body,"trial=running\nresult=unavailable rc=1"))
assert "не определяет" not in " ".join(pr.offers({"pdos":pdo.replace("12c","12b"),"pdo_rev":"2"}))
for wrong in ("", "private", "0"*600, pdo+",00000000,00000000"):
    assert not any("Номиналы совпали" in s for s in pr.offers({"pdos":wrong,"pdo_rev":"2"}))
assert "отключение" in output(latest.replace("wdt_inhibit=0","wdt_inhibit=1"))
frame=body.replace("op=pps","op=frame").replace("group=refresh","group=measure stage=measured start_ms=3020")
assert "подготовленным кадром" in "\n".join(pr.trace(frame.splitlines(),False))
assert "различались" in "\n".join(pr.trace(frame.replace("match=1","match=0").splitlines(),False))
assert "подготовленным кадром" not in "\n".join(pr.trace(frame.replace("at_ms=3100","at_ms=2900").splitlines(),False))
meter=body.replace("op=pps","op=meter").replace("group=refresh "+refresh,
    "group=meter stage=ok error=0 online=1 blocked=0 vbus_uv=4990000 ibus_ua=300000 die_c=34")
assert "1.497 Вт" in "\n".join(pr.trace(meter.splitlines(),False))
assert "1.497 Вт" not in "\n".join(pr.trace(meter.replace("stop_result=0","stop_result=-5").splitlines(),False))
usb=body.replace("op=pps","op=otg").replace("seen=52","seen=3").replace(
    "group=refresh "+refresh,"group=usb devices=2 keyboards=1 caps=1 led_changes=3")
assert "изменений LED 3" in "\n".join(pr.trace(usb.splitlines(),True))
print("Port report: HJ-C6-33, missing and mixed sessions, timing, thermal faults, VRAM, OTG and input power passed.")

# 0.12 adds passive owner reports only. Keep arbitrary labels out of the summary.
driver_block = """--- phone sleep ---
preflight owner=md
system sequence=0 stage=boot
result=ok
--- phone wifi ---
state=on bound=1 driver=1 registered=1 grant=1 power=1 stage=10 driver_error=0 error=0 cleanup=0 parked=0
result=ok
--- phone gpu ---
state=armed mode=min clients=0 khz=385000 ceiling_khz=385000 reason=minimum error=0 cleanup_error=0
result=ok
--- phone gpu limits ---
thermal_valid=1 inhibit=0 error=0 battery_valid=0 pbm_valid=0
result=ok
"""
newest = latest.replace("-0.6-lab", "-0.12-lab").replace("end missing_sections=0",
                                                           driver_block + "end missing_sections=0")
summary = output(newest)
assert "состояние модема" in summary and "радиомодуль включён" in summary
assert "385 МГц" in summary and "СТОП." not in summary
assert "СТОП." in output(newest.replace("cleanup_error=0", "cleanup_error=-5"))
assert "СТОП." in output(newest.replace("thermal_valid=1", "thermal_valid=0"))
assert "СТОП." in output(newest.replace("khz=385000", "khz=474000"))
assert "PRIVATE_TOKEN" not in output(newest.replace("state=armed", "state=PRIVATE_TOKEN"))

# The bench may obtain the status successfully after the device failed.
old_md = ("lk=header-v6 lk_error=-8 stage=idle state=0 ready=0 prepared=0 fs=0 "
          "power=0 power_error=0 grant=0 session=0 failed_at=none error=0 cleanup=0")
old_wifi = ("state=off bound=1 driver=1 registered=1 grant=0 power=0 stage=20 "
            "driver_error=0 error=-5 cleanup=0 reset=-61 recoveries=0 parked=0 resumes=0")
old_gpu = ("state=off mode=min clients=0 khz=0 ceiling_khz=0 dynamic_mw=0 "
           "reason=silicon error=-19 cleanup_error=0")
observed = current.replace("-0.5.1\n", "-0.12\n").replace(
    "end missing_sections=0",
    f"--- phone modem ---\n{old_md}\nresult=ok\n--- phone wifi ---\n{old_wifi}\nresult=ok\n"
    f"--- phone gpu ---\n{old_gpu}\nresult=ok\nend missing_sections=0")
summary = output(observed)
assert "lk_error=-8" in summary and "Оба этапа" not in summary
assert "silicon" in summary and "ошибка -19" in summary and "ошибка WMT -5" in summary
assert "Первую причину" in summary

now = observed.replace("-0.12\n", "-0.13\n").replace(
    old_wifi, old_wifi + " attempt=7 first_step=ufs_tur first_error=-5 first_driver=0 "
    "nv_step=scsi_reset nv_error=-5").replace(
        old_gpu, old_gpu + " opp_table=0 power_step=none").replace(
            "ibus_ua=400000 online=1", "ibus_ua=400000 raw_die=113 raw_vbus=792 "
            "raw_ibus=160 elapsed_ms=319 online=1")
summary = output(now)
assert "ufs_tur (-5)" in summary and "scsi_reset" in summary and "таблица частот 0" in summary
assert report.describe(now.splitlines())[1].power == 1.98
for key in ("silicon", "ufs_tur", "scsi_reset", "header-v6", "power_step=none"):
    assert "PRIVATE_TOKEN" not in output(now.replace(key, key.split("=")[0]+"=PRIVATE_TOKEN"
                                        if "=" in key else "PRIVATE_TOKEN"))
for bad in ("raw_ibus=1", "raw_ibus=160 raw_ibus=160", "raw_ibus=65535", "x=1"):
    assert report.describe(now.replace("raw_ibus=160", bad).splitlines())[1].power is None

md = ("lk=verified lk_error=0 stage=ready state=4 ready=1 prepared=1 fs=1 power=1 "
      "power_error=0 grant=1 session=3 failed_at=none error=0 cleanup=0 "
      "lk_header=ok lk_bank=ok lk_slots=ok lk_dpmaif=guarded lk_nc=ok lk_cache=ok "
      "dma_check=ok dma_error=0 ccif_only=0")
online = now.replace(old_md, md)
assert "Оба этапа" in output(online)
eea = online.replace("dma_check=ok", "dma_mode=eea md_profile=eea155 eea_pack=1 dma_check=eea-visible")
assert "Оба этапа" in output(eea) and "Скрытые флаги" in output(eea)
for change in ("dma_mode=strict", "dma_mode=none", "md_profile=v151", "eea_pack=0",
               "dma_check=emi-swlock-shape", "dma_error=-95", "ccif_only=1"):
    field = change.split("=")[0] + "="
    val = next(x for x in eea.split() if x.startswith(field))
    wrong = output(eea.replace(val, change))
    assert "СТОП." in wrong and "Оба этапа" not in wrong, change

assert "CCIF без IP" in output(online.replace("ccif_only=0", "ccif_only=1"))
for source, changed in (("dma_error=0", "dma_error=-13"), ("power=1 power_error", "power=0 power_error"),
                        ("lk_slots=ok", "lk_slots=alias"), ("lk_error=0", "lk_error=-8")):
    bad = output(online.replace(source, changed))
    assert "СТОП." in bad and "Оба этапа" not in bad
line = "stage=restore error=-110 blocked=1 channel=8 elapsed_ms=201 detail=report cleanup=-16"
lines, watts, die = report.meter_summary([line, "result=unavailable rc=1"], True)
assert watts is None and die is None and "cleanup=-16" in " ".join(lines) and "СТОП." in " ".join(lines)
sticky = "stage=conversion error=-11 blocked=0 channel=8 elapsed_ms=173 detail=sticky cleanup=0"
for suffix in ("", " pause=clear", " pause=PRIVATE_TOKEN"):
    notes, power, temp = report.meter_summary([sticky + suffix, "result=unavailable rc=1"], True)
    assert power is None and temp is None and "IBUS" in " ".join(notes)
    assert "PRIVATE_TOKEN" not in " ".join(notes)

# 0.13.1 separates a permission mismatch from unavailable lock evidence.
patch = now.replace("-0.13\n", "-0.13.1\n").replace("scsi_reset", "upiu_good_segment")
assert "upiu_good_segment" in output(patch)
paired = patch.replace("power_step=none", "power_step=pair_ramp rail_entry=paired "
                       "initial_core_uv=750000 initial_sram_uv=750000 rail_return=restored")
assert "750000/750000" in output(paired) and "pair_ramp" in output(paired)
assert "СТОП." in output(paired.replace("rail_return=restored", "rail_return=failed"))
assert "PRIVATE_TOKEN" not in output(paired.replace("rail_entry=paired", "rail_entry=PRIVATE_TOKEN"))
blocked = md.replace("dma_check=ok dma_error=0", "dma_check=emi-swlock-shape dma_error=-95")
assert "программной блокировки" in output(patch.replace(old_md, blocked))
assert "Оба этапа" not in output(patch.replace(old_md, blocked))
index_line = ("nv_indexed=0 nv_fetched=0 scan=-74 stop=0 nv_step=gpt_primary "
              "nv_detail=header_crc nv_error=-74")
assert "header_crc" in " ".join(report.index_summary([index_line]))
assert "PRIVATE_TOKEN" not in " ".join(report.index_summary([index_line.replace("header_crc", "PRIVATE_TOKEN")]))
assert "СТОП." in " ".join(report.index_summary([index_line.replace("nv_fetched=0", "nv_fetched=1")]))
assert "до ext4" in " ".join(report.index_summary([index_line.replace("header_crc", "header_id")]))
assert "до ext4" in " ".join(report.wifi_summary(
    ["state=off first_step=gpt_primary first_error=-74 nv_step=header_id nv_error=-74"], True))
assert "слота A" in " ".join(report.gpt_note("gpt_select", "factory_layout"))
assert not report.gpt_note("ext4", "header_id")
assert "0.13.2" in " ".join(report.gpt_note("gpt_backup", "array_window"))
assert "EEA" in " ".join(report.gpt_note("gpt_select", "slot_offset"))
assert "SGPT" in " ".join(report.ufs_marks({"lu2_sgpt": "1"}))
assert not report.ufs_marks({"lu2_sgpt": "0"})
assert "OVL" in " ".join(report.handoff_summary([
    "planes    stage=verify-done err=-11 status=live write=1 retired=0"]))
assert "RDMA 2" in " ".join(report.handoff_summary([
    "planes    stage=linux err=0 status=live write=1 retired=1 verify_retries=2"]))
assert not report.handoff_summary(["planes   stage=linux err=0 write=1 retired=0 verify_retries=0"])

ibus = "stage=conversion error=-110 blocked=0 channel=5 elapsed_ms=777 detail=deadline cleanup=0 pause=none"
telemetry = (" timeout=channel at=before_poll polls=5 ready=1 tagged=5 matched=1 "
             "fenced=1 candidate=0 prev_pauses=3 retry=none die_ms=220 vbus_ms=225 "
             "fail_ms=774 phase_ms=329 armed_ms=244 guard_ms=79 first_ms=82 ack_ms=83")
for s, prefix in (("", "окно канала IBUS"), (telemetry, "Опросов 5"),
                  (telemetry.replace("ready=1", "ready=0"), "противоречат"),
                  (telemetry.replace("at=before_poll", "at=PRIVATE_TOKEN"), "Неполная"),
                  (telemetry.replace("candidate=0", "candidate=1"), "отброшен")):
    notes, power, temp = report.meter_summary([ibus + s, "result=unavailable rc=1"], True)
    assert power is None and temp is None and prefix in " ".join(notes)
    assert "PRIVATE_TOKEN" not in " ".join(notes)

# 0.13.12. A cached kernel receipt and live owner must describe one WMT
# session. Missing or malicious fields never reach the operator's terminal.
role_keys = "context change ap_request ap_fail beacon grant stale carrier ap_stop discovery scan_done scan_abort roc ready expired mgmt_tx mgmt_ack mgmt_rx pbc gc_request gc_up gc_fail gc_lost peer_in peer_out ptk key_ready gtk authorize data_rx data_tx blocked".split()
assert role_keys == report.ROLE_COUNTERS
role_active = {"context", "ap_request", "beacon", "grant", "carrier",
               "peer_in", "ptk", "key_ready", "gtk", "authorize"}
role_receipt = "wlan_roles=1 attempt=7 first=none error=0 " + " ".join(
    f"{key}={int(key in role_active)}" for key in role_keys)
role_live = [
    "wlan=online profile=wpa2 internet=0 up=1 associated=0 dhcp=1 address=1 subnet=1 default=0 dns=none error=0 cleanup=0",
    "wlan_role=ap peers=0 negotiated=0 group=0 authorized=0 dhcp_server=1 leases=1",
    "wlan_attempt=7 mode=wpa2 phase=online step=online carrier=1",
    "wlan_security=verified pairwise=ccmp group=ccmp", "result=ok",
]
role_snapshot = {"wifi": ["state=on attempt=7", "result=ok"],
                 "wifi roles": [role_receipt, "result=ok"], "wifi link": role_live}
assert "владелец сеанса сообщил ap" in " ".join(report.wifi_roles_summary(role_snapshot))
for bad_role in (role_receipt + " ssid=PRIVATE_TOKEN", role_receipt + " gtk=3",
                 role_receipt.replace("attempt=7", "attempt=8"),
                 role_receipt.replace("first=none", "first=PRIVATE_TOKEN"),
                 role_receipt.replace("ptk=1", "ptk=99999")):
    summary = " ".join(report.wifi_roles_summary(
        dict(role_snapshot, **{"wifi roles": [bad_role, "result=ok"]})))
    assert "PRIVATE_TOKEN" not in summary and "неполны" in summary
for field_before, field_after in (("wlan_role=ap", "wlan_role=PRIVATE_TOKEN"),
                                  ("wlan_attempt=7", "wlan_attempt=8"),
                                  ("leases=1", "leases=33"),
                                  ("group=ccmp", "group=tkip"),
                                  ("dhcp_server=1", "dhcp_server=0")):
    edited = [line.replace(field_before, field_after) for line in role_live]
    summary = " ".join(report.wifi_roles_summary(dict(role_snapshot, **{"wifi link": edited})))
    assert "PRIVATE_TOKEN" not in summary and "не подтверждено" in summary
assert not report.wifi_roles_summary({})
