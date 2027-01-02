#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Краткий разбор локального отчёта BL8000. Никаких обращений к устройству."""
from argparse import ArgumentParser
from dataclasses import dataclass
from pathlib import Path
import re
import sys
import port_report

NAMES = ("accel", "gyro", "mag", "light", "proximity")
ERRORS = {
    "rail_refused": (r"couldn.t disable: -1\b", "отказы отключить регулятор"),
    "pmic_link": (r"mtk_ts_pmic: could not get #interconnect-cells", "ошибки разбора ссылки термодатчика PMIC в дереве устройств"),
    "mt6360_meta": (r"modalias failure on .*mt6360_.*_dts", "служебные узлы MT6360, принятые за устройства"),
    "ufs_reset": (r"Failed to get (?:hci|unipro|crypto)_rst", "недоступные линии сброса UFS"),
    "ufs_limits": (r"ufshcd.*Regulator capability was not set", "сообщения о неполных параметрах питания UFS"),
    "ufs_icc_error": (r"ufshcd.*(?:Failed reading power descriptor|Failed configuring bActiveICCLevel)", "сбои чтения или настройки уровня тока UFS"),
    "usb_dummy": (r"usb0 supply (?:vusb33|vbus) not found", "подстановки питания USB"),
    "usb_fault": (r"mtu3.*(?:timed out|failed|timeout)", "ошибки USB"),
    "severe": (r"BUG:|Oops:|WARNING: CPU:|Kernel panic", "критические сообщения или предупреждения ядра"),
}


def read(path):
    with path.open("rb") as f:
        data = f.read(4 * 1024 * 1024 + 1)
    if len(data) > 4 * 1024 * 1024:
        raise ValueError("Файл больше 4 МиБ.")
    return data.decode('utf-8', 'replace').splitlines()


def sections(lines):
    if (len(lines) < 4 or lines[0] != "BL8000 snapshot v1"
            or not re.fullmatch(r"kernel=4\.19\.191-bl8000-(?:0\.4\.2|0\.5(?:\.1)?(?:-iram)?|0\.(?:[67]|(?:8|9|10|11)\.[1-9]|12|13(?:\.(?:[1-9]|10|11|12))?|14|15|16)(?:-iram|-lab)?)", lines[1])
            or not re.fullmatch(r"uptime_s=\d+(?:\.\d+)?", lines[2])
            or not re.fullmatch(r"end missing_sections=\d+", lines[-1])):
        raise ValueError("Нужен один полный файл phone-collect.")
    data = {}
    current = None
    for line in lines[3:-1]:
        if line.startswith(("kernel=", "uptime_s=", "BL8000 snapshot", "end ")):
            raise ValueError("Смешаны несколько отчётов.")
        if line.startswith("---"):
            m = re.fullmatch(r"--- (?:phone )?([a-z0-9 -]{1,48}) ---", line)
            if not m or m[1] in data:
                raise ValueError("Некорректная или повторная секция.")
            current = m[1]
            data[current] = []
        elif current and line:
            data[current].append(line)
    if not all(name in data for name in ("history","heat","display","touch","storage")):
        raise ValueError("Не хватает основных секций.")
    return data


def fields(rows, prefix):
    found = [line for line in rows if line.startswith(prefix)]
    if len(found) != 1:
        return {}
    kv = [part.split("=", 1) for part in found[0].split() if "=" in part]
    if len(dict(kv)) != len(kv):
        return {}
    return dict(kv)


def number(d, key):
    v = d.get(key, "")
    return int(v) if re.fullmatch(r"-?\d{1,20}",v) else None


def token(d, key):
    v = d.get(key, "")
    return v if re.fullmatch(r"[a-zA-Z0-9_.+-]{1,26}", v) else "?"


def storage_line(rows):
    # A quiet dmesg can also mean the controller never finished probing.
    # Require the same bound host and three running LUNs as the 0.5 report.
    host = fields(rows, "host=")
    entries = [fields([s.strip()], "lun=") for s in rows if s.lstrip().startswith("lun=")]
    if ("UFS controller 11270000.ufshci bound to ufshcd-mtk." in rows
            and host.get("state") == "running" and "result=ok" in rows
            and len(entries) == 3 and {e.get("lun") for e in entries} == {"0", "1", "2"}
            and all(e.get("type") == "0" and e.get("state") == "running" for e in entries)):
        return "UFS · контроллер и три логических устройства в состоянии running. Чтение разделов не проверялось."
    return "UFS · работа контроллера и всех трёх логических устройств не подтверждена. Проверьте раздел storage."


def sensor_lines(data):
    cached = data.get("sensors", [])
    hub = fields(cached, "scp=")
    if not hub:
        return ["Состояние SCP не получено."]
    out = [f"SCP {token(hub,'scp')}, запросов {token(hub,'sent')}, ответов {token(hub,'replies')}."]
    if "series_stopped=preflight" in data.get("sensor series", []):
        out.append("  Предварительная проверка SCP не прошла. Активный опрос не начинался.")
    epoch = number(hub, "epoch")
    count = 0
    for name in NAMES:
        capture = "sensors sample " + name
        active = capture in data
        group = data.get(capture, cached)
        d = fields(group, name+" ")
        status = fields(group, "scp=")
        model = token(d, "model") if d.get("info") == "ok" else "?"
        if active and (epoch is None or number(status,"epoch") != epoch):
            out.append("  Сеанс SCP изменился или не подтверждён. Прекратите опрос и сохраните состояние.")
            break
        ok = (d.get("sample") == "ok" and d.get("err") == "0" and d.get("remote") == "0"
              and (number(d,"stamp") or 0) > 0 and status.get("blocked") == "0"
              and status.get("scp") == "online" and
              re.fullmatch(r"-?\d{1,11}(?:,-?\d{1,11}){2}" if name in NAMES[:3] else r"-?\d{1,11}",
                           d.get("raw", "")))
        if active:
            ok = (ok and "result=ok" in group and d.get("source") == "fifo"
                  and d.get("stamp_state") == "ok" and status.get("active") == "-1"
                  and status.get("stop_err") == "0" and status.get("last") == "0"
                  and status.get("fifo_err") == "0" and status.get("fifo") == "1"
                  and status.get("stream_err") == "0" and d.get("info") == "ok")
        if ok:
            result = ("принят отсчёт FIFO, остановка подтверждена" if active else "доступен снимок")
            if active:
                count += 1
            if d.get("iio_err") not in ("0", None):
                result += ", ошибка регистрации IIO " + token(d, "iio_err")
        elif d.get("err") == "-61" and d.get("remote") == "0":
            result = "нет пригодного отсчёта (−61)"
            if d.get("stamp_state"):
                result += ", метка " + token(d, "stamp_state")
        else:
            result = f"отсчёт не подтверждён, err={token(d,'err')} last={token(status,'last')}"
        out.append(f"  {name} · {model} · {result}.")
        if ((active and ("active" not in status or "stop_err" not in status))
                or status.get("active","-1") != "-1" or status.get("stop_err","0") != "0"):
            out.append("  Остановка потока не подтверждена. Сохраните статус. Не запускайте следующий датчик.")
            break
        if status.get("blocked") not in ("0", None):
            out.append("  Обмен с SCP заблокирован. Прекратите опрос.")
            break
        if active and any(row.startswith("series_stopped=") for row in group):
            out.append("  Серия прервана. Сохраните статус SCP и не начинайте новый опрос.")
            break
    if any("sensors sample " + n in data for n in NAMES):
        out.append(f"Подтверждённых активных проб {count} из 5.")
    else:
        out.append("В этом файле нет серии активных проб.")
    return out


@dataclass
class Evidence:
    profile: str
    power: float | None
    die: int | None
    conditions: tuple


def sleep_summary(lines):
    d = fields(lines, "system ")
    if not d or "result=ok" not in lines:
        return ["Сон · нет состояния ядра."]
    seq = number(d, "sequence")
    if not seq:
        return ["Сон · завершённых попыток пока нет."]
    text = [f"Сон №{seq} · {token(d,'mode')}, этап {token(d,'stage')}, "
            f"ошибка {token(d,'error')}, восстановление {token(d,'restore')}, "
            f"весь переход {token(d,'elapsed_ms')} мс."]
    if (d.get("stage") != "resumed" or d.get("error") != "0" or
            d.get("restore") != "0" or (number(d, "cycles") or 0) < 1 or
            number(d,"entries") != number(d,"exits") or
            not number(d,"cpus") or number(d,"cpus") != number(d,"returns")):
        return text + ["Полный цикл сна и возврата всех CPU не подтверждён."]
    irq = number(d,"wake_irq")
    names = [label for tag, key, label in
             (("tcpc ", "irq", "Type-C"), ("pmu ", "irq", "питание USB"),
              ("pmic ", "parent_irq", "PMIC"))
             if irq and number(fields(lines,tag),key)==irq]
    src = names[0] if len(names)==1 else "источник не определён"
    text.append(f"Совместных входов CPU {token(d,'cycles')}, IRQ {irq or 0}, {src}.")
    if d.get("mode") == "retained":
        text.append("Питание видеотракта сохранялось. Глубокое отключение домена не проверено.")
    return text


