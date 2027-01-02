#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Reconcile BL8000 GL receipt counters offline. Never run report contents."""
import argparse
from pathlib import Path
import re
import sys

FIELDS = ("hz home active shows switches restores delivered vblanks receipt created freed "
          "exports attaches detaches maps unmaps fences cpu_reads armed jobs raster sealed accepted")


def require(ok, why):
    if not ok:
        raise ValueError(why)


def one(lines, start):
    matches = [line for line in lines if line.startswith(start)]
    require(len(matches) == 1, "Нужна одна запись " + start.strip())
    return matches[0]


def numbers(line, prefix, keys):
    require(line.startswith(prefix), "Неожиданный формат")
    pairs = line[len(prefix):].split(" ")
    values = {}
    for pair in pairs:
        item = re.fullmatch(r"([a-z_]+)=(0|[1-9][0-9]{0,14})", pair)
        require(item and item[1] not in values, "Повтор или ошибка числового поля")
        values[item[1]] = int(item[2])
    require(set(values) == set(keys.split()), "Состав числовых полей отличается")
    return values


def snapshot(lines, label):
    v = numbers(one(lines, label+" "), label+" ", FIELDS)
    require(v["home"] == v["active"] and v["home"] in (0, 2) and v["hz"] in (60, 90, 120),
            "Профиль или адрес консоли не совпал")
    require(v["created"] == v["freed"] and v["maps"] == v["unmaps"] and
            v["exports"] == v["attaches"] == v["detaches"] and v["fences"] >= 1 and
            v["cpu_reads"] >= 2 and v["restores"] >= 2 and v["delivered"] >= 5,
            "Нет исходной пробы PRIME или остались занятые буферы")
    require(v["jobs"] >= v["raster"] == v["sealed"] >= v["accepted"],
            "Не согласованы счётчики GBM")
    return v


V1 = re.compile(r"format=BL8000-GL-1 version=0\.16 mode=(probe|weston)")
V2 = re.compile(r"format=BL8000-GL-2 version=0\.16 kit=0\.16\.1 mode=(inspect|probe|weston)")
INIT = re.compile(
    r"jm_init=(?P<result>ok|failed) access=(?P<access>monitor|render) step=(?P<step>[a-z0-9-]{1,24}) "
    r"rc=(?P<rc>0|-[1-9][0-9]{0,4}) os=(?P<os>[0-9]{1,5}) "
    r"wait_ms=(?P<ms>[0-9]{1,10}) polls=(?P<polls>[0-9]{1,4}) "
    r"opened=(?P<opened>[01]) configured=(?P<configured>[01]) abi=(?P<abi>[0-9]{1,5}\.[0-9]{1,5}) "
    r"bytes=(?P<size>[0-9]{1,10}) tag=(?P<tag>[0-9]{1,10}) width=(?P<width>[0-9]{1,2})")
CAPS = re.compile(
    r"jm_caps=1 product=(?P<pid>[0-9a-f]{8}) model=(?P<model>[0-9a-f]{4}) "
    r"revision=(?P<rev>[0-9a-f]{4}) shape=(?P<shape>[01]) l2=(?P<l2>[0-9]{1,3}) "
    r"slots=(?P<slots>[0-9a-f]{8}) js0_fs=(?P<fs>[01]) js1_cs=(?P<cs>[01]) js1_t=(?P<t>[01])")
STEPS = ("node", "wait-node", "open", "version", "flags", "ddk", "properties",
         "tracking", "stream", "epoch")
