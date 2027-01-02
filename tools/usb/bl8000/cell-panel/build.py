#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build only the optional local client. No download, flash, launch or kernel build."""
import argparse
import gzip
import hashlib
import io
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent
SOURCES = ("panel.c", "model.c", "view.c", "entry.c", "keys.c", "actions.c", "backend.c")
HEADERS = ("panel.h", "cairo-min.h", "wayland-min.h")
SCRIPTS = ("start.sh", "session.sh")
LIBS = {
    "libcairo.so.2": "2dde4092c582fdcaa1e15efbada1c248ff0a2822cdb38561822b96f398821800",
    "libwayland-client.so.0": "761afb058ca1c55ac39fb36ce5062dbd28331d5226c46ca2b470d76b038efdea",
}
TAR = "bl8000-cell-aarch64.tar.gz"
LOADER = "ld-musl-aarch64.so.1"
LOADER_SHA = "53282acc2be8a08a9fdcf880334bf35bbfd0a13862b7f3616be3919fcda11793"


def require(condition, message):
    if not condition:
        raise SystemExit(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def manifest(files):
    return "".join(f"{sha(files[p])}  {p}\n" for p in sorted(files)).encode("ascii")


def read_libs(path, tmp):
    result = {}
    with tarfile.open(path, "r:gz") as tar:
        for m in tar:
            name = m.name.removeprefix("lib/")
            if name not in LIBS or m.name != "lib/" + name:
                continue
            require(m.isreg() and 0 < m.size <= 2**21 and name not in result, "Unexpected library member")
            payload = tar.extractfile(m).read()
            require(sha(payload) == LIBS[name], "Unexpected Weston runtime " + name)
            result[name] = tmp / name
            result[name].write_bytes(payload)
    require(set(result) == set(LIBS), "Incomplete Weston archive")
    return [result[k] for k in LIBS]


def elf_info(data):
    """Read dynamic symbols and DT_NEEDED from a little-endian ELF64 AArch64 file."""
    require(data[:6] == b"\x7fELF\x02\x01" and data[16:20] == b"\x03\x00\xb7\x00",
            "Expected an AArch64 PIE or shared library")
    begin, = struct.unpack_from("<Q", data, 40)
    stride, count = struct.unpack_from("<HH", data, 58)
    require(stride == 64 and count > 0 and begin + count*stride <= len(data), "Missing section headers")
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, begin+i*stride) for i in range(count)]
    needs, exports, imports = set(), set(), set()
    for _, kind, _, _, off, size, link, _, _, unit in sections:
        if kind not in (6, 11):
            continue
        require(unit == (16 if kind == 6 else 24) and size % unit == 0, "Unexpected ELF table")
        names, length = sections[link][4:6]
        def string(index):
            end = data.index(b"\0", names+index, names+length)
            return data[names+index:end].decode("ascii")
        for i in range(off, off+size, unit):
            if kind == 6:
                key, value = struct.unpack_from("<QQ", data, i)
                if key == 1:
                    needs.add(string(value))
                require(key not in (15, 29), "Do not embed an RPATH or RUNPATH")
            else:
                index, info, _, section = struct.unpack_from("<IBBH", data, i)
                if index and info >> 4 in (1, 2):
                    (exports if section else imports).add(string(index))
    return needs, exports, imports


def verify_elf(data, libraries, loader):
    needed, _, imports = elf_info(data)
    require(needed == {*LIBS, "libc.so"}, "Unexpected dynamic dependencies")
    require(b"/lib/ld-musl-aarch64.so.1\x00" in data and bytes(HERE) not in data and
            bytes(Path.home()) not in data, "Incorrect interpreter or private path")
    require(imports and "wl_proxy_marshal_flags" in imports and "cairo_create" in imports,
            "Missing Wayland or Cairo client")
    runtime = set()
    for library in libraries:
        runtime.update(elf_info(library.read_bytes())[1])
    if loader:
        payload = loader.read_bytes()
        require(sha(payload) == LOADER_SHA, "Unexpected Alpine loader")
        runtime.update(elf_info(payload)[1])
        missing = sorted(imports-runtime)
    else:
        missing = sorted(s for s in imports-runtime if s.startswith(("wl_", "cairo_")))
    require(not missing, "Missing imports " + repr(missing))
    return len(imports)


