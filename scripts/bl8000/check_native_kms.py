#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the real direct KMS and display lifetime on a synthetic SoC."""
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_native_layout import ROOT, part, run, types

DRM = ROOT / "drivers/gpu/drm"
scan = DRM / "bl8000-scan.c"
direct = DRM / "bl8000-direct.c"
legacy = (DRM / "bl8000-kms.c").read_text()
code = direct.read_text()
for name in ("bl8000_display_present(", "drm_atomic_helper_fake_vblank(",
             "drm_atomic_helper_commit_tail(", "no_vblank = true", "vmalloc_user("):
    if name in code or name in scan.read_text():
        raise ValueError("emulated display hook in native path: " + name)
if "cs->no_vblank = true;" not in legacy or "bl8000_display_present(" not in legacy:
    raise ValueError("the previous console/copy path must remain available")
if "drm_crtc_send_vblank_event(crtc, e);" not in code:
    raise ValueError("no verified flip event")
if "bl_direct_buffer(ps->fb)" not in code or "DRM_FORMAT_XRGB8888" not in code:
    raise ValueError("primary plane checks")
model = Path(__file__).with_name("native-kms-model.c.in").read_text()
fragments = {
    "TYPES": types,
    "SCAN": part(scan, "#define BL_SCAN_MS", "void bl_direct_registered("),
    "EVENTS": part(direct, "static void direct_cancel(", "static const struct drm_mode_config_helper_funcs"),
    "COMMIT": part(direct, "static int direct_commit(", "const struct drm_mode_config_funcs bl_direct_modes"),
}
for k, value in fragments.items():
    marker = "/* " + k + " */"
    if model.count(marker) != 1:
        raise ValueError(k)
    model = model.replace(marker, value)
if __name__ == "__main__":
    run(model, "kms-owner")