TIPS = {
    "scope": "Проверьте, что установлен единый комплект GL 0.16.1.",
    "privilege": "Нужна штатная локальная консоль root.",
    "page": "Не совпал размер страницы.",
    "class": "Класс Mali в sysfs недоступен. Ожидание mdev не начиналось.",
    "class-type": "Объект sysfs не является каталогом.",
    "class-changed": "Класс устройства изменился во время открытия.",
    "class-recheck": "Класс устройства пропал или повторное чтение не удалось.",
    "node-timeout": "Класс был зарегистрирован, но узел не появился в отведённое время.",
    "node-stat": "Чтение свойств узла вернуло системную ошибку.",
    "node-recheck": "Не удалось повторно проверить путь после открытия.",
    "open": "Путь и привязка прошли проверку. Ошибку вернул системный вызов open.",
    "fd-stat": "Не удалось получить свойства открытого файла.",
    "fd-changed": "Дескриптор указывает на другой экземпляр устройства.",
    "node-changed": "Узел заменён между проверкой и открытием.",
    "version-query": "Не выполнен VERSION_CHECK.",
    "abi": "Драйвер не подтвердил ABI 11.38.",
    "flags": "Kbase не подтвердил создание контекста SET_FLAGS.",
    "ddk": "Не совпала ожидаемая версия DDK.",
    "ddk-query": "Не получена версия DDK.",
    "product": "Код модели не совпал с полем GPU_ID.",
    "model": "Семейство или архитектура отличаются от проверенной таблицы G68.",
    "revision": "Ревизия отличается от проверенных r1p0 и r1p1.",
    "shader-mask": "Не подтверждено ожидаемое расположение шейдерных ядер.",
    "l2": "Не подтверждены два среза L2.",
    "slots": "Набор слотов заданий отличается от ожидаемого.",
    "js0-fragment": "Слот JS0 не подтвердил фрагментные задания.",
    "js1-compute": "Слот JS1 не подтвердил вычислительные задания.",
    "js1-tiler": "Слот JS1 не подтвердил обработку тайлов.",
    "tracking": "Ошибка отображения страницы отслеживания Kbase.",
    "stream": "Kbase не создал поток синхронизации.",
    "stream-cloexec": "Не установлено закрытие дескриптора потока при запуске программы.",
    "epoch": "Не удалось получить исходный счётчик disjoint.",
}


def explain_init(m):
    step = m["step"]
    hint = TIPS.get(step)
    if step.startswith("props-"):
        hint = f"Проверьте разбор свойств. Тег {m['tag']}, ширина {m['width']}, объём {m['size']} байт."
    elif not hint and step.startswith(("node-", "fd-")):
        hint = "Отказ проверки устройства, прав или связи с sysfs. Не исправляйте права вручную."
    elif not hint and step.startswith("wait-"):
        hint = "Ожидание узла прервано или нарушена монотонность часов."
    elif step in ("mem","mmu","bin-size","threads","group","tls"):
        hint = "Свойство GPU вне проверенного диапазона."
    cause = "проверка клиента" if m["os"]=="0" else f"системная ошибка errno={m['os']}"
    abi = "не получен" if m["abi"]=="0.0" else m["abi"]
    return (f"JM {step} (rc={m['rc']}, {cause}). "
            f"Ожидание узла {m['ms']} мс, пауз {m['polls']}, open={m['opened']}, "
            f"SET_FLAGS={m['configured']}, ABI {abi}. {hint or ''}").strip()