# Labels can come from a shared report. Only reproduce values defined by
# these drivers. A token-shaped device name is not a diagnostic stage.
WIFI_STEP = set("""none bind start power ufs_open ufs_tur ufs_capacity ufs_read
    gpt_mbr gpt_primary gpt_backup gpt_compare gpt_entries gpt_backup_entries
    gpt_select disk ext4 wifi gen4m regulatory stop cleanup reset_pre reset_post
    suspend resume""".split())
NV_STEP = set("""none worker wifi_alloc wifi_buffer wifi_empty wifi_directory
    wifi_lookup wifi_size wifi_open wifi_read wifi_verify ufs_platform
    ufs_controller ufs_device ufs_busy ufs_pm scsi_pm ufs_hold ufs_ready
    scsi_timeout scsi_status scsi_resid scsi_mismatch scsi_reset scsi_opcode
    scsi_field upiu_missing upiu_duplicate upiu_invalid upiu_short upiu_sense
    bounds capacity_limit block_size protection gpt_layout header_crc array_crc
    array_mismatch no_partition disk_open disk_busy disk_add disk_claim disk_release
    bio_range bio_read ext4_sget ext4_super ext4_magic ext4_layout ext4_dirty
    ext4_policy ext4_fill ext4_mount ext4_close lun_open
    array_window array_zero array_header array_primary array_before_data array_usable
    array_over_header array_past_end array_512_units array_far_edge array_far_gap
    array_tail_short entry_inactive_range slot_offset nvdata_layout
    copies_count copies_crc copies_id copies_range copies_size
    duplicate_id duplicate_name entry_count entry_id entry_inactive entry_name
    entry_overlap entry_range entry_size header_erased_tail header_extension
    header_id header_magic header_padding header_peer header_reserved header_revision
    header_self header_size pmbr_duplicate pmbr_empty pmbr_erased pmbr_missing
    pmbr_other pmbr_short pmbr_signature pmbr_start pmbr_zero_size pmbr_changed
    factory_layout scsi_attention scsi_check_result scsi_check_sense upiu_check_segment
    upiu_good_segment upiu_good_sense upiu_pointer upiu_req_cdb upiu_req_flags
    upiu_req_format upiu_req_header upiu_req_length upiu_rsp_code upiu_rsp_command
    upiu_rsp_ehs upiu_rsp_flags upiu_rsp_status upiu_rsp_tag upiu_rsp_type
    upiu_sense_length usable_range""".split())
INDEX_STEPS = (WIFI_STEP & set("""ufs_open ufs_tur ufs_capacity ufs_read
    gpt_mbr gpt_primary gpt_backup gpt_compare gpt_entries gpt_backup_entries
    gpt_select disk ext4""".split())) | {"client", "index", "none"}
INDEX_DETAILS = NV_STEP | set("""index_alloc index_catalog index_copy index_directory
    index_empty index_limit index_state index_worker index_ioctl index_reply index_layout
    index_root index_object index_size index_count index_tmpfs index_port index_finish""".split())
GPU_REASON = set("""idle silicon power budget_unknown thermal_stale below_minimum
    sensor_range inhibited cooling rail_trip jm_probe jm_wa readback thermal_revoked
    rail_or_clock_trip idle_timeout transition minimum power_only limited_to_floor
    policy manual suspend shutdown""".split())
GPU_STEP = set("""none ownership spm clock_tree core_get sram_get core_cold sram_cold
    rail_state core_live sram_live pair_check pair_ramp pair_floor pair_readback
    rail_notify core_vote sram_vote core_limits core_enable sram_limits sram_enable
    rail_check domain_limits mfg0 mfg1 mfg2 mfg3 mfg4 mfg5 pll_claim park mux_enable
    pll_enable pll_program pll_readback gate_limits bg3d mux_main cg_setup readback ready""".split())
METER_STEP = set("""pm identity source idle select start conversion die-range vbus-range
    restore blocked deadline ok""".split())
METER_DETAIL = METER_STEP | set("""adc_owner irq_claimed mask_sw mask_hw channels zcv
    auxiliary timer pending unstable age selector report no_done range sticky io""".split())
MD_STAGE = set("""none eea-verify idle stopping stopped stop-incomplete lk dpmaif-remap probe-emi probe-timeout rf-adc
    resources ports prepared md-sbp prepare-scp prepare-hif activate-hif md-power wait-hs1
    hs1-needs-dma hs1-needs-mtu hs1-needs-fast hs1-needs-map hs1-features
    hs1-response wait-hs2 hs2-system ready""".split())
MD_FIELDS = set("""ok unread alias bind build ccb count date declared deferred dfd
    drdi drdi-node drdi-range drdi-size dsp dsp-size empty entry extent family
    id image-size layout length loaded loader magic mirror missing node overlap
    owner padding payload platform prefix product range record regions retrieve
    rom-size span stamp tail type type-pair unmatched variant version""".split())
MD_LK = set("""verified unread modem_info_v2 header-v6 tag-chain tag-count tag-missing
    tag-owner tag-repeat tag-retrieve tag-size overlap sib shared bank nc cache
    cache-layout nc-layout md-reserve""".split()) | {
        f"{group}-{why}" for group in ("header", "bank", "slots", "nc", "cache")
        for why in MD_FIELDS}
MD_DMA = set("""ok eea-profile eea-visible off lk revoked unread guarded sparse mpu-size mpu-count mpu-rule
    mpu-layout mpu-owner mpu-shared mpu-gap emi-off emi-unready emi-ap emi-changed
    emi-range emi-permission emi-owner emi-lock emi-coverage emi-swlock-shape
    emi-read-empty emi-read-invalid emi-ap-views emi-ap-origin emi-ap-start emi-ap-end
    emi-ap-order emi-ap-format emi-ap-d1 emi-ap-low emi-ap-high emi-md-origin
    emi-md-d1 emi-lock-unseen emi-lock-mixed emi-ap-lock emi-md-lock emi-ap-ack""".split())
RAIL_ENTRY = {"unread", "split", "cold", "live", "paired"}
RAIL_RETURN = {"none", "pending", "restored", "failed"}


def known(obj, key, values):
    value = obj.get(key)
    return value if value in values else "?"


def numeric(obj, key):
    value = number(obj, key)
    return str(value) if value is not None else "?"


def command_ok(lines):
    return [line for line in lines if line.startswith("result=")] == ["result=ok"]


def link_summary(data):
    times = fields(data.get("usb startup", []), "net_ms=")
    if not times:
        return []
    def stamp(key):
        x = times.get(key + "_ms", "")
        return x if re.fullmatch(r"[0-9]{1,13}", x) else "нет"
    return [f"Старт на телефоне, мс от загрузки · сеть {stamp('net')}, ACM {stamp('acm')}, "
            f"ключ {stamp('key')}, запуск SSH {stamp('ssh')}, файл PID {stamp('pid')}. "
            "Время входа с компьютера не измерялось."]


def native_summary(lines):
    n = fields(lines, "native ")
    if not n:
        return []
    if n.get("profile") == "lk":
        return ["Экран · резервный LK. Прямой вывод в этой загрузке отключён."]
    phases = set("""idle unregistered lease route dsi-start vblank-on gce-open gce-test
                  probe-frame probe-close route-ok irq-ok qualified allocation-route acquire
                  buffer initial-route before-switch gce-switch frame-start frame-done readback
                  active return console held failed none""".split())
    route = fields(lines, "native_route ")
    output = [f"Экран · {known(n, 'stage', phases)}, ошибка {numeric(n, 'error')}, "
              f"возврат {numeric(n, 'cleanup')}, показов {numeric(n, 'shows')}, "
              f"событий flip {numeric(n, 'delivered')}, отмен {numeric(n, 'cancelled')}."]
    if n.get("owner") == "held" or n.get("cleanup") not in (None, "0"):
        output.append("СТОП. Буферы или контроллер остались заняты. Не повторяйте пробу в этой загрузке.")
    if route.get("translation") == "unowned":
        output.append("В LARB1 активна адресная трансляция. Драйвер не изменял таблицы загрузчика.")
    if n.get("error") != "0":
        irq = fields(lines, "dsi_irq ")
        if n.get("failed_at") == "dsi-start" and irq.get("mask_valid") == "1":
            outside = irq.get("outside", "")
            if re.fullmatch("[0-9a-f]{1,8}", outside) and int(outside, 16):
                output.append(f"DSI · дополнительные источники прерываний 0x{outside}. Маска сохранена.")
            if irq.get("vm_start") == "1":
                output.append("На момент проверки выполнялась видеокоманда DSI.")
        output.append(f"Остановка на этапе {known(n, 'failed_at', phases)}, "
                      f"тракт {known(route, 'route', set('unread dsi handoff larb-map mmsys larb ovl rdma checked'.split()))}.")
    return output


