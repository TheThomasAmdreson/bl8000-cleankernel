#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the actual packet walk, VM, fade and screen code on host-only fixtures."""
from hashlib import sha256
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
src = here.parents[4]
fb = src / 'drivers/video/fbdev'


def without_includes(path):
    return '\n'.join(line for line in path.read_text().splitlines()
                     if not line.startswith('#include '))


def part(path, first, last):
    data = path.read_text()
    start = data.index(first)
    return data[start:data.index(last, start)]


def run():
    code = (here / 'panel_io.c.in').read_text()
    code = code.replace('/* PANEL_HEADER */', without_includes(fb / 'bl8000-panel.h'))
    code = code.replace('/* PANEL_CODE */', without_includes(fb / 'bl8000-panel.c'))
    code = code.replace('/* DSI_CODE */',
                        part(fb / 'bl8000-dsi.c', '#define DSI_START', 'static ssize_t panel_show('))
    code = code.replace('/* DRM_MODE */',
                        part(fb / 'bl8000-dsi.c', 'int bl8000_display_mode(', '#endif'))
    code = code.replace('/* FADE_CODE */',
                        part(src / 'drivers/video/backlight/bl8000.c',
                             'static int bl8000_fade(', 'static int bl8000_check_fb('))
    code = code.replace('/* SCREEN_CODE */',
                        part(here.parent / 'display.c', 'static int set_level(', 'static void field(') +
                        part(here.parent / 'display.c', 'static int screen(', 'static int draw_pattern('))
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'panel'
        subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                       ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-I", str(here.parent), "-x", "c", "-", "-o", str(exe)],
                       text=True, input=code, check=True)
        subprocess.run([exe], cwd=tmp, check=True)
        # Expected tagged streams from the stock Image, not from the C table.
        for name, digest in [
                ('LS', '48352c686f7cb42ab42e3501e80218b27eecee55fba3084429535361d537354c'),
                ('DJ', 'e163d46a46784a0ddf320f6dee424e077f7321b076aac2b9cd09fc77315f3230')]:
            if sha256((Path(tmp) / name).read_bytes()).hexdigest() != digest:
                raise ValueError(f'{name} packet bytes differ from the factory Image')
    print("Both complete tagged panel packet streams match factory SHA-256.")


if __name__ == '__main__':
    run()