def stopped(lines, end, modern):
    hit = re.search(r" stage=([a-z-]{1,22}) ", end)
    stage = hit[1] if hit else "неизвестен"
    reason = [f"Остановка на этапе {stage}."]
    init = [m for line in lines if (m := INIT.fullmatch(line))]
    failures = [m for m in init if m["result"] == "failed"]
    caps = [m for line in lines if (m := CAPS.fullmatch(line))]
    last = [x for x in lines if x.startswith("jm_checkpoint=") and x[14:] in STEPS]
    if failures:
        reason.append(explain_init(failures[0]))
    elif modern and init:
        reason.append("Инициализация JM завершилась. Проверяйте следующий этап.")
    elif modern and last:
        reason.append("Последняя отметка перед остановкой — "+last[-1]+".")
    if len(init) > 1:
        reason.append("Найдено несколько попыток JM, учтён первый отказ.")
    if len(caps) == 1:
        c = caps[0]
        reason.append(f"Модель 0x{c['model']}, ревизия 0x{c['rev']}, слоты 0x{c['slots']}, "
                      f"JS0 FS={c['fs']}, JS1 CS={c['cs']}, T={c['t']}.")
    job = next((j for line in lines if (j := re.fullmatch(
        r"jm_job=failed step=([a-z-]{1,24}) kind=(fragment|tiler|compute) scanout=([01]) "
        r"rc=(-[0-9]{1,5}) atom=([012]) event=([0-9a-f]{8})",line))),None)
    if job:
        reason.append(f"Задание {job[2]}, этап {job[1]}, rc={job[4]}, буфер экрана={job[3]}.")
        if job[5] != "0":
            reason.append(f"Атом {job[5]}, событие 0x{job[6]}.")
    driver = next((m for line in lines if (m := re.fullmatch(
        r"bl8000_gl=failed step=([a-z0-9-]{1,25}) rc=(-?[0-9]{1,6})(?: submitted=[0-9]+)?",line))),None)
    if driver and not failures:
        reason.append(f"Драйвер {driver[1]} ({driver[2]}).")
        if not modern and driver.groups() == ("context","-19"):
            reason.append("В 0.16 эта запись не различает отсутствие узла и отказ по свойствам GPU.")
    for line in lines:
        if re.fullmatch(r"(?:guard=[a-z]+|worker=[0-9]{1,3}|jm_inspect=failed stage=[a-z]+|"
                        r"egl_probe=failed stage=[a-z]+ pixels=[0-9]+ shown=[0-9]+ flips=[0-9]+ sequence=[0-9]+ cleanup=[01])", line):
            reason.append(line+".")
    egl_stages = [m[1] for line in lines if (m := re.fullmatch(r"egl_stage=([a-z0-9-]{1,32})", line))]
    if egl_stages:
        reason.append("Последняя GL отметка: " + egl_stages[-1] + ".")
    if " gpu_release=confirmed " in end:
        if modern and not any(re.fullmatch(r"gpu=off state=off clients=0 khz=0 error=0 cleanup_error=0 rail_return=(none|restored)",s) for s in lines):
            reason.append("Нет отдельного подтверждения отключения GPU. Не повторяйте запуск.")
        else:
            reason.append("Отключение GPU подтверждено.")
    elif " gpu_release=not-started " in end:
        reason.append("Сценарий не запускал GPU.")
    else:
        reason.append("Отключение GPU не подтверждено. Сохраните состояние и не повторяйте запуск.")
    return " ".join(reason)


def irq(lines):
    keys = "events late early stale timeouts stream_errors"
    a, b = (numbers(one(lines,"irq="+phase+" "), "irq="+phase+" ",keys)
            for phase in ("before","after"))
    require(all(b[k]>=n for k,n in a.items()), "Сброс счётчика DSI")
    require(b["timeouts"] == b["stream_errors"] == 0,"Тайм-аут или ошибка DSI")
    return {k:b[k]-a[k]for k in a}


def validate_init(lines, mode):
    access = "monitor" if mode == "inspect" else "render"
    m = INIT.fullmatch(one(lines, "jm_init="))
    c = CAPS.fullmatch(one(lines, "jm_caps="))
    require(m and m["access"]==access and m["result"]=="ok" and m["step"]=="ready" and
            m["rc"]==m["os"]==m["tag"]==m["width"]=="0" and
            m["opened"]==m["configured"]=="1" and m["abi"]=="11.38" and
            0<int(m["size"])<=2048 and int(m["ms"])<2000 and int(m["polls"])<200,
            "Не подтверждена единственная успешная инициализация JM")
    require(c and c["pid"]=="0000"+c["model"] and int(c["model"],16)==0x9204 and
            int(c["rev"],16)&0xfff0 in (0x1000,0x1010) and c["l2"]=="2" and
            c["slots"]=="00000007" and c["shape"]==c["fs"]==c["cs"]==c["t"]=="1",
            "Ревизия, топология или возможности слотов JM не подтверждены")
    expected = [s for s in STEPS if s!="wait-node" or int(m["polls"])]
    if mode == "inspect":
        expected = expected[:-3]
    require([x.split("=",1)[1] for x in lines if x.startswith("jm_checkpoint=")]==expected,
            "Нарушена последовательность этапов JM")
    gpu = [x for x in lines if x.startswith("gpu=")]
    states = ("before","start","worker","stop","off")
    require(len(gpu)==len(states),"Неполный журнал питания")
    rails = {}
    for tag,line in zip(states,gpu):
        on = tag in ("start","worker")
        match = re.fullmatch(r"gpu=([a-z]+) state=(off|armed) clients=0 khz=(0|385000) "
                             r"error=0 cleanup_error=0 rail_return=(none|restored|pending|unchanged)",line)
        require(match and match[1]==tag and match[2]==("armed" if on else "off")
                and match[3]==("385000" if on else "0"),"Питание или клиенты GPU не подтверждены")
        rails[tag] = match[4]
        require(on or match[4] in ("none","restored"),"Нет подтверждения возврата питания")
    if rails["start"] == "pending":
        require(rails["stop"] == rails["off"] == "restored","Нет возврата исходного напряжения")
    require(not any("failed" in x.replace("failed=0","") for x in lines),"Найден отказ в сеансе")
    if mode!="inspect":
        require(not any(x.startswith(("jm_inspect=","monitor=")) for x in lines),"Смешаны режимы")
    return m, c, irq(lines)


