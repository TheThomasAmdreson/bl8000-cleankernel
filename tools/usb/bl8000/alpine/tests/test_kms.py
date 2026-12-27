#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check DRM geometry, copy boundaries, restoration and optional CLI via mocks."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
src = here.parents[4]
kms = (src / 'drivers/gpu/drm/bl8000-kms.c').read_text()
register = kms[kms.index('static int bl_register('):]
assert 'allow_fb_modifiers = true' not in register
assert 'formats, ARRAY_SIZE(formats), NULL, &kms->connector' in ' '.join(register.split())
fb_create = kms[kms.index('static struct drm_framebuffer *\nbl_fb_create('):
                kms.index('static enum drm_mode_status\nbl_mode_valid(')]
assert 'cmd->flags ||' in fb_create and 'cmd->modifier[0] != DRM_FORMAT_MOD_LINEAR' in fb_create
fb = (src / 'drivers/video/fbdev/bl8000-lk.c').read_text()
code = (here / 'kms_io.c.in').read_text()
code = code.replace('/* FRAME */', fb[fb.index('static void bl8000_push_rows('):
                                      fb.index('static void bl8000_copy(')] +
                    fb[fb.index('static int bl8000_present('):
                       fb.index('static const struct file_operations bl8000_preview_ops')])
code = code.replace('/* LIMITS */',
                    kms[kms.index('static enum drm_mode_status\nbl_mode_valid('):
                        kms.index('static void bl_restore(')] +
                    kms[kms.index('static int bl_atomic_check('):
                        kms.index('static const struct drm_mode_config_funcs bl_mode_funcs')])

with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'kms'
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-I", str(here.parent), "-x", "c", "-", "-o", str(exe)],
                   text=True, input=code, check=True)
    subprocess.run([exe], check=True)
