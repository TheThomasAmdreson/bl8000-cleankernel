#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Assemble the BL8000 GL overlay. No downloads, installation or execution."""
import argparse
import gzip
import hashlib
import io
from pathlib import Path
import stat
import struct
import tarfile

HERE = Path(__file__).resolve().parent
WESTON = "bb0835be5cb753bd0e6c0ef73725ca42cc7212957fec3bac556205daf3a9cd88"
RENDERER = "d4180992418efa2fecde8427684c59421a70217705c617e3496e3d1dbc00905e"
LIBS = ("libEGL.so.1", "libGLESv2.so.2", "libgbm.so.1", "libglapi.so.0",
        "libgallium-24.3.4.so", "gbm/dri_gbm.so")
SCRIPTS = ("start.sh", "run-gl.sh", "gl-check.sh", "gl.ini")
CLIENTS = ("bl8000-egl", "bl8000-frames", "bl8000-jm-info")


def require(ok, why):
    if not ok:
        raise ValueError(why)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def blob(path):
    st = path.lstat()
    require(stat.S_ISREG(st.st_mode) and 0 < st.st_size < 128 << 20, str(path))
    return path.read_bytes()


def payload(directory, weston):
    require(sha(blob(weston)) == WESTON, "Expected the tested Weston ARM64 archive")
    with tarfile.open(weston, "r:gz") as t:
        checksum = sha(t.extractfile("FILES.sha256").read())
    scripts = {n: blob(HERE / n) for n in SCRIPTS}
    require(checksum.encode() in scripts["start.sh"], "Stale Weston manifest pin")
    names = ["lib/"+s for s in LIBS] + ["bin/"+s for s in CLIENTS] + ["modules/gl-renderer.so"]
    data = {n: blob(directory / n) for n in names}
    require(sha(data["modules/gl-renderer.so"]) == RENDERER, "Expected Weston 14.0.2-r5 module")
    for name, raw in data.items():
        require(raw.startswith(b"\x7fELF\x02\x01\x01") and
                struct.unpack_from("<HH", raw, 16) == (3, 183), "Expected ARM64 DYN "+name)
        for unsafe in (b"/Users/", b"/home/", b"/private/var/", b"qemu-frame-trace",
                       b"bl8000-simkms", b"vm-probe", b"trace_only_no_render="):
            require(unsafe not in raw, "Local path or virtual fixture in "+name)
    lib = data["lib/libgallium-24.3.4.so"]
    for token in (b"bl8000_gl=ready", b"BL8000_KBASE", b"Mali-G68 (Panfrost)", b"/dev/mali0"):
        require(token in lib, "Missing JM component")
    for token in (b"softpipe_create_screen", b"llvmpipe_create_screen"):
        require(token not in lib, "Use the hardware-only Mesa build")
    require(b"4.19.191-bl8000-0.16" in data["bin/bl8000-egl"] and
            b"gl_callbacks=4" in data["bin/bl8000-frames"], "Wrong test clients")
    require(b"egl_stage=" in data["bin/bl8000-egl"], "Missing GL stage breadcrumbs")
    require(b"/run/bl8000-gl-0161/runtime" in data["bin/bl8000-frames"], "Stale Wayland client")
    inspector = data["bin/bl8000-jm-info"]
    for token in (b"jm_init=%s", b"jm_caps=1", b"node-timeout", b"js1-tiler", b"js1-compute"):
        require(token in lib and token in inspector, "Missing matching JM diagnostics")
    require(b"jm_inspect=" in inspector and b"/dev/dri/" not in inspector and
            b"libGLESv2.so" not in inspector and b"libEGL.so" not in inspector,
            "Unexpected monitor client")
    require(b"BL8000_KBASE=0.16.1 " in scripts["run-gl.sh"] and
            b"BL8000-GL-2 version=0.16 kit=0.16.1 " in scripts["start.sh"], "Stale launcher")
    data.update(scripts)
    data["FILES.sha256"] = "".join(sha(v)+"  "+k+"\n" for k, v in sorted(data.items())).encode()
    return data


def archive(files):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for name, body in sorted(files.items()):
            info = tarfile.TarInfo(name)
            info.size = len(body)
            info.mode = 0o755 if name.startswith("bin/") else 0o644
            tar.addfile(info, io.BytesIO(body))
    with io.BytesIO() as out:
        with gzip.GzipFile(fileobj=out, mode="wb", compresslevel=5, mtime=0) as gz:
            gz.write(buf.getvalue())
        return out.getvalue()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("directory", type=Path)
    p.add_argument("weston", type=Path)
    p.add_argument("out", type=Path, help="new RAM tar.gz file")
    args = p.parse_args()
    files = payload(args.directory, args.weston)
    packed = archive(files)
    with tarfile.open(fileobj=io.BytesIO(packed), mode="r:gz") as t:
        require(t.getnames() == sorted(files), "Inconsistent tar inventory")
        for ent in t:
            require(ent.isfile() and t.extractfile(ent).read() == files[ent.name], ent.name)
    with args.out.open("xb") as out:
        out.write(packed)
    print(sha(packed), args.out.name)


if __name__ == "__main__":
    main()
