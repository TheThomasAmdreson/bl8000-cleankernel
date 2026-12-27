#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Разобрать один отчёт BL8000 на компьютере. Потребуются Python 3 и cc."""
import argparse
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import sys
import tempfile
import zlib

HERE = Path(__file__).resolve().parent
TEMP = (50, 25, 10, 0, -10)
CRC = (0x94CCC417, 0x711E3DD3, 0xAE73389A, 0xD51D6C1D, 0xCA2E1CD8)


def profiles(path):
    data = path.read_text(encoding="utf-8")
    def cells(key, size):
        rows = re.findall(r"^\s*" + re.escape(key) + r"\s*=\s*<([^>]+)>;", data, re.M)
        if len(rows) != 1:
            raise ValueError("Некорректное свойство " + key)
        x = [int(v, 0) for v in rows[0].split()]
        if len(x) != size or not all(0 <= v <= 0xffffffff for v in x):
            raise ValueError("Неверный размер или значение " + key)
        return x
    for key, x in (("ACTIVE_TABLE",5), ("COM_FG_METER_RESISTANCE",75),
                   ("COM_R_FG_VALUE",0), ("EMBEDDED_SEL",1),
                   ("g_PMIC_MIN_VOL_row",4), ("g_PON_SYS_IBOOT_row",4),
                   ("g_PMIC_MIN_VOL_col",10), ("g_PON_SYS_IBOOT_col",10)):
        if cells(key, 1) != [x]:
            raise ValueError("Профиль платы изменился в поле " + key)
    v = cells("g_PMIC_MIN_VOL", 40)[:20:4]
    b = cells("g_PON_SYS_IBOOT", 40)[:20:4]
    if v != [34000, 34000, 34000, 32200, 31000] or b != [5000]*5:
        raise ValueError("Порог PMIC или ток включения не совпал.")
    tables = []
    for j, t in enumerate(TEMP):
        name = "battery0_profile_t" + str(j)
        x = cells(name, 300)
        if (cells("TEMPERATURE_T"+str(j), 1) != [t & 0xffffffff] or
                cells(name+"_num", 1) != [100] or cells(name+"_col", 1) != [3] or
                zlib.crc32(struct.pack(">300I", *x)) != CRC[j]):
            raise ValueError("Неизвестный профиль " + name)
        tables.append((t, v[j], b[j], list(zip(x[::3], x[1::3], x[2::3]))))
    return tables


def header(tables):
    # Only decimal representations of the verified numeric cells. Never
    # include a report, DTS strings, shell arguments or filenames as C.
    data = ["static const struct gm30_curve curves[] = {"]
    for t, v, b, rows in tables:
        data += [f"{{{t},{v},{b},{{"]
        data += ["{%d,%d,%d}," % r for r in rows]
        data += ["}},"]
    return "\n".join(data + ["};", ""])


def build(folder, tables, source="evaluate.c"):
    (folder/"factory-curves.h").write_text(header(tables))
    exe = folder / "gm30"
    compiler = shlex.split(os.environ.get("HOSTCC", "cc"))
    subprocess.run(compiler + ["-O2", "-std=c11", "-Wall", "-Wextra", "-Werror",
                               "-I", str(folder), "-I", str(HERE),
                               str(HERE/"gm30_initial.c"), str(HERE/source),
                               "-o", str(exe)], check=True)
    return exe


def observation(path):
    with path.open("rb") as f:
        raw = f.read(4*1024*1024+1)
    if len(raw) > 4*1024*1024:
        raise ValueError("Слишком большой отчёт.")
    lines = raw.decode("utf-8","replace").splitlines()
    tag = "--- phone gauge ---"
    if (len(lines) < 8 or lines.count(tag) != 1 or lines[0] != "BL8000 snapshot v1"
            or not re.fullmatch(r"kernel=4\.19\.191-bl8000-0\.(?:[67]|(?:8|9|10|11)\.[1-9]|12|13(?:\.1)?)(?:-iram|-lab)?", lines[1])
            or sum(s.startswith("kernel=") for s in lines) != 1
            or not re.fullmatch("end missing_sections=[0-9]+", lines[-1])
            or sum(s.startswith("end ") for s in lines) != 1):
        raise ValueError("Нужен один полный файл phone-collect с разделом gauge.")
    i = lines.index(tag)
    if i+2 >= len(lines) or lines[i+2] != "result=ok":
        raise ValueError("Секция gauge неполная.")
    d = {}
    for token in lines[i+1].split():
        k, sep, s = token.partition("=")
        if not sep or k in d or not re.fullmatch("[a-z0-9_]+", k) or len(s)>64:
            raise ValueError("Неоднозначные поля gauge.")
        d[k] = s
    def field(k, lo, hi, digits=0):
        val = d.get(k, "")
        fmt = "[0-9a-f]{%d}" % digits if digits else "-?[0-9]{1,10}"
        if not re.fullmatch(fmt, val) or not lo <= int(val, 16 if digits else 10) <= hi:
            raise ValueError("Неполное или недопустимое поле " + k)
        return int(val, 16 if digits else 10)
    mask = field("lk_fields", 0, 15)
    print(f"LK · маска {mask} (1 напряжение, 2 ток, 4 сопротивление, 8 время выключения).")
    if d.get("sample") != "ok" or d.get("error") != "0":
        raise ValueError("Нет успешного снимка счётчика. В отчёте доступны лишь параметры загрузки.")
    age = field("age_ms", 0, 9999999999)
    temp = field("decic", -1000, 1500)
    print(f"Снимок спустя {field('at_ms',0,9999999999)} мс после запуска, возраст при сборе "
          f"{age} мс, температура {temp/10:.1f} °C.")
    if mask & 7 != 7:
        raise ValueError("Нет полной пары PTIM и сопротивления. Расчёт остановлен.")
    args = [int(temp/10), field("lk_v10", 1, 63000), field("lk_i10", -200000, 200000),
            field("lk_r_mohm", 1, 10000), field("swcid", 0x5900, 0x59ff, 4),
            field("spare_hi",0,255,2), field("ui_hi",0,255,2),
            field("con0",0,65535,4), field("fg_init",0,1), field("pair",0,1),
            field("delta_deci_mah",-37000,37000)]
    if field("nag_err",-4095,0)==0:
        if not re.fullmatch(r"[0-9a-f]{4}(?:,[0-9a-f]{4}){9}",d.get("nag_pair","")):
            raise ValueError("Повреждён снимок NAFG.")
        args.extend(int(x,16) for x in d["nag_pair"].split(","))
    return args


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("report", type=Path)
    default = HERE/"factory.dts"
    if not default.is_file():
        default = HERE.parents[2]/"Documentation/bl8000/factory.dts"
    p.add_argument("--dts", type=Path, default=default)
    args = p.parse_args()
    try:
        row = observation(args.report)
        print("Модель по температуре снимка и стартовым данным LK. "
              "Температура при включении, точность PTIM и старение не подтверждены.",flush=True)
        with tempfile.TemporaryDirectory(prefix="bl8000-gm30-") as tmp:
            exe = build(Path(tmp), profiles(args.dts))
            return subprocess.run([str(exe), *map(str,row)]).returncode
    except (OSError, ValueError, subprocess.CalledProcessError) as err:
        print("GM30 ·", err, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