def handoff_summary(lines):
    planes = fields(lines, "planes ")
    stage = planes.get("stage")
    retries = number(planes, "verify_retries")
    if (stage == "verify-done" and planes.get("write") == "1" and
            planes.get("retired") == "0" and number(planes, "err") == -11):
        return ["Дисплей · запись OVL выполнена, граница следующего кадра не подтверждена. "
                "Отложите экранную пробу Mali. Сохраните строку planes."]
    if (stage == "linux" and planes.get("write") == planes.get("retired") == "1"
            and number(planes, "err") == 0 and retries in (0, 1, 2)):
        return [f"Дисплей · передача подтверждена. Дополнительных наблюдений RDMA {retries}."]
    return []


def ufs_marks(row):
    out = []
    if (number(row, "lu2_ready_after_reset") or 0) > 0:
        out.append("UFS · после уведомления о сбросе получен отдельный успешный ответ готовности.")
    if (number(row, "lu2_lk_gpt") or 0) > 0:
        out.append("UFS · подтверждена разметка LK с пустым сектором 0 и двумя копиями GPT.")
    if (number(row, "lu2_no_disk_guid") or 0) > 0:
        out.append("UFS · за эту загрузку зарегистрирована проверка обеих GPT без DiskGUID и разметки слота A.")
    if (number(row, "lu2_sgpt") or 0) > 0:
        out.append("UFS · в этой загрузке подтверждено дополнительное размещение массива SGPT. "
                   "Доступ к файлам проверяется отдельно.")
    if (number(row, "lu2_misc") or 0) > 0:
        out.append("UFS · в этой загрузке сверены обе GPT со штатной записью misc аппарата EEA.")
    return out


def gpt_note(step, detail):
    if step in ("gpt_primary", "gpt_backup") and detail == "header_id":
        return ["GPT · нулевой идентификатор диска. Чтение остановилось до ext4. "
                "Проверьте версию ядра. Монтирование не устранит этот отказ."]
    if step == "gpt_backup":
        # Only fixed categories. No LBAs or device-provided strings.
        reasons = {
            "array_window": "В 0.13.2 резервный массив не поместился в прежние четыре блока. "
                            "Оба заголовка прошли собственную проверку CRC. Их взаимная "
                            "сверка и чтение массивов ещё не начинались.",
            "array_zero": "Заголовок указывает на нулевой блок.",
            "array_header": "Массив начинается на месте заголовка.",
            "array_primary": "Резервный массив указывает в область основной копии.",
            "array_before_data": "Массив указан перед рабочей областью устройства.",
            "array_usable": "Массив попадает в рабочую область разделов.",
            "array_over_header": "Массив перекрывает последний заголовок.",
            "array_past_end": "Начало массива указано за концом устройства.",
            "array_512_units": "Положение похоже на счёт в 512-байтных единицах. "
                               "Автоматический пересчёт запрещён.",
            "array_far_edge": "Массив на границе рабочей области выходит за предел SGPT.",
            "array_far_gap": "Массив с зазором выходит за предел SGPT.",
            "array_tail_short": "Для дополнительного размещения недостаточен резерв за разделами.",
        }
        if detail in reasons:
            return ["GPT · " + reasons[detail] + " Доступ закрыт."]
    if step == "gpt_select" and detail in ("slot_offset", "nvdata_layout"):
        return ["GPT · Резервное размещение не подтверждено по профилю RU. "
                "Для сверки нужна разметка EEA. Адрес из RU не подставлялся."]
    if step == "gpt_select" and detail == "entry_inactive_range":
        return ["GPT · Неактивная запись содержит границы. Резервный массив не читался."]
    if step == "gpt_compare" and detail == "copies_id":
        return ["GPT · идентификаторы основной и резервной копий не совпали. Доступ закрыт."]
    if step == "gpt_select" and detail == "factory_layout":
        return ["GPT · не подтверждены имена и размеры разделов слота A. Доступ закрыт."]
    if step == "gpt_select" and detail in ("entry_id", "duplicate_id"):
        return ["GPT · ошибка идентификаторов отдельных разделов. Это отдельная проверка после заголовков."]
    return []


def index_summary(lines):
    row = fields(lines, "nv_indexed=")
    if not row:
        return ["Каталог MD1 · нет результата индексации."]
    out = [f"Каталог MD1 · записей {numeric(row,'nv_indexed')}, получено {numeric(row,'nv_fetched')}, "
           f"scan={numeric(row,'scan')}, stop={numeric(row,'stop')}."]
    if "nv_step" in row:
        out.append(f"Индексация · {known(row,'nv_step',INDEX_STEPS)}, "
                   f"{known(row,'nv_detail',INDEX_DETAILS)}, ошибка {numeric(row,'nv_error')}.")
        out += gpt_note(row.get("nv_step"), row.get("nv_detail"))
    if number(row, "stop") != 0 or number(row, "nv_fetched") != 0:
        out.append("СТОП. Не подтверждена остановка или проверка только метаданных.")
    elif (number(row, "scan") != 0 or (number(row, "nv_indexed") or 0) <= 0 or
          ("nv_error" in row and number(row, "nv_error") != 0)):
        out.append("Каталог не подтверждён. Запуск модема отложить.")
    return out


CAL_PATHS = {"plain", "range", "tail", "both"}
CAL_DETAIL = {
    "size": "размер записи отличается от ожидаемого",
    "control": "первый заголовок не является управляющим",
    "control_length": "неполное управляющее поле",
    "fem_limit": "предел FEM выходит за допустимый интервал",
    "header": "неполный заголовок в конце записи",
    "tlv_size": "поле выходит за границу записи",
    "fragment": "поле не помещается в команду микропрограммы",
    "duplicate_control": "повтор управляющего поля",
    "duplicate_tag": "повтор идентификатора поля",
    "fem_cross": "поле пересекает границу FEM или находится вне неё",
    "fem_order": "несогласованный порядок границ FEM",
    "fem_missing": "отсутствует начальная или конечная граница FEM",
    "fem_empty": "пустое поле внутри интервала FEM",
    "fem_aux": "неполное или преждевременное дополнение FEM",
    "fem_overlap": "дополнения FEM перекрываются",
    "fem_overflow": "блок FEM превышает размер буфера",
    "missing_end": "нет целого маркера завершения",
}


WIFI_DRIVER = {
    0: "ожидание",
    1: "привязка AXI",
    2: "запись калибровки",
    3: "файл WMMCU",
    4: "файл N9",
    5: "питание CONNINFRA",
    6: "питание WMMCU",
    7: "размещение WMMCU",
    8: "инициализация станции",
    9: "регистрация прерываний",
    10: "окно команд",
    11: "подготовка PHY",
    12: "линия VFE28",
    13: "канал PCCIF",
    14: "загрузка N9",
    15: "включено",
    16: "остановка станции",
    17: "отключение WMMCU",
    18: "отключение домена питания",
    19: "сброс",
    20: "выключено",
    21: "проверка образа и заголовка WMMCU",
    22: "проверка профиля, суммы и секций N9",
    23: "подтверждение включения WFSYS",
    24: "снятие защиты сна WFSYS",
    25: "проверка версии WFSYS",
    26: "ожидание готовности ROM",
    27: "подготовка станции и данных AXI",
    28: "выделение памяти адаптера",
    29: "получение управления адаптером",
    30: "инициализация NIC",
    31: "инициализация HIF",
    32: "проверка ревизии микросхемы",
    33: "условия холодного старта",
    34: "постановка и отправка команды PHY",
    35: "ожидание ответа PHY",
    36: "проверка ответа PHY",
    37: "получение образа и описания разделов N9",
    38: "передача секций N9",
    39: "завершение загрузки N9",
    40: "проверка готовности прошивки",
    41: "отправка запроса возможностей V2",
    42: "получение ответа V2",
    43: "формат события и его элементов",
    44: "обязательные элементы V2",
    45: "применение проверенных возможностей",
    46: "передача калибровки после готовности N9",
    47: "условия регистрации станции",
    48: "создание потоков станции",
    49: "локальная проверка идентичности станции",
    50: "регистрация wiphy",
    51: "применение ограничений cfg80211",
    52: "регистрация сетевого интерфейса",
    53: "итоговая проверка AXI",
    54: "привязка защиты выделенного пула WLAN до регистрации AXI",
    55: "повторная проверка памяти перед включением WMMCU",
    56: "нарушение EMI внутри диапазона WLAN",
    57: "выбор единственного резерва Wi-Fi по дереву устройств",
    58: "проверка владельца и подключение пула AXI",
    59: "маска DMA и выделение пяти смежных блоков",
    60: "распределение дескрипторов и буферов в пуле",
    61: "регистрация обработчиков сброса в CONNINFRA",
    62: "регистрация пары запуска и остановки в WMT",
    63: "несовпадение профиля ответа N9 без Single SKU",
    64: "привязка региональных настроек к калибровке платы",
    65: "подготовка ограничений каналов и мощности N9",
    66: "очередь правил пассивного сканирования",
    67: "очередь разрешённых диапазонов",
    68: "очередь ограничений мощности AC",
    69: "очередь ограничений мощности HE",
    70: "очередь завершения настройки антенн",
}


