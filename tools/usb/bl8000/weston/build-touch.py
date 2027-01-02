#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build the optional Weston client in isolation. No device, package installation or network."""
import argparse
import hashlib
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
# Reuse exact dependency pins and the ELF verifier used by the Weston panel.
tools = runpy.run_path(str(HERE.parent / "cell-panel/build.py"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--weston", type=Path, required=True, help="trusted bl8000-weston-aarch64.tar.gz")
    parser.add_argument("--out", type=Path, required=True, help="new binary file")
    parser.add_argument("--zig", default="zig", help="Zig 0.13.0")
    parser.add_argument("--loader", type=Path, help="verify all libc symbols with the supplied musl loader")
    args = parser.parse_args()
    require = tools["require"]
    zig = shutil.which(args.zig)
    require(zig and subprocess.check_output([zig, "version"]).strip() == b"0.13.0", "Use Zig 0.13.0")
    zig = str(Path(zig).resolve())
    destination = args.out.absolute()
    require(destination.parent.is_dir() and not destination.exists() and not destination.is_symlink(),
            "Select a fresh output filename")
    with tempfile.TemporaryDirectory(prefix=".touch-", dir=destination.parent) as tmp:
        temp = Path(tmp)
        libraries = tools["read_libs"](args.weston, temp)
        exe = temp / "bl8000-touch"
        env = dict(os.environ)
        env.setdefault("ZIG_LOCAL_CACHE_DIR", str(temp / "zig-local"))
        env.setdefault("ZIG_GLOBAL_CACHE_DIR", str(temp / "zig-global"))
        subprocess.run([zig, "cc", "-target", "aarch64-linux-musl", "-dynamic", "-std=gnu11",
                        "-O2", "-Wall", "-Wextra", "-Wformat=2", "-Werror", "-fPIE", "-pie",
                        "-fstack-protector-strong", "-s", "-o", exe, "touch-client.c", *libraries],
                       check=True, cwd=HERE, env=env)
        binary = exe.read_bytes()
        imports = tools["verify_elf"](binary, libraries, args.loader)
        require(b"wl_touch_interface\0" in binary and b"wl_callback_interface\0" in binary,
                "Missing touch or frame callback interface")
        os.link(exe, destination)
        print("Verified ARM64 ELF,", imports, "imports.",
              "All imports checked." if args.loader else "Only Wayland and Cairo signatures checked.")
        print(hashlib.sha256(binary).hexdigest(), destination.name)


if __name__ == "__main__":
    main()
