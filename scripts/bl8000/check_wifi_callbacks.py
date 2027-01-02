#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check Gen4m table references against Kbuild sources, optionally against .o files.

Source inspection covers the explicit callback tables of the BL8000 profile.
It does not evaluate preprocessor conditions or replace the vmlinux link.
"""
import argparse
import collections
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
GEN = Path("drivers/net/wireless/mediatek/gen4m")
NAME = r"[A-Za-z_]\w*"
OBJECT = re.compile(r"^bl8000-gen4m-y\s*\+=\s*([\w./-]+)\.o\s*$", re.M)
FUNCTION = re.compile(r"^((?:\w+[\s*]+){1,10})(" + NAME + r")\s*\([^;{}]*?\)\s*\{", re.M)
# Table layouts are simple positional rows, a function pointer vector, or
# named fields. Ignore numeric columns and length expressions, not callbacks.
ROW = re.compile(r"\bstruct\s+(APPEND_VAR_IE_ENTRY|APPEND_VAR_ATTRI_ENTRY|"
                 r"HANDLE_IE_ENTRY|VERIFY_IE_ENTRY|MSG_HNDL_ENTRY|RX_EVENT_HANDLER|"
                 r"DBDC_FSM_T)\s+(\w+)\s*\[[^]]*\]\s*=\s*\{(.*?)\}\s*;", re.S)
OPS = re.compile(r"\bstruct\s+(cfg80211_ops|net_device_ops)\s+(\w+)\s*=\s*\{(.*?)\}\s*;", re.S)
VECTOR = re.compile(r"\bPROCESS_RX_MGT_FUNCTION\s+(\w+)\s*\[[^]]*\]\s*=\s*\{(.*?)\}\s*;", re.S)
EXTERNAL = {"eth_validate_addr": "net/ethernet/eth.c"}
REQUIRED = {
    "txAssocRespIETable": {"rsnGenerateRSNXIE"},
    "txBcnIETable": {"rsnGenerateOWEIE", "rsnGenerateRSNXIE"},
    "txProbRspIETable": {"rsnGenerateOWEIE", "rsnGenerateRSNXIE"},
    "txProbeRspIETable": {"rsnGenerateOWEIE", "rsnGenerateRSNXIE"},
}


def source(path):
    text = path.read_text(encoding="utf-8")
    return re.sub(r"""/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'""",
                  " ", text, flags=re.S)


def callbacks(text):
    def names(name, parts):
        result = []
        for field in parts:
            ident = field.strip().lstrip("&")
            if not ident or ident in ("NULL", "0"):
                continue
            if not re.fullmatch(NAME, ident):
                raise ValueError(f"unrecognized callback in {name}: {ident[:60]}")
            result.append(ident)
        return result

    for row_type, name, body in ROW.findall(text):
        rows = re.findall(r"\{([^{}]+)\}", body)
        if not rows:
            raise ValueError(f"no rows in {name}")
        if row_type == "DBDC_FSM_T":
            count = 3
        elif row_type.startswith("APPEND_"):
            count = 2
        else:
            count = 1
        result = []
        for row in rows:
            parts = row.rstrip().removesuffix(",").rsplit(",", count)
            result.extend(names(name, parts[-count:]))
        yield name, result
    for name, body in VECTOR.findall(text):
        yield name, names(name, body.split(","))
    for _, name, body in OPS.findall(text):
        yield name, names(name, [s.split("=", 1)[1] for s in body.split(",") if s.strip()])


def inspect(root, out, nm):
    gen = root / GEN
    files = [p + ".c" for p in OBJECT.findall((gen / "Makefile").read_text())]
    if not files or len(files) != len(set(files)) or set(files) != {
        str(f.relative_to(gen)) for f in gen.rglob("*.c")
    }:
        raise ValueError("Gen4m C file list does not match its Kbuild object list")
    exported, local, used, tables = set(), collections.defaultdict(set), [], {}
    for filename in files:
        text = source(gen / filename)
        for qualifiers, func in FUNCTION.findall(text):
            if "static" in qualifiers.split():
                local[filename].add(func)
            else:
                exported.add(func)
        for name, targets in callbacks(text):
            if name in tables:
                raise ValueError("duplicate callback table " + name)
            tables[name] = set(targets)
            used.extend((filename, name, target) for target in targets)
    for name, required in REQUIRED.items():
        if not required <= tables.get(name, set()):
            raise ValueError(f"required RSNX/OWE entries missing in {name}")
    for func, filename in EXTERNAL.items():
        if not any(n == func for _, n in FUNCTION.findall(source(root / filename))):
            raise ValueError(f"cannot find Linux callback {func}")
    missing = collections.defaultdict(list)
    nonlocal_refs = set()
    for filename, name, func in used:
        if func in local[filename] or func in EXTERNAL:
            continue
        nonlocal_refs.add(func)
        if func not in exported:
            missing[func].append(name)
    for name, tables_using in sorted(missing.items()):
        print(f"missing definition: {name} ({', '.join(tables_using)})", file=sys.stderr)
    if missing:
        return 1
    print(f"Gen4m source: {len(files)} files, {len(tables)} tables, "
          f"{len(used)} callbacks, {len(set(x[2] for x in used))} distinct targets")
    if out:
        objects = [out / GEN / Path(f).with_suffix(".o") for f in files]
        for obj in objects:
            if not obj.is_file():
                raise ValueError(f"missing compiled object {obj}")
        listing = subprocess.check_output([nm, "--defined-only", "--extern-only",
                                           *map(str, objects)], text=True)
        defined = set(re.findall(r"(?m)^[\da-fA-F-]+\s+[TW]\s+(\w+)\s*$", listing))
        if nonlocal_refs - defined:
            raise ValueError("missing compiled definitions: " + ", ".join(sorted(nonlocal_refs - defined)))
        print(f"Gen4m objects: {len(nonlocal_refs)} cross-file targets resolved")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT, help="kernel source directory")
    parser.add_argument("--objects", type=Path, help="Kbuild O= directory with compiled objects")
    parser.add_argument("--nm", default="llvm-nm", help="llvm-nm matching the ThinLTO compiler")
    args = parser.parse_args()
    try:
        return inspect(args.root, args.objects, args.nm)
    except (OSError, ValueError, IndexError, subprocess.CalledProcessError) as exc:
        print(f"Gen4m callbacks: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