def archive(files):
    data = io.BytesIO()
    with gzip.GzipFile(fileobj=data, mode="wb", mtime=0) as gz:
        with tarfile.open(fileobj=gz, mode="w", format=tarfile.USTAR_FORMAT) as tar:
            for path, blob in sorted(files.items()):
                entry = tarfile.TarInfo(path)
                entry.size = len(blob)
                entry.mode = 0o600 if path == "FILES.sha256" else 0o700
                tar.addfile(entry, io.BytesIO(blob))
    return data.getvalue()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--weston", type=Path, required=True, help="trusted bl8000-weston-aarch64.tar.gz")
    parser.add_argument("--out", type=Path, required=True, help="new output directory")
    parser.add_argument("--zig", default="zig", help="path to Zig 0.13.0")
    parser.add_argument("--loader", type=Path, help="also verify against the trusted Alpine " + LOADER)
    args = parser.parse_args()
    out = args.out.resolve()
    require(not out.exists(), "Use a new output directory")
    zig = shutil.which(args.zig)
    require(zig, "Zig not found")
    zig = str(Path(zig).resolve())
    require(subprocess.check_output([zig, "version"]).strip() == b"0.13.0", "Use Zig 0.13.0")
    for name in SCRIPTS:
        subprocess.run(["sh", "-n", HERE / name], check=True)
    with tempfile.TemporaryDirectory(prefix=".cell-", dir=out.parent) as td:
        temp = Path(td)
        libs = read_libs(args.weston, temp)
        exe = temp / "bl8000-cell"
        env = dict(os.environ)
        env.setdefault("ZIG_LOCAL_CACHE_DIR", str(temp / "zig-local"))
        env.setdefault("ZIG_GLOBAL_CACHE_DIR", str(temp / "zig-global"))
        subprocess.run([zig, "cc", "-target", "aarch64-linux-musl", "-dynamic", "-std=gnu11",
                        "-O2", "-Wall", "-Wextra", "-Wformat=2", "-Werror", "-fPIE", "-pie",
                        "-fstack-protector-strong", "-s", "-o", exe, *SOURCES, *libs],
                       check=True, cwd=HERE, env=env)
        binary = exe.read_bytes()
        n = verify_elf(binary, libs, args.loader)
        print("Verified ARM64 ELF,", n, "imports. Checked", "all imports" if args.loader else
              "Wayland and Cairo imports only. Supply --loader to check libc.")
        files = {p: (HERE / p).read_bytes() for p in SCRIPTS}
        files["bl8000-cell"] = binary
        files["FILES.sha256"] = manifest(files)
        packed = archive(files)
        with tarfile.open(fileobj=io.BytesIO(packed), mode="r:gz") as check:
            require({e.name: check.extractfile(e).read() for e in check} == files,
                    "Archive verification failed")
        release = temp / "package"
        release.mkdir()
        assets = {TAR: packed, "README-RU.md": (HERE / "README-RU.md").read_bytes()}
        install = (HERE / "INSTALL-RU.in").read_text(encoding="utf-8")
        require(install.count("@CELL_SHA256@") == 1, "Missing install checksum")
        assets["INSTALL-RU.md"] = install.replace("@CELL_SHA256@", sha(packed)).encode()
        for p in (*SOURCES, *HEADERS, *SCRIPTS, "build.py", "check.c", "README-RU.md", "INSTALL-RU.in"):
            assets["src/" + p] = (HERE / p).read_bytes()
        assets["SHA256SUMS"] = manifest(assets)
        for name, payload in assets.items():
            dest = release / name
            dest.parent.mkdir(exist_ok=True)
            dest.write_bytes(payload)
        release.rename(out)
        print(sha(packed), TAR)


if __name__ == "__main__":
    main()
