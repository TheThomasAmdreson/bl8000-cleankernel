# SPDX-License-Identifier: GPL-2.0-only
"""Decode only the public BL8000 power and panel snapshot fields, offline."""
import re

# BL8000 DoC 2023-12-22 p.1 and FCC 2A7DX-BL8000, 7626568 p.6.
# This is a comparison for the operator. No control decision uses this list.
HJ_FIXED = [(5000, 3000), (9000, 3000), (12000, 2500),
            (15000, 2000), (20000, 1500)]
HJ_PPS = [(3300, 11000, 3000)]
DISABLED = ("TShut", "TSBUS", "TSBAT", "watchdog", "VBAT_OVP", "IBAT_OCP",
            "IBUS_UCP", "IBUS_OCP", "VBUS_RANGE", "VOUT_OVP", "VBAT_OVP_ALM",
            "IBAT_OCP_ALM", "VBUS_OVP_ALM")
ROLES = {"otg": 3, "source": 1, "pd": 4, "pps": 52}
OPS = set(ROLES) | {"watch", "charge", "frame", "meter"}
GROUPS = {"port", "charge", "link", "usb", "handoff", "touch",
          "refresh", "measure", "meter", "edge", "bandwidth"}
DENY = {"none", "no-pd", "detached", "source", "restore", "wire",
        "sink-tx", "profile", "probe-pmu", "probe-status", "pps-pmu",
        "pps-status", "preflight", "charge", "replug"}


def parse(line):
    if not line or len(line) > 4200:
        return {}
    d = {}
    for word in line.split():
        key, sep, value = word.partition("=")
        if not sep or not value or key in d or not re.fullmatch("[a-z0-9_]+", key):
            return {}
        d[key] = value
    return d


def num(d, key, default=None):
    s = d.get(key, "")
    return int(s) if re.fullmatch(r"-?[0-9]{1,16}", s) else default


def n(d, k):
    return num(d, k, "?")


def match(d, **values):
    return all(d.get(k) == str(v) for k, v in values.items())


def one(data, name, prefix):
    lines = data.get(name, [])
    found = [parse(s) for s in lines if s.startswith(prefix)]
    if len(found) == 1 and lines[-1:] == ["result=ok"]:
        return found[0]
    return {}


def offers(port):
    raw = port.get("pdos")
    if not raw:
        return ["Список возможностей источника не получен."]
    if not re.fullmatch(r"[0-9a-fA-F]{8}(?:,[0-9a-fA-F]{8}){0,6}", raw):
        return ["Некорректная запись объектов источника."]
    fixed, pps, other = [], [], 0
    for text in raw.split(","):
        word = int(text, 16)
        if word >> 30 == 0:
            fixed.append((((word >> 10) & 1023)*50, (word & 1023)*10))
        elif (word >> 28 == 12 and not word & 0x06010080
              and port.get("pdo_rev") == "2"):
            pps.append((((word >> 8) & 255)*100,
                        ((word >> 17) & 255)*100, (word & 127)*50))
        else:
            other += 1
    result = []
    if fixed:
        result.append("Заявленные фиксированные пары мВ/мА · " +
                      ", ".join(f"{v}/{i}" for v, i in fixed) + ".")
    if pps:
        result.append("Заявленные PPS · " +
                      ", ".join(f"{lo}–{hi} мВ до {i} мА" for lo, hi, i in pps) + ".")
    if not other and fixed == HJ_FIXED and pps == HJ_PPS:
        result.append("Номиналы совпали с HJ-C6-33-EU/US. Совпадение не определяет "
                      "модель, доступность режима или потребляемую мощность.")
    else:
        result.append("Полное совпадение с номиналами HJ-C6-33-EU/US не подтверждено.")
    reason = port.get("pps_cap")
    if reason in {"usb-comm", "dual-role", "power-limited", "range", "fixed-only",
                  "no-pps", "no-5v"}:
        result.append(f"Профиль не принят для пробы PPS ({reason}).")
    return result


def unsafe(tc, pm):
    return any(x.get("blocked") == "1" for x in (tc, pm)) or (
        pm.get("off_unknown") == "1" or pm.get("wdt_inhibit") == "1" or
        num(pm, "cleanup", 0) != 0)


