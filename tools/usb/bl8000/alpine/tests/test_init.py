#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Protect the 4.19 display/SCPSYS ordering and exercise the real init callback."""
from pathlib import Path
import os
import re
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[5]
source = (root / 'drivers/video/fbdev/bl8000-lk.c').read_text()
backlight = (root / 'drivers/video/backlight/bl8000.c').read_text()
make = (root / 'drivers/Makefile').read_text()
dd = (root / 'drivers/base/dd.c').read_text()
clk = (root / 'drivers/clk/clk.c').read_text()
# In 4.19 all level-7 calls precede 7s calls, then link order matters.
assert 'late_initcall(deferred_probe_initcall);' in dd
assert 'late_initcall_sync(clk_disable_unused);' in clk
assert make.index('+= video/') < make.index('+= clk/')
assert re.findall(r'^\w*initcall\w*\(bl8000_\w+\);', source, re.M) == [
    'late_initcall_sync(bl8000_init);']
assert 'builtin_platform_driver(bl8000_driver)' not in backlight
assert 'int __init bl8000_backlight_register(void)' in backlight
init = source[source.index('static void __init bl8000_connect('):
              source.index('late_initcall_sync(bl8000_init);')]
code = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define CONFIG_DRM_BL8000_LK 1
#define CONFIG_BACKLIGHT_BL8000 1
#define __init
#define EPROBE_DEFER 517
#define pr_info(...) ((void)0)
#define pr_warn(...) ((void)0)
#define pr_err(...) ((void)0)
#define smp_store_release(p, v) (*(p) = (v))
struct kobject { int unused; };
struct fb_info { int dev; };
struct bl8000_video { int ready; };
#define BL_HEIGHT 2460
#define bl8000_dirty(info, first, end) assert((info) && (first) == 0 && (end) == BL_HEIGHT)
#define schedule_delayed_work(work, delay) assert((delay) == 0 && main_fb.connected)
#define bl8000_scanout_init(dir, layout, gates, video) assert((dir) && (video)->ready)
#define bl8000_scanout_slots() slots
#define bl8000_touch_status_init(dir) assert((dir) && main_fb.connected && !main_fb.result)
struct bl8000_fb {
    int link, result;
    const char *step;
    bool connected;
    struct kobject *dir;
    struct fb_info *info;
    struct { int panel; } layout;
};
static struct bl8000_fb main_fb;
static struct kobject directory;
static struct fb_info info;
static int link_rc, fb_rc, dsi_rc, pwm_rc, kms_rc;
static unsigned int fb_calls, dsi_calls, pwm_calls, kms_calls;
static unsigned int refresh_calls, slots;
static bool board, sysfs;
#define of_machine_is_compatible(s) (board && !strcmp((s), "mediatek,MT6877"))
#define kobject_create_and_add(a, b) (sysfs ? &directory : NULL)
#define sysfs_create_file(a,b) (0)
#define kobject_put(a) ((void)0)
static int bl8000_display_ready(void) { return main_fb.link; }
static int bl8000_handoff(struct bl8000_fb *fb)
{
    assert(fb == &main_fb && fb->link == -EPROBE_DEFER);
    fb->layout.panel = 2;
    return link_rc;
}
static int bl8000_register_fb(struct bl8000_fb *fb)
{
    assert(fb == &main_fb && !bl8000_display_ready());
    fb_calls++;
    if (!fb_rc)
        fb->info = &info;
    return fb_rc;
}
static int bl8000_dsi_adopt(struct kobject *dir, int panel, struct bl8000_video *video)
{
    assert(fb_calls == 1 && !fb_rc && !pwm_calls && panel == 2 && dir == &directory);
    video->ready = 1;
    dsi_calls++;
    return dsi_rc;
}
static int bl8000_kms_register(int dev)
{
    assert(dsi_calls == 1 && !dsi_rc && dev == info.dev);
    kms_calls++;
    return kms_rc;
}
static void bl8000_refresh_register(struct kobject *dir)
{
    assert(dir == &directory && slots && kms_calls == 1);
    assert(!main_fb.connected && !dsi_rc);
    refresh_calls++;
}
static int bl8000_backlight_register(void)
{
    assert(!bl8000_display_ready() && !pwm_calls);
    pwm_calls++;
    return pwm_rc;
}
''' + init + r'''
int main(void)
{
    assert(bl8000_init() == -ENODEV);
    board = true;
    for (unsigned int i = 0; i < 256; i++) {
        main_fb = (struct bl8000_fb){ .link = -EPROBE_DEFER };
        fb_calls = dsi_calls = pwm_calls = kms_calls = 0;
        refresh_calls = 0;
        slots = i & 128 ? 0 : 5;
        link_rc = i & 1 ? -EPROBE_DEFER : (i & 2 ? -ENODEV : 0);
        fb_rc = i & 4 ? -ENOENT : 0;
        dsi_rc = i & 8 ? -ENODEV : 0;
        kms_rc = i & 16 ? -EIO : 0;
        pwm_rc = i & 32 ? -EIO : 0;
        sysfs = i & 64;
        assert(bl8000_init() == (link_rc ? link_rc : fb_rc));
        assert(bl8000_display_ready() != -EPROBE_DEFER);
        assert(fb_calls == !link_rc);
        assert(main_fb.connected == (!link_rc && !fb_rc));
        assert(pwm_calls == !link_rc);
        assert(dsi_calls == (!link_rc && !fb_rc && sysfs));
        assert(kms_calls == (dsi_calls && !dsi_rc && slots));
        assert(refresh_calls == kms_calls);
    }
    puts("Display init, refresh publication, clock ordering and 256 dependency outcomes passed.");
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'init'
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-x", "c", "-", "-o", str(exe)], text=True, input=code, check=True)
    subprocess.run([exe], check=True)
