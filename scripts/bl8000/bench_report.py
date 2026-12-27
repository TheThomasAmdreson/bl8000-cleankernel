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
            or not re.fullmatch(r"kernel=4\.19\.191-bl8000-(?:0\.4\.2|0\.5(?:\.1)?(?:-iram)?|0\.(?:[67]|(?:8|9|10|11)\.[1-9]|12)(?:-iram|-lab)?)", lines[1])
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


def driver_summary(data):
    """Only numeric states and known labels. Never echo arbitrary report data."""
    out = []

    def numeric(obj, key):
        value = number(obj, key)
        return str(value) if value is not None else "?"

    owner = fields(data.get("sleep", []), "preflight ").get("owner")
    if owner in ("md", "gpu", "md-unavailable", "gpu-unavailable"):
        unit = "модема" if owner.startswith("md") else "GPU"
        why = "недоступно" if owner.endswith("-unavailable") else "указывает на занятость"
        out.append(f"На момент отчёта состояние {unit} {why}. Это препятствует системному сну.")
    if "wifi" in data:
        lines = data["wifi"]
        wifi = fields(lines, "state=")
        state = wifi.get("state")
        if "result=ok" not in lines or state not in (
                "off", "starting", "on", "stopping", "reset", "parked", "fault"):
            out.append("Wi-Fi · нет достоверной строки WMT.")
        elif state == "fault" or number(wifi, "cleanup") not in (0, None):
            out.append("СТОП. WMT не завершил переход. Повторно включать Wi-Fi пока нельзя.")
        elif state == "on" and all(number(wifi, k) == 1 for k in
                ("bound", "driver", "registered", "grant", "power")) and all(
                number(wifi, k) == 0 for k in ("driver_error", "error", "cleanup", "parked")):
            out.append("Wi-Fi · радиомодуль включён. Ассоциацию и DHCP показывает phone wifi link.")
        else:
            out.append(f"Wi-Fi · WMT {state}, этап {numeric(wifi, 'stage')}, "
                       f"ошибка драйвера {numeric(wifi, 'driver_error')}.")
    if "gpu" in data:
        lines = data["gpu"]
        gpu = fields(lines, "state=")
        state = gpu.get("state")
        if "result=ok" not in lines or state not in (
                "off", "starting", "armed", "active", "draining", "blocked"):
            out.append("GPU · состояние недоступно.")
        elif state == "blocked" or number(gpu, "cleanup_error") not in (0, None):
            out.append("СТОП. Возврат питания GPU не завершён. Повторный запуск исключён.")
        else:
            khz = number(gpu, "khz")
            cap = number(gpu, "ceiling_khz")
            if state in ("armed", "active") and khz and cap:
                out.append(f"GPU · {state}, {khz} кГц, потолок {cap} кГц.")
                if khz > cap:
                    out.append("СТОП. Частота GPU выше указанного ограничения.")
            else:
                out.append(f"GPU · {state}.")
            if gpu.get("reason") == "jm_wa":
                out.append("СТОП. Ошибка штатной поправки Mali. Проверьте BL8000_FACTORY_IMAGE и код ошибки.")
            if state in ("armed", "active"):
                limits = fields(data.get("gpu limits", []), "thermal_valid=")
                if ("result=ok" not in data.get("gpu limits", []) or
                        limits.get("thermal_valid") != "1" or limits.get("inhibit") != "0" or
                        number(limits, "error") != 0):
                    out.append("СТОП. Нет подтверждения тепловой защиты при включённом GPU.")
                elif limits.get("battery_valid") != "1" or limits.get("pbm_valid") != "1":
                    out.append("Предел GPU при неполных данных батареи или PBM составляет 385 МГц.")
                    if (khz or 0) > 385000 or (cap or 0) > 385000:
                        out.append("СТОП. Для частоты GPU не подтверждены условия питания.")
    return out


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
    meter = fields(data.get("usb-meter",[]),"stage=")
    vin, current, die = [number(meter,k) for k in ("vbus_uv","ibus_ua","die_c")]
    power = None
    if (meter.get("stage")=="ok" and meter.get("error")=="0" and meter.get("blocked")=="0"
            and meter.get("online")=="1" and "result=ok" in data.get("usb-meter",[])
            and None not in (vin,current,die) and vin>0 and current>=0):
        power = vin*current/1e12
        out.append(f"Вход MT6360 {vin/1e6:.3f} В, {current/1e3:.1f} мА, около {power:.3f} Вт, кристалл {die} °C.")
    elif meter:
        out.append(f"Входная мощность недоступна, этап {token(meter,'stage')}, ошибка {token(meter,'error')}, blocked={token(meter,'blocked')}.")
    else:
        out.append("Измерения входа USB нет. Уставки тока не показывают потребление.")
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
        md = fields(data["modem"], "lk=")
        if not md or "result=ok" not in data["modem"]:
            out.append("Состояние MD1 недоступно.")
        elif number(md, "cleanup") not in (None, 0):
            out.append("СТОП. Отключение MD1 завершилось с ошибкой. Повторный запуск исключён.")
            alarm = True
        elif (md.get("ready") == "1" and md.get("stage") == "ready"
              and md.get("state") == "4" and md.get("fs") == "1"):
            out.append("Оба этапа запуска MD1 завершены. Регистрация в сети проверяется отдельно.")
        else:
            out.append(f"MD1, передача от LK {token(md,'lk')}, этап {token(md,'stage')}, "
                       f"предыдущий отказ {token(md,'failed_at')}, код {token(md,'error')}.")
    out.extend(driver_summary(data))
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