def cal_shape(w):
    if w.get("cal_path") in {"plain", "range", "none"}:
        return w.get("cal_tail") == "none"
    return w.get("cal_path") in {"tail", "both"} and w.get("cal_tail") in {"marker", "records"}


def cal_valid(w, mode):
    return (w.get("cal_mode") == mode and w.get("cal_check") == "ok"
            and w.get("cal_detail") == "ok" and w.get("cal_path") in CAL_PATHS
            and w.get("nv_step") == "none" and w.get("nv_error") == "0"
            and ("cal_tail" not in w or cal_shape(w))
            and (number(w, "attempt") or 0) > 0)


def calibration_summary(w):
    if "cal_mode" not in w or w.get("cal_mode") == "none":
        return []
    kind = known(w, "cal_mode", {"check", "start"})
    detail = known(w, "cal_detail", CAL_DETAIL)
    if w.get("cal_check") == "unread":
        return ["Wi-Fi · до разбора структуры калибровки не дошло."]
    if w.get("cal_check") == "failed" and detail != "?":
        return [f"Wi-Fi · {detail}, {CAL_DETAIL[detail]}. Отказ до разрешения питания."]
    if kind == "?" or not cal_valid(w, kind):
        return ["СТОП. Результат чтения калибровки Wi-Fi не согласован."]
    out = [f"Wi-Fi · структура калибровки принята, вариант {known(w,'cal_path',CAL_PATHS)}. "
           "Отклик радиочасти проверяется отдельно."]
    if w.get("cal_tail") == "marker":
        out.append("Конечный нулевой заголовок пересекает границу окна FEM.")
    elif w.get("cal_tail") == "records":
        out.append("После окна FEM проверены целые поля и конечный заголовок.")
    elif w["cal_path"] in {"tail", "both"}:
        out.append("В старом формате тип данных за границей FEM не различается.")
    return out


MD_PATH = set("none entry remap wdt-irq wdt-wake handoff check-on power-on release running".split())
MD_PWR_STEP = set("""none admission sspm permit battery clkbuf rails-check spm-check lk-pg off-pg
                     gate-count gate-take lk-take lk-enter lk-top lk-done lk-flag lk-boot first-off
                     on-enter top-read rails-apply top-set spm-on flight release-enter pre-release
                     boot-up post-release watch""".split())
MD_UNDO = set("none drop-gate restore-flight restore-top restore-rails complete".split())
PG_STEP = set("none lk-pg off-pg gate-take lk-take before-put first-off stop-pg pre-release".split())
PG_SPLIT = set("p0s0r1 p0s1r0 p0s1r1 p1s0r0 p1s0r1 p1s1r0".split())
PG_VALUE = PG_SPLIT | {"none", "provider", "invalid", "on", "off"}
MD_HELD = ("active", "held", "uncertain", "handoff_checked", "flight_owned", "top_owned", "rails_dirty")
PG_PROOF = set("none on off isolated provider invalid owner reset isolation infra-ack md-ack split".split())
PG_OFF = {("off", "off"), ("p0s1r0", "isolated")}
PG_OK = PG_OFF | {("on", "on")}
PROOF_FIELDS = {"handoff_pg", "handoff_proof", "handoff_reads", "handoff_error",
                "fault_proof", "last_proof", "now_proof"}


def pg_proofs_valid(p):
    if not PROOF_FIELDS <= p.keys() or p["handoff_pg"] not in PG_VALUE:
        return False
    if any(p[k] not in PG_PROOF for k in PROOF_FIELDS if k.endswith("_proof")):
        return False
    for raw, proof, readings, error in (("handoff_pg", "handoff_proof", "handoff_reads", "handoff_error"),
                                        ("pg_last", "fault_proof", "pg_reads", "pg_error"),
                                        ("last_end", "last_proof", "last_reads", "last_error")):
        count, rc = number(p, readings), number(p, error)
        if count is None or rc is None or not 0 <= count <= 24 or not -4095 <= rc <= 0:
            return False
        if count == 0:
            if rc or p[raw] != "none" or p[proof] != "none":
                return False
        elif p[raw] == "none" or p[proof] == "none":
            return False
        elif not rc:
            allowed = PG_OFF if raw == "handoff_pg" else PG_OK
            if count < 2 or (p[raw], p[proof]) not in allowed:
                return False
    return ((p["pg_now"], p["now_proof"]) in PG_OK) == (p["now_error"] == "0")


def boot_reply_valid(p, required):
    reply = p.get("boot_reply")
    if reply is None:
        return not required
    fail = p.get("first_fail") == "boot-up"
    if reply == "none":
        return p.get("release_sent") == "0" and not fail
    if p.get("release_sent") != "1":
        return False
    if reply in {"readback-0", "readback-1"}:
        return not fail
    return fail and (reply, p.get("first_error")) in {
        ("service-error", "-5"), ("unexpected", "-71")}


def pg_fields_valid(p, qualified=False, boot_required=False):
    if not boot_reply_valid(p, boot_required):
        return False
    for key, values in (("path", MD_PATH), ("step", MD_PWR_STEP), ("first_fail", MD_PWR_STEP),
                        ("undo", MD_UNDO), ("undo_fail", MD_UNDO), ("pg_fault", PG_STEP),
                        ("pg_step", PG_STEP), ("delay_step", PG_STEP)):
        if p.get(key) not in values:
            return False
    if any(p.get(k) not in PG_VALUE for k in ("pg_first", "pg_last", "last_first",
                                              "last_end", "delay_first", "pg_now")):
        return False
    if any(p.get(k) not in {"0", "1"} for k in MD_HELD + ("adopted", "release_sent")):
        return False
    for k in ("first_error", "undo_error", "cleanup", "pg_error", "last_error", "now_error"):
        if number(p, k) is None or not -4095 <= number(p, k) <= 0:
            return False
    for k in ("pg_reads", "last_reads", "delay_reads", "settled"):
        if number(p, k) is None or not 0 <= number(p, k) <= 24:
            return False
    for key, error in (("first_fail", "first_error"), ("undo_fail", "undo_error"),
                       ("pg_fault", "pg_error"), ("delay_step", "settled")):
        if (p[key] == "none") != (p[error] == "0"):
            return False
    for phase, reads, start, end in (("pg_fault", "pg_reads", "pg_first", "pg_last"),
                                      ("pg_step", "last_reads", "last_first", "last_end"),
                                      ("delay_step", "delay_reads", "delay_first", "delay_first")):
        unused = p[phase] == "none"
        if any((p[k] == "none") != unused for k in (start, end)) or (p[reads] == "0") != unused:
            return False
    if p["delay_step"] != "none" and number(p, "delay_reads") < 3:
        return False
    if qualified:
        return pg_proofs_valid(p)
    if PROOF_FIELDS.intersection(p):
        return False
    if p["pg_step"] != "none" and p["last_error"] == "0":
        if number(p, "last_reads") < 2 or p["last_end"] not in {"on", "off"}:
            return False
    return (p["pg_now"] in {"on", "off"}) == (p["now_error"] == "0")


