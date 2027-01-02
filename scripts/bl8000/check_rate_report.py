#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Проверить один текстовый отчёт phone-refresh-check без доступа к устройству."""
import argparse
import os
from pathlib import Path
import re
import stat
import statistics
import sys

LIMIT = 16 * 1024
POWER = "source generation changes transitions code charge_enable aicr_set_ua ichg_set_ua cv_set_uv"
GCE = "tests submits done vfp_tests vfp_submits vfp_done"
RATE = "ms hz measured_mhz changes at_ms"
POINT = (RATE + " level clock_khz home active shows switches restores delivered vblanks receipt "
         "created freed maps unmaps starts stops callbacks cadence_us " + GCE)
SAMPLE = ("index hz level start_ms end_ms " + POWER + " voltage_uv current_ua temp_decic vbif_mv "
          "ntc_mv fg_raw vbus_uv ibus_ua die_c raw_die raw_vbus raw_ibus elapsed_ms")
# MT6359P Fg_Temperature_Table, Image +0x1e77394. First point -40 C, step 5 C.
OHMS = (195652,148171,113347,87559,68237,53650,42506,33892,27219,22021,
        17926,14674,12081,10000,8315,6948,5834,4917,4161,3535,3014)
PORCH = {60: 2584, 90: 889, 120: 40}


def require(value, reason):
    if not value:
        raise ValueError(reason)


def fields(line):
    result = {}
    for token in line.split(" "):
        require(re.fullmatch(r"[a-z_0-9]+=[A-Za-z0-9_.-]{1,35}", token), "Неверное поле отчёта.")
        key, value = token.split("=")
        require(key not in result, "Повтор поля отчёта.")
        result[key] = value
    return result


def numbers(row, key, value, keys):
    require(row.get(key) == value and set(row) == {key, *keys.split()},
            "Не совпадают этап или состав полей.")
    out = {}
    for k in keys.split():
        v = row[k]
        require(re.fullmatch(r"0|-?[1-9][0-9]{0,17}", v), "Некорректное число.")
        x = int(v)
        if k not in ("current_ua", "temp_decic", "die_c"):
            require(x >= 0, "Недопустимая отрицательная величина.")
        out[k] = x
    return out


def delta(prev, cur, wanted):
    for k, n in wanted.items():
        require(cur[k]-prev[k] == n, f"Неверное изменение счётчика {k}.")


def validity(p):
    a = p["aicr_set_ua"]
    require(1 <= p["level"] <= 255 and p["source"] in (1,2) and p["generation"]
            and p["code"] in (0,1,2) and p["charge_enable"] in (0,1)
            and 100000 <= a <= 3250000 and a%50000 == 0
            and 100000 <= p["ichg_set_ua"] <= 5000000 and p["ichg_set_ua"]%100000 == 0
            and 3900000 <= p["cv_set_uv"] <= 4710000 and p["cv_set_uv"]%10000 == 0,
            "Недостоверная исходная яркость или конфигурация источника.")