def check(blob):
    require(1 <= len(blob) <= 16384 and blob.endswith(b"\n"), "Пустой или обрезанный отчёт")
    lines = blob.decode("ascii").splitlines()
    require(1 <= len(lines) <= 128 and all(s and len(s) <= 1024 for s in lines), "Неверная длина")
    header = one(lines, "format=")
    modern = bool(V2.fullmatch(header))
    require((modern or V1.fullmatch(header)) and lines[0] == header, "Требуется отчёт GL 0.16 или 0.16.1")
    mode = header.split("=")[-1]
    end = one(lines, "result=")
    if end != "result=0 stage=complete gpu_release=confirmed signal=0" or lines[-1] != end:
        raise ValueError(stopped(lines,end,modern))
    if modern:
        validate_init(lines,mode)
    else:
        require(not any(x.startswith(("jm_","irq=","gpu=","monitor=")) for x in lines),
                "Смешаны форматы отчётов")
    require(re.fullmatch(r"prime_runs=[1-9][0-9]*", one(lines, "prime_runs=")) and
            one(lines, "gpu_start=") == "gpu_start=confirmed khz=385000" and
            one(lines, "worker=") == "worker=0", "Нет подтверждения запуска")
    supplies = [re.fullmatch(r"supply brightness=([1-9][0-9]{0,2}) source=([12]) generation=([1-9][0-9]*) "
                             r"gpu_mc=-?[0-9]+ hottest_mc=-?[0-9]+", s)
                for s in lines if s.startswith("supply ")]
    require(len(supplies)==2 and all(supplies) and supplies[0].groups()==supplies[1].groups()
            and int(supplies[0][1]) <= 255, "Изменилось питание или яркость")
    a = snapshot(lines, "before")
    b = snapshot(lines, "after")
    if mode == "inspect":
        require(one(lines,"jm_inspect=") == "jm_inspect=ok stage=monitor" and
                one(lines,"monitor=") == "monitor=verified jobs=0 frames=0" and
                not any(x.startswith(("bl8000_gl=","egl_","gl_","weston_","delta ")) for x in lines),
                "Требуется отдельный проход без отправки заданий")
        require(a == b and not any(irq(lines).values()), "Состояние дисплея изменилось при опросе")
        return mode, a, b, {"frames":0,"flips":0,"jobs":0}
    diff = {k:b[k]-n for k,n in a.items()}
    require(all(n >= 0 for n in diff.values()) and not any(diff[k] for k in ("cpu_reads","hz","home")),
            "Смена профиля, сброс счётчика или неожиданное чтение CPU")
    require(all(diff[k]==2 for k in ("armed","created","exports","attaches")) and
            diff["jobs"] == diff["maps"] and diff["jobs"] >= diff["raster"] and
            diff["raster"] == diff["sealed"] == diff["fences"] and diff["restores"] == 1,
            "Нарушена последовательность DMA-BUF, JM или освобождения")
    delta = numbers(one(lines,"delta "), "delta ", "frames confirmations flips jobs published vblanks")
    require(list(delta[k] for k in "frames confirmations flips jobs published vblanks".split()) ==
            list(diff[k] for k in "accepted shows delivered jobs sealed vblanks".split()),
            "Итоговые числа отличаются от двух снимков")
    frames, shows, flips = delta["frames"], delta["confirmations"], delta["flips"]
    require(delta["published"] >= frames >= 2 and frames+1 <= diff["switches"] <= shows+1 and
            1 <= flips <= shows and min(diff["vblanks"], diff["receipt"]) >= 2*(shows+1),
            "Недостаточно аппаратных подтверждений")
    require(not any("failed" in s.replace("failed=0", "") for s in lines), "В сеансе обнаружена ошибка")
    require(one(lines,"bl8000_gl=ready") == "bl8000_gl=ready model=G68 abi=11.38 cores=4 backend=jm",
            "Не совпал клиент JM")
    closed = numbers(one(lines,"bl8000_gl=closed "), "bl8000_gl=closed ", "jobs fragment published bytes failed")
    require(closed["jobs"] >= diff["jobs"] and closed["jobs"] >= closed["fragment"] >=
            closed["published"] == diff["sealed"] and closed["bytes"] == closed["failed"] == 0,
            "Расхождение отчётов библиотеки и ядра")
    if mode == "probe":
        require((frames, shows, flips, diff["sealed"], diff["switches"]) == (5, 5, 4, 5, 6) and
                re.fullmatch(r"egl_identity=ok egl=1\.[0-9]+ renderer=Mali-G68 backend=Panfrost api=GLES",
                             one(lines,"egl_identity=")) and
                re.fullmatch(r"egl_probe=ok stage=console pixels=1024 shown=5 flips=4 sequence=[1-9][0-9]* cleanup=0",
                             one(lines,"egl_probe=")), "Не подтверждены вычисления GLES или смена кадров")
    else:
        for line in ("gl_client=complete commits=8 callbacks=8", "gl_desktop=started", "gl_desktop=done",
                     "gl_session=closed result=0 forced=0", "weston_renderer=Mali-G68", "weston_gl=1"):
            require(lines.count(line) == 1, "Нет единственного подтверждения " + line)
        require(frames >= 8 and flips >= 7, "Мало готовых кадров Weston")
    return mode, a, b, delta