def power(pm):
    out = []
    if num(pm, "entry_aicr_ma", -1) > 500:
        out.append(f"Исходный AICR {n(pm,'entry_aicr_ma')} мА выше стендового "
                   "предела. При этом отказ возможен до получения списка PD.")
    mask = pm.get("sc_dis", "")
    if (not match(pm, divider_error=0, valid=1) or
            not re.fullmatch("[0-9a-fA-F]{1,8}", mask) or int(mask, 16) > 0x1fff):
        out.append("Нет достоверного снимка защит SC8541.")
    else:
        missing = [name for k, name in enumerate(DISABLED) if int(mask, 16) >> k & 1]
        info = ("отмечены отключённые защиты " + ", ".join(missing)
                if missing else "в проверенной маске нет битов отключения")
        out.append(f"SC8541 · {info}, возраст снимка {n(pm,'age_ms')} мс, "
                   f"поколение кабеля {n(pm,'sample_gen')}.")
    if match(pm, valid=1, input_error=0, sourcing=0, active=1) and pm.get("owner") in {"pd", "charge"}:
        out.append(f"В сеансе на входе {n(pm,'vbus_uv')} мкВ, {n(pm,'ibus_ua')} мкА. "
                   f"MT6360 {n(pm,'die_c')} °C, батарея {n(pm,'temp_decic')} в 0,1 °C.")
    return out


def frame(r, measured=False):
    if not match(r, available=1, live=1, read_err=0):
        return "Текущие параметры основной панели недоступны."
    nominal = n(r, "hz")
    s = f"Основная панель · режим {nominal} Гц, VFP {n(r,'vfp')}, переходов {n(r,'changes')}."
    if r.get("blocked") == "1" or num(r, "error", 0):
        s += (f" Ошибка {n(r,'error')}, блокировка {n(r,'blocked')}, "
              f"запись отправлена {n(r,'submitted')}, переход {n(r,'switched')}.")
    mhz = num(r, "measured_mhz", 0)
    if mhz > 0 and match(r, error=0, blocked=0, applied_hz=nominal):
        s += f" Последнее измерение {mhz / 1000:.3f} Гц на {n(r,'at_ms')} мс."
    if measured and r.get("requested") == "0":
        before, stamp, after = (num(r, k) for k in ("start_ms", "at_ms", "ms"))
        if (None in (before, stamp, after) or not 0 <= before <= stamp <= after
                or r.get("stage") not in {"measured", "vram"}):
            return s + " Нет свежего результата сравнения кадра."
        if r.get("vram_match") == "1":
            s += " В момент сравнения видимые строки памяти совпали с подготовленным кадром."
        elif r.get("vram_match") == "0":
            s += " В момент сравнения данные видимых строк различались."
        else:
            s += " Сравнение памяти не состоялось."
    return s


def timeline(records):
    out, previous, marks, touch = [], None, {}, {}
    bursts, dram, rate, mm = {}, [], [], []
    labels = (("rdma_uf", "RDMA UF"), ("rdma_abnormal", "RDMA abnormal"),
              ("dsi_uf", "DSI UF"), ("dsi_relay", "DSI relay"))
    changes = []
    for d in records:
        t = num(d, "ms")
        group = d["group"]
        if group == "edge":
            event, offset = num(d, "event", 0), num(d, "offset_ms", -1)
            if 1 <= event <= 64 and 0 <= offset <= 60000:
                bursts.setdefault(event, []).append(offset)
        if group == "bandwidth" and d.get("hw") == "0":
            if num(d,"dram",0) > 0:
                dram.append(num(d,"dram"))
            if num(d,"mm",0) > 0:
                mm.append(num(d,"mm"))
        if group == "charge":
            key = tuple(n(d, k) for k in ("generation", "detected", "source"))
            if key != previous and "?" not in key:
                changes.append(f"{t} мс → {key[0]}/{key[1]}/{key[2]}")
                previous = key
        if group in ("refresh", "measure") and match(d, live=1, read_err=0):
            if num(d,"hz") in (60,90,120):
                rate.append(num(d, "hz"))
            for k, label in labels:
                if d.get(k) == "1" and label not in marks:
                    marks[label] = t
        if group == "touch":
            epoch, count = num(d, "epoch"), num(d, "frames")
            if epoch is not None and count is not None:
                if epoch in touch and count >= touch[epoch][1]:
                    touch[epoch][1] = count
                else:
                    touch[epoch] = [count, count]
    if changes:
        more = f" и ещё {len(changes)-10}" if len(changes) > 10 else ""
        out.append("Кабель (поколение/есть питание/тип BC1.2) · " + ", ".join(changes[:10]) + more + ".")
    if bursts:
        out.append(f"Быстрая запись · событий {len(bursts)}, снимков "
                   f"{sum(len(v) for v in bursts.values())}. Время наблюдения по часам "
                   "Linux, без точной привязки к физическому контакту.")
    if dram and mm:
        out.append(f"Показания DRAM {min(dram)}–{max(dram)}, частота MM "
                   f"{min(mm)/1e6:g}–{max(mm)/1e6:g} МГц.")
    if rate:
        out.append("Режимы панели в журнале · " + ", ".join(map(str, sorted(set(rate)))) + " Гц.")
    if marks:
        out.append("Впервые видны флаги · " +
                   ", ".join(f"{s} на {t} мс" for s, t in marks.items()) +
                   ". Флаг мог сохраниться от предыдущего события.")
    elif any(match(d, live=1, read_err=0, rdma_uf=0, dsi_uf=0) for d in records):
        out.append("В доступных снимках нет признаков опустошения FIFO. Между снимками возможны пропуски.")
    if touch:
        out.append(f"Кадров сенсора внутри непрерывных интервалов {sum(b-a for a,b in touch.values())}, "
                   f"эпох {len(touch)}. Координаты не сохранялись.")
    return out