def cdiv(a,b):
    return (abs(a)//b) * (-1 if a < 0 else 1)


def battery_temperature(vbif, ntc, ua):
    require(2500 <= vbif <= 3000 and 200 <= ntc < vbif, "Неверная пара VBIF/NTC.")
    shift = cdiv(cdiv(ua,1000)*75,10000)
    require(2500 <= vbif-shift <= 3000 and ntc-shift > 0, "Нет опорного напряжения.")
    ohm = 24000*(ntc-shift)//(vbif-ntc)
    for i, (high, low) in enumerate(zip(OHMS,OHMS[1:])):
        if low <= ohm <= high:
            base = -40 + 5*i
            return cdiv(((ohm-low)*base + (high-ohm)*(base+5))*10,high-low)
    raise ValueError("Термистор вне заводской таблицы.")


def power_pair(row, initial):
    require(all(row[k] == v for k,v in initial.items()), "Источник или яркость изменились.")
    raw = row["fg_raw"]
    require(raw <= 65535, "Неверный код FG.")
    magnitude = 65535 - raw if raw >= 32768 else raw
    ua = (magnitude * 610352 // 100000) * 980 // 1000 * (-100 if raw >= 32768 else 100)
    uv = row["voltage_uv"]
    require(3495000 <= uv < 4450000 and uv%1000 == 0 and ua == row["current_ua"]
            and 160 <= row["temp_decic"] < 390
            and row["temp_decic"] == battery_temperature(row["vbif_mv"],row["ntc_mv"],ua),
            "Показания батареи, знак тока или термистор не подтверждены.")
    scale = 1900 if initial["aicr_set_ua"] < 400000 else 2500
    bus = row["vbus_uv"]
    draw = row["ibus_ua"]
    require(1 <= row["raw_die"] < 65535 and row["raw_ibus"] < 65535
            and cdiv(row["raw_die"]*105-8000,100) == row["die_c"] and 0 <= row["die_c"] < 65
            and 4750000 <= bus <= 5250000 and row["raw_vbus"]*6250 == bus
            and row["raw_ibus"]*scale == draw, "Не подтверждён вход MT6360.")
    # Products in pW. The sign of the battery current is positive for charging.
    return bus*draw, uv*ua, bus*draw-uv*ua


def mode(row,hz):
    vfp = PORCH[hz]
    khz = (1128*(2500+vfp)*hz + 500)//1000
    require(row["hz"] == hz and row["clock_khz"] in (khz,339927,341644),
            "Не совпадает режим разъёма DSI.")
    # LS and native DJ use distinct fixed tables. The wider inherited
    # DJ uses a nominal clock recalculated for its horizontal total.
    return "lk-wide" if row["clock_khz"] == khz else str(row["clock_khz"])


def rate(row,hz):
    # /proc/uptime is truncated to centiseconds. at_ms is CLOCK_BOOTTIME.
    require(row["hz"]==hz and hz*950 <= row["measured_mhz"] <= hz*1050 and
            row["at_ms"]>0 and -10 <= row["ms"]-row["at_ms"] <= 3000,
            "Устаревший замер или неверная частота развёртки.")
    require(row["submits"]==row["done"] and row["vfp_tests"]==row["vfp_submits"]==row["vfp_done"]
            and row["tests"]>=row["vfp_tests"] and row["submits"]>=row["tests"],
            "Счётчики GCE противоречат друг другу.")


def study(data):
    require(len(data)<=LIMIT and data.endswith(b"\n") and
            not re.search(br"[^\x20-\x7e\n]",data),"Размер или кодировка отчёта не подходят.")
    rows = [fields(l) for l in data.decode("ascii").splitlines()]
    require(2<=len(rows)<=22 and len(rows[0])==4 and
            rows[0].get("format")=="bl8000-rate-v1" and rows[0].get("release")=="0.16"
            and rows[0].get("target") in ("90","60") and rows[0].get("energy") in ("0","1"),
            "Ожидается отчёт phone-refresh-check версии 0.16.")
    hz = int(rows[0]["target"])
    energy = rows[0]["energy"]=="1"
    if rows[-1]!={"result":"0","stage":"complete","last":"back"}:
        stage = rows[-1].get("stage","")
        detail = "нет полного подтверждения возврата"
        if re.fullmatch(r"initial|admission|(?:base|low|back)-(?:pre|measure|drm|request|"
                        r"probe|flip|receipts|settle|battery|meter|recheck|after-sample)",stage):
            detail = "остановка на этапе "+stage
        raise ValueError("Испытание прервано, "+detail+". Сохраните phone display.")
    require(len(rows)==(22 if energy else 10),"Неполная или лишняя последовательность этапов.")
    initial = numbers(rows[1],"input","stable","level "+POWER)
    validity(initial)
    report = [f"Основной экран 0.16 · 120 → {hz} → 120 Гц · подсветка {initial['level']}/255"]
    path = iter(rows[2:-1])
    windows = []
    prev = None
    stamp = 0
    clock_family = None
    for tag, target in (("base",120),("low",hz),("back",120)):
        if prev is not None:
            change = numbers(next(path),"transfer",tag,RATE+" "+GCE)
            rate(change,target)
            require(0 < change["ms"] - stamp <= 5000 and change["at_ms"] > prev["at_ms"] and
                    change["at_ms"] >= stamp-10, "Не подтверждено время переключения.")
            delta(prev, change, dict(changes=1, tests=1, submits=2, done=2,
                                    vfp_tests=1, vfp_submits=1, vfp_done=1))
            flip = numbers(next(path),"flips",tag,"ms hz vfp clock_khz sequence done copies")
            mode(flip,target)
            require(0 < flip["ms"] - change["ms"] <= 12000 and flip["done"]==4 and flip["copies"]==0
                    and flip["vfp"]==PORCH[target] and 0 < flip["sequence"]<2**32,
                    "Не подтверждена смена четырёх кадров.")
            stamp = flip["ms"]
        cur = numbers(next(path),"point",tag,POINT)
        rate(cur,target)
        family = mode(cur,target)
        if clock_family is None:
            clock_family = family
        require(clock_family == family,"В отчёте смешаны разные варианты синхронизации панели.")
        require(cur["ms"]>stamp and (prev is None or cur["ms"]-stamp<=5000) and
                cur["level"]==initial["level"] and cur["active"]==cur["home"]
                and cur["home"] in (0,2) and cur["delivered"]>=4 and cur["restores"]>=1
                and cur["shows"]>=5 and cur["created"]==cur["freed"] and cur["maps"]==cur["unmaps"]
                and cur["starts"]==cur["stops"]>0 and cur["vblanks"]>0 and cur["callbacks"]>=cur["vblanks"]
                and cur["receipt"]>0 and 750000 <= cur["cadence_us"]*target <=1250000,
                "Нарушены ритм DSI, освобождение объектов или исходные условия.")
        if prev is not None:
            require(cur["clock_khz"]==flip["clock_khz"] and cur["at_ms"]>change["at_ms"]
                    and cur["at_ms"]>=flip["ms"]-10 and
                    ((cur["receipt"]-flip["sequence"]) & 0xffffffff) < 0x80000000,
                    "Данные DRM не соответствуют новому интервалу.")
            delta(prev,cur,dict(changes=1,home=0,active=0,shows=5,switches=6,restores=1,
                                delivered=4,created=2,freed=2,maps=0,unmaps=0,starts=2,stops=2,
                                tests=3,submits=10,done=10,vfp_tests=1,vfp_submits=1,vfp_done=1))
            require(all(cur[k]-prev[k]>=12 for k in ("vblanks","receipt")) and
                    cur["callbacks"]-prev["callbacks"]>=14,"Недостаточно событий аппаратного кадра.")
        prev,stamp = cur,cur["ms"]
        report.append(f"Режим {target} Гц, VFP {PORCH[target]}, измерено по RDMA "
                      f"{cur['measured_mhz']/1000:.3f} Гц, последний интервал DSI {cur['cadence_us']} мкс.")
        if not energy:
            continue
        series=[]
        for i in range(1,4):
            obs=numbers(next(path),"sample",tag,SAMPLE)
            require(obs["index"]==i and obs["hz"]==target and 1900<=obs["start_ms"]-stamp<=5000
                    and 225<=obs["elapsed_ms"]<1200
                    and obs["elapsed_ms"]-10<=obs["end_ms"]-obs["start_ms"]<=3000,
                    "Выборки слишком близки, просрочены или перепутаны.")
            series.append(power_pair(obs,initial))
            stamp=obs["end_ms"]
        settled = numbers(next(path),"settled",tag,RATE)
        require(settled["changes"]==cur["changes"] and settled["hz"]==target
                and 0<settled["ms"]-stamp<=5000 and settled["at_ms"]>=stamp-10
                and -10<=settled["ms"]-settled["at_ms"]<=3000 and
                target*950<=settled["measured_mhz"]<=target*1050,
                "Не подтверждена частота после измерений.")
        stamp=settled["ms"]
        windows.append(series)
    report.append("Два переключения VFP, восемь смен кадров и возврат в 120 Гц подтверждены счётчиками.")
    if energy:
        report += power_summary(windows,hz)
    report.append("Видимость изображения и отсутствие ряби подтверждает оператор.")
    return report


def power_summary(windows,hz):
    out=["Три последовательные пары измерений в каждом окне. Ниже медианы в мВт.",
         "Знак тока батареи положителен при заряде."]
    for name,obs in zip(("120 до",str(hz),"120 после"),windows):
        usb,bat,rest=(statistics.median(v)/1e9 for v in zip(*obs))
        out.append(f"{name} · вход MT6360 {usb:.1f}, батарея {bat:+.1f}, разность {rest:.1f}.")
    key=[[row[2]/1e9 for row in w]for w in windows]
    base,target,back=(statistics.median(x)for x in key)
    delta=target-(base+back)/2
    out.append(f"Изменение разности к среднему двух контрольных медиан {delta:+.1f} мВт. "
               f"Дрейф контролей {back-base:+.1f} мВт.")
    all_control=key[0]+key[2]
    if (min(min(x) for x in key) < 0 or abs(back-base)>=abs(delta)
            or (min(key[1])<=max(all_control) and max(key[1])>=min(all_control))):
        out.append("Результаты перекрываются, несогласованны или дрейф сопоставим с изменением. "
                   "Вывод об экономии делать нельзя.")
    out.append("Разность включает нагрузку устройства и потери преобразования. "
               "Каналы сняты по очереди. Этого недостаточно для оценки отдельной панели, "
               "нагрева разъёма или времени работы батареи.")
    return out


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    args=parser.parse_args()
    try:
        with os.fdopen(os.open(args.report,os.O_RDONLY|os.O_NOFOLLOW|os.O_NONBLOCK),"rb")as f:
            require(stat.S_ISREG(os.fstat(f.fileno()).st_mode),"Нужен обычный файл.")
            data=f.read(LIMIT+1)
        for row in study(data):
            print(row)
    except (ValueError, OSError, StopIteration) as exc:
        print("СТОП. " + (str(exc) if type(exc) is ValueError else "Не удалось прочитать отчёт."),file=sys.stderr)
        return 1
    return 0


if __name__=="__main__":
    raise SystemExit(main())