def md_power_summary(lines, cycle=False, before=False, qualified=False, first=None, boot_required=False):
    """Render closed labels only. A clean CCCI status cannot mask a live PG."""
    p = fields(lines, "md_power=")
    if p == {"md_power": "unprobed"} and command_ok(lines) and not (cycle or before):
        return ["MD1 · драйвер ещё не зарегистрирован. Сам опрос регистрацию не запускает."]
    if not command_ok(lines) or p.get("md_power") != "bound" or not pg_fields_valid(p, qualified, boot_required):
        return ["СТОП. Нет согласованного снимка питания MD1."]
    out = [f"MD1 · участок {p['path']}, шаг {p['step']}, первый отказ {p['first_fail']} "
           f"({numeric(p,'first_error')}), возврат {p['undo']}, первый сбой возврата "
           f"{p['undo_fail']} ({numeric(p,'undo_error')}).",
           f"PG_MD · сейчас {p['pg_now']} ({numeric(p,'now_error')}), "
           f"последняя проверка {p['pg_step']} {p['last_first']} → {p['last_end']}, "
           f"чтений {numeric(p,'last_reads')}, код {numeric(p,'last_error')}."]
    if p.get("boot_reply", "none") != "none":
        out.append(f"BOOT_UP · {p['boot_reply']}. Готовность проверяется по HS1 и HS2.")
    if p["pg_fault"] != "none":
        out.append(f"PG_MD · первый сбой {p['pg_fault']}, {p['pg_first']} → {p['pg_last']}, "
                   f"чтений {numeric(p,'pg_reads')}, код {numeric(p,'pg_error')}.")
    if p["settled"] != "0":
        out.append(f"PG_MD · задержанных переходов {numeric(p,'settled')}, первый "
                   f"{p['delay_step']} с {p['delay_first']}, чтений {numeric(p,'delay_reads')}.")
    if p["pg_now"] in PG_SPLIT or p["pg_last"] in PG_SPLIT:
        out.append("В обозначении p/s/r указаны первый статус, второй статус и запрос питания.")
    if qualified:
        out.append(f"Проверка PG_MD · сейчас {p['now_proof']}, последняя {p['last_proof']}, "
                   f"при первом отказе {p['fault_proof']}.")
        if p["handoff_pg"] != "none":
            out.append(f"Первое отключение после LK · {p['handoff_pg']}, "
                       f"подтверждение {p['handoff_proof']}, чтений {numeric(p,'handoff_reads')}, "
                       f"код {numeric(p,'handoff_error')}.")
        if p["now_proof"] == "isolated":
            out.append("Второй статус остался высоким. Поставщик подтвердил отключение, "
                       "сброс, изоляцию и защиту обеих шин.")
    elif p["pg_fault"] == "first-off" and p["pg_last"] == "p0s1r0":
        out.append("В 0.13.4 подтверждения изоляции нет. Не повторяйте CCIF на этой версии.")
    off_now = ((p["pg_now"], p.get("now_proof")) in PG_OFF if qualified else p["pg_now"] == "off")
    off_last = ((p["last_end"], p.get("last_proof")) in PG_OFF if qualified else p["last_end"] == "off")
    if any(p[k] != "0" for k in MD_HELD) or p["cleanup"] != "0":
        out.append("СТОП. MD1 сохраняет ресурсы или не завершил остановку. Повторять запуск нельзя.")
    elif p["now_error"] != "0" or (p["pg_now"] != "on" if p["adopted"] == "0" else not off_now):
        out.append("СТОП. PG_MD не согласован с этапом приёма от LK.")
    elif (before or cycle) and any(p[k] != "0" for k in ("first_error", "undo_error", "pg_error")):
        out.append("СТОП. На этом цикле зафиксирована ошибка питания MD1.")
    elif cycle:
        if qualified and (first is None or p["handoff_error"] != "0" or
                          (first and (p["handoff_pg"], p["handoff_proof"]) not in PG_OFF) or
                          (not first and p["handoff_pg"] != "none")):
            out.append("СТОП. Первое выключение не согласуется с исходным состоянием LK.")
        elif not off_last or (p["path"], p["step"], p["undo"], p["pg_step"],
                p["last_error"], p["adopted"], p["release_sent"]) != (
                "running", "post-release", "complete", "stop-pg", "0", "1", "1"):
            out.append("СТОП. Не прослеживается полный цикл питания MD1.")
        else:
            out.append("PG_MD · после передачи запуска подтверждены отключение и возврат ресурсов.")
    elif p["adopted"] == "0":
        out.append("PG_MD включён со стороны LK. Linux ещё не принял домен.")
    return out


# The role receipt is cached by WMT. It may outlive the owning process.
# Never echo an arbitrary controller, kernel or scan string from the archive.
ROLE_COUNTERS = (
    "context change ap_request ap_fail beacon grant stale carrier ap_stop "
    "discovery scan_done scan_abort roc ready expired mgmt_tx mgmt_ack mgmt_rx "
    "pbc gc_request gc_up gc_fail gc_lost peer_in peer_out ptk key_ready gtk "
    "authorize data_rx data_tx blocked"
).split()


def wifi_roles_summary(data):
    if "wifi roles" not in data:
        return []
    rows = data["wifi roles"]
    state = fields(data.get("wifi", []), "state=")
    q = fields(rows, "wlan_roles=")
    attempt = number(q, "attempt")
    reason = q.get("first")
    error = number(q, "error")
    names = ["wlan_roles", "attempt", "first", "error"] + ROLE_COUNTERS
    invalid = ["Wi-Fi · счётчики ролей неполны или относятся к другой попытке WMT."]
    if (len(rows) != 2 or not command_ok(rows) or not command_ok(data.get("wifi", []))
            or list(q) != names or q.get("wlan_roles") != "1"
            or rows[0] != " ".join(f"{k}={q[k]}" for k in names)
            or attempt is None or not 0 <= attempt <= 4294967295
            or number(state, "attempt") != attempt or reason not in ["none"] + ROLE_COUNTERS
            or error is None or not -4095 <= error <= 0 or (error == 0) != (reason == "none")):
        return invalid
    nums = {k: number(q, k) for k in ROLE_COUNTERS}
    if any(v is None or not 0 <= v <= 65535 for v in nums.values()):
        return invalid
    if error and not nums[reason]:
        return invalid
    if not any(nums.values()):
        return []
    if not attempt:
        return invalid
    out = [f"Wi-Fi · попытка WMT {attempt}. Запросов AP/GO {nums['ap_request']}, "
           f"сбоев запуска {nums['ap_fail']}, ответов CNM {nums['grant']}, "
           f"включений несущей точки {nums['carrier']}, остановок {nums['ap_stop']}."]
    if error:
        out.append(f"Wi-Fi · первая ошибка в счётчиках ролей {reason} ({error}).")
    if nums["discovery"] or nums["roc"] or nums["gc_request"] or nums["pbc"]:
        out.append(f"Direct · поиск {nums['discovery']}, завершено {nums['scan_done']}, "
                   f"отменено {nums['scan_abort']}. Канал запрошен {nums['roc']}, "
                   f"готов {nums['ready']}. Служебные кадры TX {nums['mgmt_tx']}, "
                   f"ACK {nums['mgmt_ack']}, RX {nums['mgmt_rx']}. "
                   f"PBC {nums['pbc']}, запрос защищённого входа {nums['gc_request']}, "
                   f"ошибки входа {nums['gc_fail']}.")
    out.append(f"Wi-Fi · добавление участников {nums['peer_in']}, запросов PTK {nums['ptk']}, "
               f"подтверждений {nums['key_ready']}, запросов GTK {nums['gtk']}. "
               f"Локально пропущены RX {nums['data_rx']}, TX {nums['data_tx']}, "
               f"заблокировано {nums['blocked']}.")
    if "wifi link" not in data:
        return out
    link = data["wifi link"]
    role = fields(link, "wlan_role=")
    if not role:
        return out
    kind = role.get("wlan_role")
    live = fields(link, "wlan=")
    sample = fields(link, "wlan_attempt=")
    flags = ("negotiated", "group", "authorized", "dhcp_server")
    leases = number(role, "leases")
    peers = number(role, "peers")
    if (not command_ok(link) or number(sample, "wlan_attempt") != attempt
            or kind not in ("ap", "direct-go", "direct-client", "direct-join")
            or set(role) != {"wlan_role", "peers", "leases", *flags}
            or any(role[k] not in ("0", "1") for k in flags)
            or leases is None or not 0 <= leases <= 32 or peers is None or not 0 <= peers <= 16
            or live.get("wlan") != "online" or live.get("address") != "1"
            or live.get("subnet") != "1" or live.get("error") != "0" or live.get("cleanup") != "0"
            or live.get("profile") != "wpa2" or sample.get("phase") != "online"
            or sample.get("carrier") != "1"
            or fields(link, "wlan_security=") != {"wlan_security": "verified",
                                                "pairwise": "ccmp", "group": "ccmp"}
            or (role["dhcp_server"] == "1") != (kind in ("ap", "direct-go"))
            or (kind != "ap" and (role["group"] != "1" or role["authorized"] != "1"))
            or (role["negotiated"] == "1") != (kind in ("direct-go", "direct-client"))
            or (role["dhcp_server"] == "0" and leases)):
        return out + ["Wi-Fi · состояние активной роли не подтверждено для этой попытки."]
    out.append(f"Wi-Fi · владелец сеанса сообщил {kind}, CCMP, локальный IPv4. "
               f"Аренд от телефона {leases}. Передачу данных нужно подтвердить на втором устройстве.")
    return out