def trace(lines, lab):
    bad = ["Журнал отдельной пробы неполон или смешан. Результат не подтверждён."]
    if "trial=running" in lines:
        return ["Отдельная проба ещё выполнялась при сборе отчёта."]
    if lines == ["trial=none", "result=ok"]:
        return ["Журнала отдельных проб в этой загрузке нет."]
    if len(lines) < 4 or len(lines) > 5000 or lines[-1] != "result=ok":
        return bad
    start, end = parse(lines[0]), parse(lines[-2])
    op = start.get("op")
    if (op in ROLES or op == "charge") and not lab:
        return ["СТОП. Активная роль не соответствует профилю ядра."]
    a, b = num(start, "start_ms"), num(end, "trial_end_ms")
    if (not match(start, trial_version=1) or op not in OPS or end.get("op") != op
            or a is None or b is None or not 0 <= a <= b or b-a > 180000
            or num(end, "error") is None or num(end, "stop_result") is None):
        return bad
    rows, last = [], a
    for line in lines[1:-2]:
        d = parse(line)
        t = num(d, "ms")
        if (d.get("group") not in GROUPS or t is None or not last <= t <= b
                or "trial_version" in d or "trial_end_ms" in d):
            return bad
        last = t
        rows.append(d)
    def group(name):
        return [r for r in rows if r["group"] == name]
    port, pm = group("port"), group("charge")
    if not port or not pm:
        return bad
    out = [f"Проба {op} · {a}–{b} мс от загрузки, код {n(end,'error')}, "
           f"остановка {n(end,'stop_result')}."]
    ok = match(end, error=0, stop_result=0)
    if any(unsafe(r, r) for r in port + pm) or num(end, "stop_result") != 0:
        out.append("СТОП. Блокировка или неопределённое завершение питания. "
                   "Отключение тока не подтверждено.")
        ok = False
    out.extend(timeline(rows))
    if op in ROLES:
        # First line precedes arming and may still contain a prior success.
        initial = num(port[0], "session")
        session = num(port[-1], "session")
        if (initial is None or not session or initial == session or
                any(num(d,"session") != session for d in port[1:])):
            return out + ["Новая сессия Type-C не подтверждена."]
        tc, last_pm = port[-1], pm[-1]
        seen = num(tc, "seen", -1)
        ok &= (seen == ROLES[op] and match(tc, lab=1, error=0, blocked=0,
               mode="sink", phase="idle", host=0, source=0, pd=0, pps=0)
               and match(last_pm, lab=1, session=session, owner="none", active=0,
                         error=0, cleanup=0, blocked=0, off_unknown=0, sourcing=0))
        deny = tc.get("deny")
        out.append(f"Сессия {session}, биты seen={n(tc,'seen')}, ошибка порта "
                   f"{n(tc,'error')}, питания {n(last_pm,'error')}, "
                   f"причина {deny if deny in DENY else '?'}.")
        if op in {"pd", "pps"}:
            out.extend(offers(tc))
            if num(last_pm, "session") == session:
                out.extend(power(last_pm))
            if seen >= 0 and seen & 4:
                out.append("Подтверждён фиксированный договор 5 В.")
            if (seen >= 0 and seen & 8) or num(tc, "peak_mv", 0) > 5000:
                out.append("СТОП. Данные противоречат пределу пробы 5 В.")
                ok = False
            if op == "pps":
                probe_v, probe_i = num(tc, "probe_mv", 0), num(tc, "probe_ma", -1)
                ok &= (4850 <= probe_v <= 5150 and 0 <= probe_i <= 500 and
                       match(last_pm, probe5=1, fixed_again=1, session=session))
                if seen >= 0 and seen & 16:
                    out.append(f"Ответ блока на PPS при 5 В · {n(tc,'probe_mv')} мВ, "
                               f"{n(tc,'probe_ma')} мА. Достижение 33 Вт не проверялось.")
                if ok:
                    out.append("Возврат на фиксированные 5 В подтверждён.")
                else:
                    out.append("Полный цикл PPS на 5 В не подтверждён.")
        if op == "otg":
            usb = group("usb")
            if usb:
                out.append("Максимумы в наблюдениях OTG · внешних устройств "
                           f"{max(num(d,'devices',-1) for d in usb)}, клавиатур "
                           f"{max(num(d,'keyboards',-1) for d in usb)}, изменений LED "
                           f"{max(num(d,'led_changes',-1) for d in usb)}.")
            else:
                out.append("Нет наблюдений USB-устройств в роли хоста.")
        if op in {"source", "otg"} and ok:
            out.append("Ступени источника подтверждены. Передача тока во внешнюю батарею не измерялась.")
    if op == "charge":
        during = [d for d in pm if match(d, owner="charge", active=1, source=4)]
        if during:
            out.extend(power(during[-1]))
        else:
            ok = False
    if op == "frame":
        screens = group("measure")
        if len(screens) == 1:
            out.append(frame(screens[0], True))
            r = screens[0]
            ok &= (match(r, stage="measured", live=1, read_err=0, available=1,
                         vram_match=1, requested=0, error=0, blocked=0)
                   and a <= num(r,"start_ms",-1) <= num(r,"at_ms",-1) <= num(r,"ms",-1))
        else:
            ok = False
    if op == "meter":
        samples = group("meter")
        m = samples[0] if len(samples) == 1 else {}
        v, i, temp = num(m, "vbus_uv", 0), num(m, "ibus_ua", -1), num(m, "die_c")
        if (ok and match(m, stage="ok", error=0, blocked=0, online=1)
                and 0 < v <= 25000000 and 0 <= i <= 6000000 and temp is not None):
            out.append(f"Вход при смене кабеля · {v/1e6:.3f} В, {i/1000:.1f} мА, "
                       f"около {v*i/1e12:.3f} Вт, кристалл {temp} °C.")
        else:
            out.append("Измерение на сменённом кабеле недействительно.")
            ok = False
    if not ok:
        out.append("Успешное завершение этой пробы не подтверждено.")
    return out