def main():
    p = argparse.ArgumentParser(description="Проверить отчёт GL или серию inspect, probe, weston.")
    p.add_argument("reports", type=Path, nargs="+")
    args = p.parse_args()
    if len(args.reports)>3:
        p.error("Нужны от одного до трёх файлов.")
    previous = None
    for file in args.reports:
        try:
            require(file.is_file() and not file.is_symlink(), "Нужен обычный файл")
            with file.open("rb") as stream:
                blob = stream.read(16385)
            mode, before, after, delta = check(blob)
            modern = blob.startswith(b"format=BL8000-GL-2 ")
            fingerprint = one(blob.decode("ascii").splitlines(),"jm_caps=") if modern else None
            if previous:
                require((previous[0],mode) in (("inspect","probe"),("probe","weston")) and
                        previous[1] == before and previous[2] == modern and previous[3] == fingerprint,
                        "Не совпали порядок, версия комплекта, свойства GPU или счётчики между пробами")
            previous = (mode, after, modern, fingerprint)
        except (OSError, ValueError) as exc:
            print(f"СТОП. {exc}", file=sys.stderr)
            return 1
        if modern:
            jm,c,events = validate_init(blob.decode("ascii").splitlines(),mode)
            print(f"{mode} · JM {jm['abi']} · модель 0x{c['model']} · ревизия 0x{c['rev']} · "
                  f"ожидание узла {jm['ms']} мс, пауз {jm['polls']}")
            print(f"DSI за сеанс · событий {events['events']}, поздних {events['late']}, "
                  f"ранних {events['early']}, устаревших {events['stale']}")
        if mode=="inspect":
            print("Опрос с запретом отправки заданий прошёл. Рендеринг не проверялся.")
        else:
            print(f"{mode} · {after['hz']} Гц · показано новых кадров {delta['frames']} · "
                  f"событий смены {delta['flips']} · заданий с буфером экрана {delta['jobs']}")
    if previous[0] != "inspect":
        print("Счётчики согласованы. Визуальную оценку экрана добавьте отдельно.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