def wifi_summary(lines, current):
    w = fields(lines, "state=")
    state = w.get("state")
    if state not in ("off", "starting", "on", "stopping", "reset", "parked", "fault"):
        return ["Wi-Fi · нет достоверной строки WMT."]
    out = []
    out += calibration_summary(w)
    first = number(w, "first_error")
    if first:
        out.append(f"Wi-Fi · попытка {numeric(w,'attempt')}, первый отказ "
                   f"{known(w,'first_step',WIFI_STEP)} ({first}), этап Gen4m "
                   f"{numeric(w,'first_driver')}.")
        driver = number(w, "first_driver")
        if driver and driver in WIFI_DRIVER:
            out.append("Gen4m · " + WIFI_DRIVER[driver] + ".")
    if number(w, "nv_error"):
        out.append(f"Калибровка Wi-Fi · {known(w,'nv_step',NV_STEP)}, код {numeric(w,'nv_error')}.")
        if w.get("first_step") == "ufs_tur":
            out.append("Отказ при проверке готовности UFS до чтения калибровки.")
        out += gpt_note(w.get("first_step"), w.get("nv_step"))
    if state == "fault" or number(w, "cleanup") not in (0, None):
        out.append(f"СТОП. WMT не завершил переход. Код возврата ресурсов {numeric(w,'cleanup')}.")
    if state == "off" and any(number(w, k) == 1 for k in ("power", "grant")):
        out.append("СТОП. При выключенном Wi-Fi сохраняется питание или разрешение WMT.")
    if (state == "on" and command_ok(lines)
            and ("cal_mode" not in w or cal_valid(w, "start"))
            and all(number(w, k) == 1 for k in ("bound", "driver", "registered", "grant", "power"))
            and all(number(w, k) == 0 for k in ("driver_error", "error", "cleanup", "parked"))
            and number(w, "reset") != -115
            and (not current or ((number(w, "attempt") or 0) > 0 and
                 first is not None and number(w, "nv_error") == 0 and
                 number(w, "reset") is not None))):
        out.append("Wi-Fi · радиомодуль включён. Ассоциацию и DHCP показывает phone wifi link.")
    else:
        out.append(f"Wi-Fi · WMT {state}, этап {numeric(w,'stage')}, ошибка WMT {numeric(w,'error')}, "
                   f"ошибка драйвера {numeric(w,'driver_error')}, очистка {numeric(w,'cleanup')}.")
        if number(w, "error") and first is None:
            out.append("Первую причину по конечному состоянию WMT установить нельзя.")
        if not command_ok(lines):
            out.append("Команда Wi-Fi вернула ошибку либо осталась без отметки об успехе.")
    return out


def gpu_summary(data, current, before_frame=False):
    lines = data["gpu"]
    g = fields(lines, "state=")
    state = g.get("state")
    if state not in ("off", "starting", "armed", "active", "draining", "blocked"):
        return ["GPU · состояние недоступно."]
    out = []
    code, cleanup = number(g, "error"), number(g, "cleanup_error")
    if state == "blocked" or cleanup not in (0, None):
        out.append("СТОП. Возврат питания GPU не завершён. Повторный запуск исключён.")
    if code or cleanup or state == "blocked":
        out.append(f"GPU · {state}, причина {known(g,'reason',GPU_REASON)}, "
                   f"ошибка {numeric(g,'error')}, очистка {numeric(g,'cleanup_error')}.")
    if "opp_table" in g or "power_step" in g:
        out.append(f"Mali · таблица частот {numeric(g,'opp_table')}, "
                   f"этап питания {known(g,'power_step',GPU_STEP)}.")
    if "rail_entry" in g:
        entry = known(g, "rail_entry", RAIL_ENTRY)
        restored = known(g, "rail_return", RAIL_RETURN)
        out.append(f"Питание Mali · {entry}, исходные уровни "
                   f"{numeric(g,'initial_core_uv')}/{numeric(g,'initial_sram_uv')} мкВ, "
                   f"возврат {restored}.")
        if restored == "failed" or (state == "off" and restored == "pending"):
            out.append("СТОП. Исходные уровни питания GPU не подтверждены.")
    elif g.get("power_step") == "core_cold" and code == -16:
        out.append("Требовался выключенный VPROC2. Сверьте vproc2 и vsram_md в секции power.")
    if g.get("reason") == "jm_wa":
        out.append("СТОП. Ошибка штатной поправки Mali. Проверьте BL8000_FACTORY_IMAGE и код ошибки.")
    if state not in ("armed", "active"):
        if not (code or cleanup or state == "blocked"):
            out.append(f"GPU · {state}." if command_ok(lines) else "GPU · состояние недоступно.")
        return out
    khz, cap = number(g, "khz"), number(g, "ceiling_khz")
    if (not command_ok(lines) or code != 0 or cleanup != 0 or not khz or not cap
            or khz < 0 or cap < 0 or (current and
            (number(g, "opp_table") not in (1, 2, 3) or g.get("power_step") != "ready"))):
        out.append("СТОП. Параметры включённого GPU не подтверждены.")
    else:
        detail = "Состояние до графической пробы." if before_frame else "Отрисовка не проверена."
        out.append(f"GPU · {state}, {khz} кГц, потолок {cap} кГц. {detail}")
        if khz > cap:
            out.append("СТОП. Частота GPU выше указанного ограничения.")
    limits = fields(data.get("gpu limits", []), "thermal_valid=")
    if (not command_ok(data.get("gpu limits", [])) or limits.get("thermal_valid") != "1"
            or limits.get("inhibit") != "0" or number(limits, "error") != 0):
        out.append("СТОП. Нет подтверждения тепловой защиты при включённом GPU.")
    elif limits.get("battery_valid") != "1" or limits.get("pbm_valid") != "1":
        out.append("Предел GPU при неполных данных батареи или PBM составляет 385 МГц.")
        if (khz or 0) > 385000 or (cap or 0) > 385000:
            out.append("СТОП. Для частоты GPU не подтверждены условия питания.")
    return out


def driver_summary(data, current=False):
    """Separate current state from the reason for an earlier failure."""
    out = []
    owner = fields(data.get("sleep", []), "preflight ").get("owner")
    if owner in ("md", "gpu", "md-unavailable", "gpu-unavailable"):
        unit = "модема" if owner.startswith("md") else "GPU"
        why = "недоступно" if owner.endswith("-unavailable") else "указывает на занятость"
        out.append(f"На момент отчёта состояние {unit} {why}. Это препятствует системному сну.")
    if "wifi" in data:
        out.extend(wifi_summary(data["wifi"], current))
        out.extend(wifi_roles_summary(data))
    if "gpu" in data:
        out.extend(gpu_summary(data, current))
    return out