def describe(data, lab):
    port = one(data, "port", "mode=")
    pm = one(data, "charge", "lab=")
    fg = one(data, "gauge", "sample=")
    refresh = one(data, "refresh", "available=")
    out = []
    if unsafe(port, pm):
        out.append("СТОП. Проверить отключение питания. Новые опыты исключены.")
    if port and pm:
        if not match(port, lab=int(lab)) or not match(pm, lab=int(lab)):
            out.append("СТОП. Согласованность профиля питания и ядра не подтверждена.")
        out.append(f"Снимок порта · VBUS {n(port,'vbus')}, CC1/CC2 {n(port,'cc1')}/"
                   f"{n(port,'cc2')}, сессия {n(port,'session')}, номер кабеля "
                   f"{n(pm,'generation')}, источник BC1.2 {n(pm,'source')}.")
        if port.get("pdos"):
            out.extend(offers(port))
        out.extend(power(pm))
    else:
        out.append("Отсутствует полный снимок порта и пути питания.")
    if not fg or not match(fg, sample="ok", error=0):
        out.append("Показаний счётчика заряда нет.")
    else:
        out.append(f"Счётчик MT6359P · {n(fg,'car_deci_mah')} в 0,1 мА·ч, "
                   f"возраст {n(fg,'age_ms')} мс. Сохранённые проценты не подтверждают текущий SOC.")
    out.append(frame(refresh))
    out.extend(trace(data.get("trial", []), lab))
    return out