def modem_summary(lines, current):
    m = fields(lines, "lk=")
    if not m:
        return ["Состояние MD1 недоступно."]
    out = []
    if "hif_wake_error" in m:
        if m["hif_wake_error"] != "0":
            out.append(f"СТОП. Не снято пробуждение HIF, код {numeric(m,'hif_wake_error')}.")
        if any(number(m, k) for k in ("probe_hs1", "probe_reply", "probe_hs2", "early_sys")):
            out.append(f"CCIF · запрос HS1 {numeric(m,'probe_hs1')}, ответ AP {numeric(m,'probe_reply')}, "
                       f"приём HS2 {numeric(m,'probe_hs2')}. Ранние запросы {numeric(m,'early_sys')}, "
                       f"ответы {numeric(m,'sys_sent')}.")
    if "sbp_source" in m:
        source = known(m, "sbp_source", {"none", "default", "cxp", "nvm", "error", "ram"})
        out.append(f"Источник профиля SBP · {source}.")
    if "hs1_missing" in m and m["hs1_missing"] != "-1":
        missing = number(m, "hs1_missing")
        if (missing is None or not 0 <= missing < 64 or m.get("probe_hs1") != "1"
                or m.get("probe_reply") != "0" or m.get("probe_hs2") != "0"):
            out.append("СТОП. Поля отказа HS1 противоречат друг другу.")
        else:
            out.append(f"СТОП. Модем требует функцию HS1 №{missing}, которой нет в этом режиме.")
    if m.get("stage") == "stop-incomplete" or number(m, "cleanup") not in (None, 0):
        out.append(f"СТОП. Отключение MD1 не завершено, код {numeric(m,'cleanup')}.")
    lk_ok = m.get("lk") == "verified" and number(m, "lk_error") == 0
    if not lk_ok:
        out.append(f"MD1 · передача от LK не подтверждена. Этап {known(m,'lk',MD_LK)}, "
                   f"lk_error={numeric(m,'lk_error')}. Запуск отложить.")
        if any(number(m, key) == 1 for key in ("power", "grant", "ready")):
            out.append("СТОП. Состояние активного MD1 противоречит проверке LK.")
    if current:
        names = ("lk_header", "lk_bank", "lk_slots", "lk_nc", "lk_cache")
        out.append("LK · " + ", ".join(f"{k}={known(m,k,MD_FIELDS)}" for k in names) + ".")
        dma = known(m, "dma_check", MD_DMA)
        dp = known(m, "lk_dpmaif", MD_DMA)
        out.append(f"Мобильные данные · lk_dpmaif={dp}, dma_check={dma}, "
                   f"dma_error={numeric(m,'dma_error')}, ccif_only={numeric(m,'ccif_only')}.")
        mode = known(m, "dma_mode", {"none", "ccif", "eea", "strict"})
        profile_ok = m.get("md_profile") == "eea155" and m.get("eea_pack") == "1"
        eea_ok = profile_ok and dp == "guarded" and m.get("dma_error") == "0"
        if "dma_mode" in m:
            out.append(f"Режим памяти MD1 · {mode}. Проверка комплекта и слота EEA A "
                       + ("пройдена." if profile_ok else "не подтверждена."))
        if dma == "eea-profile":
            out.append("Нет совпадения EEA V09, загрузочных параметров слота A и проверенного комплекта.")
        if dma == "eea-visible":
            if not eea_ok or mode not in {"none", "eea", "ccif"}:
                out.append("СТОП. Несогласованная отметка проверки EEA.")
            else:
                out.append("Права и границы совпали. Скрытые флаги блокировки независимо не подтверждены.")
        if dma == "emi-swlock-shape":
            out.append("Права EMI совпали, подтверждение программной блокировки недоступно. IP DMA выключен.")
        elif dma in ("emi-ap-d1", "emi-md-d1"):
            out.append("Расхождение прав домена модема. Не меняйте настройки защиты.")
        if lk_ok and not all(m.get(k) == "ok" for k in names):
            out.append("СТОП. Состав проверок не согласуется с передачей MD1 от LK.")
            lk_ok = False
        if lk_ok and dp == "guarded" and dma == "unread" and m.get("grant") == "0":
            out.append("Права DPMAIF пока не сверены. Для отдельной проверки служит phone modem check-dma.")
        if lk_ok and (dp != "guarded" or number(m, "dma_error") or
                      (dma not in ("ok", "unread") and not (dma == "eea-visible" and eea_ok))):
            out.append("DPMAIF не подтверждён. Не запускайте мобильные данные.")
    if number(m, "error") or number(m, "power_error"):
        out.append(f"MD1 · последний отказ {known(m,'failed_at',MD_STAGE)}, "
                   f"код {numeric(m,'error')}, питание {numeric(m,'power_error')}.")
    if not command_ok(lines):
        return out + ["Чтение состояния MD1 не подтверждено."]
    if not lk_ok or any(x.startswith("СТОП.") for x in out):
        return out
    if m.get("ready") == "1":
        if (m.get("stage") != "ready" or m.get("state") != "4" or m.get("fs") != "1"
                or any(number(m, k) != 0 for k in ("error", "cleanup", "power_error"))
                or not all(m.get(k) == "1" for k in ("power", "prepared", "grant"))
                or (current and (m.get("ccif_only") not in ("0", "1") or
                    ("dma_mode" in m and ((m["ccif_only"] == "1" and mode != "ccif") or
                     (m["ccif_only"] == "0" and mode not in {"eea", "strict"}) or
                     (mode == "eea" and not eea_ok))) or
                    (m["ccif_only"] == "0" and (dp != "guarded" or
                     not (dma == "ok" or (dma == "eea-visible" and eea_ok and mode == "eea")) or
                     number(m, "dma_error") != 0))))):
            out.append("СТОП. Сигнал готовности MD1 противоречит другим полям.")
        elif m.get("ccif_only") == "1":
            out.append("MD1 · завершены HS1 и HS2 в режиме CCIF без IP. Регистрация в сети не проверена.")
        else:
            out.append("Оба этапа запуска MD1 завершены. Регистрация и передача данных проверяются отдельно.")
    else:
        out.append(f"MD1 · LK проверен, этап {known(m,'stage',MD_STAGE)}, "
                   f"готовность {numeric(m,'ready')}, владение питанием {numeric(m,'power')}.")
    return out


def meter_trace(m):
    """Report only bounded phase labels and counters. Never recover rejected samples."""
    if "timeout" not in m:
        if (m.get("stage") == "conversion" and m.get("detail") == "deadline"
                and m.get("channel") == "5" and m.get("pause") == "none"
                and m.get("error") == "-110" and 0 < (number(m, "elapsed_ms") or 0) < 1200):
            return ["Истекло окно канала IBUS. Предыдущие два канала пройдены. "
                    "В этом формате причина задержки внутри канала не записана."]
        return []
    timeout = known(m, "timeout", {"none", "channel", "total", "channel_reserve",
                                    "total_reserve", "polls", "age", "external"})
    retry = known(m, "retry", {"none", "reassert", "quiet"})
    at = known(m, "at", METER_STEP | {"settle", "pause", "resume", "before_guard", "guard",
                                      "before_poll", "after_lock", "after_poll", "after_report",
                                      "poll_limit", "finish"})
    names = ("polls", "ready", "tagged", "matched", "candidate", "fenced", "prev_pauses",
             "die_ms", "vbus_ms", "phase_ms", "fail_ms", "armed_ms", "guard_ms",
             "first_ms", "ack_ms", "elapsed_ms")
    values = [number(m, k) for k in names]
    if ("?" in (timeout, at, retry) or
            any(x is None or not 0 <= x <= 0xffffffff for x in values)):
        return ["Неполная телеметрия MT6360. Сохраните исходную строку отказа."]
    polls, ready, tagged, matched, candidate, fenced, previous = values[:7]
    die, vbus, phase, fail, armed, guard, first, ack, elapsed = values[7:]
    if not (max(ready, tagged) <= polls <= 26 and matched <= min(ready, tagged) and
            ready + tagged - matched <= polls and max(candidate, fenced) <= 1 and previous <= 3 and
            max(guard, first, ack) <= armed <= phase <= fail <= elapsed):
        return ["Счётчики или время MT6360 противоречат друг другу. Сохраните строку отказа."]
    out = [f"MT6360 · timeout={timeout}, место {at}, переход {retry}, предыдущие паузы {previous}.",
           f"Опросов {polls}, с событием {ready}, с ожидаемым номером {tagged}, совпадений {matched}. "
           f"Сброс подтверждён в текущем состоянии — {fenced}.",
           f"Время, мс · температура {die}, напряжение {vbus}, текущий этап {phase}, "
           f"после включения канала {armed}, выдержка {guard}, первый отказ от начала {fail}."]
    if first or ack:
        out.append(f"Первое совпадение на {first} мс, подтверждение сброса на {ack} мс. "
                   "Ноль означает отсутствие отметки.")
    if candidate:
        out.append("Отчёт АЦП был получен и отброшен при последующей проверке.")
    elif polls and not ready:
        out.append("При опросе событие ADC_DONE не наблюдалось.")
    elif ready and not matched:
        out.append("При готовности АЦП номер канала не совпал с ожидаемым.")
    return out


def meter_summary(lines, current):
    m = fields(lines, "stage=")
    if not m:
        return ["Измерения входа USB нет. Уставки тока не показывают потребление."], None, None
    vin, ua, die = [number(m, k) for k in ("vbus_uv", "ibus_ua", "die_c")]
    ok = (command_ok(lines) and m.get("stage") == "ok" and m.get("error") == "0"
          and m.get("blocked") == "0" and number(m, "cleanup") in (0, None)
          and m.get("online") == "1" and None not in (vin, ua, die)
          and vin > 0 and ua >= 0 and die < 120)
    if ok and current:
        rd, rv, ri, elapsed = (number(m, k) for k in
                               ("raw_die", "raw_vbus", "raw_ibus", "elapsed_ms"))
        ok = (None not in (rd, rv, ri, elapsed) and 0 < rd < 65535 and 0 < rv < 65535
              and 0 <= ri < 65535 and 225 <= elapsed < 1200
              and die == int((rd * 105 - 8000) / 100) and vin == rv * 6250
              and ua in (ri * 1900, ri * 2500) and "cleanup" not in m and "detail" not in m
              and not any(k in m for k in ("timeout", "retry", "candidate", "fail_ms", "pause")))
    if ok:
        power = vin * ua / 1e12
        return [f"Вход MT6360 {vin/1e6:.3f} В, {ua/1e3:.1f} мА, около {power:.3f} Вт, "
                f"кристалл {die} °C. Напряжение и ток измерены последовательно."], power, die
    out = [f"Входная мощность недоступна, этап {known(m,'stage',METER_STEP)}, "
           f"ошибка {numeric(m,'error')}, blocked={numeric(m,'blocked')}, "
           f"канал {numeric(m,'channel')}, {numeric(m,'elapsed_ms')} мс."]
    if "detail" in m or "cleanup" in m:
        out.append(f"MT6360 · detail={known(m,'detail',METER_DETAIL)}, cleanup={numeric(m,'cleanup')}.")
    if "pause" in m:
        phase = known(m, "pause", {"none", "verify", "stop", "settle", "clear", "rearm", "guard", "fresh"})
        out.append(f"MT6360 · последний этап проверки повторного сигнала ADC_DONE — {phase}.")
    if m.get("detail") == "sticky" and m.get("channel") == "8":
        out.append("Сигнал готовности остался активным на канале температуры. Замера IBUS нет.")
    out += meter_trace(m)
    if (m.get("blocked") == "1" or number(m, "cleanup") not in (0, None)
            or m.get("stage") in ("blocked", "restore", "die-range")):
        out.append("СТОП. Прекратите активные измерения и сохраните строку MT6360.")
    elif m.get("stage") == "ok":
        out.append("Вход не обнаружен." if m.get("online") == "0" else
                   "Показания неполны или противоречивы. Мощность не рассчитана.")
    return out, None, None


def describe(rows, log=None):
    data = sections(rows)
    out = [f"{rows[1][7:]} · время от старта {rows[2][9:]} с"]
    heat,display = data["heat"], data["display"]
    path = fields(heat, "USB profile ")
    profile = token(path,"profile")
    cable = fields(heat, "cable ")
    speed = next((x.split()[-1] for x in heat if x.startswith("speed ") and
                  x.split()[-1] in {"high-speed","super-speed","full-speed","super-speed-plus"}),"?")
    def scalar(key):
        value = next((s.split()[-1] for s in display if s.startswith(key+" ")),"")
        return value if re.fullmatch(r"\d{1,4}",value) else "?"
    brightness, blank = scalar("actual"), scalar("bl_power")
    policy = f"профиль {profile}, число PHY {token(path,'phys')}" if path else "профиль не записан"
    out.append(f"USB {speed}, {policy}. Яркость {brightness}, bl_power {blank}.")
    expected = {"dt": ("2", "1", "0"), "usb2": ("1", "0", "1")}
    if profile in expected and (path.get("layout") != "bl8000" or
            tuple(path.get(k) for k in ("phys","u3_drd","u3_mask")) != expected[profile]):
        out.append("Набор ресурсов USB для этого профиля не подтверждён.")
        profile = "?"
    counters = {}
    if log is not None:
        counters = {k:sum(bool(re.search(p,line)) for line in log) for k,(p,_) in ERRORS.items()}
    elif "boot counters" in data:
        stats = fields(data["boot counters"],"log_rows=")
        counters = {k:number(stats,k) for k in ERRORS}
    if not counters or any(v is None for v in counters.values()):
        out.append("Нет полных счётчиков сообщений ядра.")
    else:
        found = [f"  {ERRORS[k][1]} — {v}" for k,v in counters.items() if v]
        if found:
            out.append("Сообщения в доступном фрагменте журнала")
            out.extend(found)
        else:
            out.append("В доступном фрагменте журнала искомых сообщений нет.")
    out.append(storage_line(data["storage"]))
    boot = fields(data.get("boot counters", []), "log_rows=")
    out += link_summary(data)
    out += handoff_summary(display)
    out += native_summary(display)
    out += ufs_marks(boot)
    idle = fields(heat, "idle ")
    if idle.get("infra_cause") == "all_ones" and idle.get("infra") == "unavailable":
        observation = known(idle, "infra_dcm_boot",
                            {"reference", "other", "partial", "all_ones", "all_zero", "unknown"})
        out.append(f"Дисплей · дополнительные поля INFRA недостоверны, "
                   f"маска {numeric(idle,'infra_invalid')}, DCM при загрузке {observation}. "
                   f"RDMA UF {numeric(idle,'rdma_uf')}, abnormal {numeric(idle,'rdma_abnormal')}.")
    touch = fields(data["touch"],"running=")
    gpio = fields(data["touch"],"dt=")
    if (touch.get("step") == "lines" and touch.get("error") == "-67" and
            gpio.get("reset25","").startswith("0/1/0/")):
        out.append("Сенсор остановлен на GPIO25 до обмена SPI. Значение 00000000 не является считанным PID.")
    elif (touch.get("backend") == "spi1" and touch.get("verified") == "90624" and
          touch.get("pid") == "78071c05" and touch.get("step") == "running" and
          touch.get("iram") == "probe" and
          touch.get("running") == "1" and touch.get("error") == "0" and touch.get("blocked") == "0"):
        out.append(f"Сенсор SPI1 запущен, проверены 90 624 байта, кадров {token(touch,'frames')}, отброшено {token(touch,'rejected')}.")
    else:
        out.append(f"Сенсор · этап {token(touch,'step')}, ошибка {token(touch,'error')}, блокировка {token(touch,'blocked')}.")
    out.extend(sensor_lines(data))
    battery = fields(data.get("battery",[]),"voltage_uv=")
    uv,ua,temp = [number(battery,k) for k in ("voltage_uv","current_ua","temp_decic")]
    if all(battery.get(k) == "0" for k in ("voltage_err","current_err","temp_err")) and None not in (uv,ua,temp):
        out.append(f"Батарея {uv/1e6:.3f} В, {ua/1e3:+.1f} мА, {temp/10:.1f} °C, оценка мощности батареи {uv*ua/1e12:+.3f} Вт (плюс в аккумулятор).")
    else:
        out.append("Измерение батареи отсутствует или неполно.")
    charge = fields(data.get("charger",[]),"state=")
    alarm = False
    if charge:
        out.append(f"MT6360 {token(charge,'state')}, заданные ICHG/AICR {token(charge,'ichg_set_ua')}/{token(charge,'aicr_set_ua')} мкА.")
        alarm = charge.get("state")=="fault" or any(charge.get(k)=="1" for k in ("thermal_regulation","timer_flag","vbus_overvoltage"))
        if alarm:
            out.append("Есть признак ограничения или аварии зарядки. Остановите испытание.")
    cellular = rows[1].startswith(("kernel=4.19.191-bl8000-0.14", "kernel=4.19.191-bl8000-0.15", "kernel=4.19.191-bl8000-0.16"))
    is_013 = cellular or rows[1].startswith("kernel=4.19.191-bl8000-0.13")
    measured, power, die = meter_summary(data.get("usb-meter", []), is_013)
    out.extend(measured)
    out.append("Температура разъёма и место выделения тепла не определены.")
    if not re.search(r"-0\.[45]", rows[1]):
        out.extend(port_report.describe(data, rows[1].endswith("-lab")))
        if not rows[1].startswith("kernel=4.19.191-bl8000-0.6"):
            out.extend(sleep_summary(data.get("sleep", [])))
        if any(s.startswith("СТОП.") for s in out):
            alarm = True
    if "sim" in data:
        sim = fields(data["sim"], "board=")
        if sim.get("board") == "1" and "result=ok" in data["sim"]:
            pin = token(sim,"hotplug_raw") if sim.get("hotplug_error") == "0" else "?"
            levels = [token(sim, k+"_on") if sim.get(k+"_error") == "0" else "?"
                      for k in ("vsim1", "vsim2")]
            out.append(f"Общий контакт лотка {pin}, питание VSIM1/2 {levels[0]}/{levels[1]}. "
                       "Состояние карт определяется ответом модема.")
        else:
            out.append("Разводка SIM или чтение сведений о лотке не подтверждены.")
    if "modem" in data:
        out.extend(modem_summary(data["modem"], is_013))
    if "modem power-status" in data:
        out.extend(md_power_summary(data["modem power-status"],
                                    boot_required=cellular,
                                    qualified=cellular or rows[1].startswith(("kernel=4.19.191-bl8000-0.13.5",
                                                                  "kernel=4.19.191-bl8000-0.13.6",
                                                                  "kernel=4.19.191-bl8000-0.13.7",
                                                                  "kernel=4.19.191-bl8000-0.13.8",
                                                                  "kernel=4.19.191-bl8000-0.13.9",
                                                                  "kernel=4.19.191-bl8000-0.13.10",
                                                                  "kernel=4.19.191-bl8000-0.13.11",
                                                                  "kernel=4.19.191-bl8000-0.13.12"))))
    out.extend(driver_summary(data, is_013))
    if any(line.startswith("СТОП.") for line in out):
        alarm = True
    if alarm or cable.get("online") != "1" or cable.get("attach") != "1":
        profile = "?"
    conditions = (speed,brightness,blank,token(cable,"type"),token(charge,"state"),
                  token(charge,"ichg_set_ua"),token(charge,"aicr_set_ua"))
    return out, Evidence(profile,power,die,conditions)


def compare(a,b):
    if a.power is None or b.power is None:
        return "Не хватает двух успешных измерений MT6360."
    if set((a.profile,b.profile))!={"dt","usb2"} or a.conditions!=b.conditions or "?" in a.conditions:
        return "Разные условия или одинаковые профили. Сравнение не выполняется."
    if a.profile=="usb2":
        a,b=b,a
    return (f"USB2 минус обычный профиль · вход {b.power-a.power:+.3f} Вт, кристалл {b.die-a.die:+d} °C. "
            "Нагрузка, исходная температура и время нагрева требуют отдельного сопоставления.")


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('report',type=Path)
    parser.add_argument('--dmesg',type=Path,help="фрагмент dmesg той же загрузки")
    parser.add_argument('--compare',type=Path,help="второй файл phone-collect --meter")
    a=parser.parse_args()
    try:
        out, first = describe(read(a.report),read(a.dmesg) if a.dmesg else None)
        print("\n".join(out))
        if a.compare:
            out, second = describe(read(a.compare))
            print("\n"+"\n".join(out))
            print(compare(first,second))
    except (OSError,ValueError) as err:
        parser.error(str(err))


if __name__=="__main__":
    sys.exit(main())
