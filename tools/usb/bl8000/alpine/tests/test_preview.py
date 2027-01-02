#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the Alpine command without any real device access, locks or waits."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
display = (here.parent / "display.c").read_text()
functions = display[display.index("static int draw_pattern("):]
devices = display[display.index("#define FB "):display.index("static int attr_read(")]
code = r'''
#include <assert.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <unistd.h>
#include "phone.h"
#include "pixels.h"
#define FBIOGET_FSCREENINFO 1
#define FBIOGET_VSCREENINFO 2
#define FB_TYPE_PACKED_PIXELS 0
#define FB_VISUAL_TRUECOLOR 2
struct fb_fix_screeninfo {
    char id[16];
    unsigned type, visual, line_length, smem_len;
};
struct bits { unsigned offset, length; };
struct fb_var_screeninfo {
    unsigned xres, yres, bits_per_pixel, xoffset, yoffset;
    struct bits red, green, blue, transp;
};
static int display_lock, painter_lock, fb_open, preview_open;
static int denied, calls, sleeps, reports, short_write, wrong_geometry;
static int mock_open(const char *path, int flags)
{
    assert(flags & O_NOFOLLOW);
    if (!strcmp(path, "/dev/fb0")) {
        assert((flags & O_ACCMODE) == O_RDONLY);
        assert(!fb_open && !display_lock && painter_lock);
        fb_open = 1;
        return 10;
    }
    if (!strcmp(path, "/dev/bl8000-preview")) {
        assert((flags & O_ACCMODE) == O_WRONLY);
        assert(!fb_open && !preview_open && !display_lock && painter_lock);
        if (denied) { errno = ENODEV; return -1; }
        preview_open = 1;
        return 11;
    }
    if (!strcmp(path, RUN "preview.lock")) {
        assert(!painter_lock);
        painter_lock = 1;
        return 12;
    }
    assert(!strcmp(path, RUN "display.lock"));
    display_lock = 1;
    return 13;
}
static int mock_close(int fd)
{
    if (fd == 10) { assert(fb_open); fb_open = 0; }
    else if (fd == 11) { assert(preview_open); preview_open = 0; }
    else if (fd == 12) { assert(painter_lock); painter_lock = 0; }
    else { assert(fd == 13 && display_lock); display_lock = 0; }
    return 0;
}
static int mock_ioctl(int fd, int op, void *arg)
{
    assert(fd == 10 && fb_open);
    if (op == FBIOGET_FSCREENINFO)
        *(struct fb_fix_screeninfo *)arg = (struct fb_fix_screeninfo){
            .id = "bl8000-lk", .visual = 2,
            .line_length = wrong_geometry ? 4320 : BL_STRIDE,
            .smem_len = BL_STRIDE * BL_H,
        };
    else {
        assert(op == FBIOGET_VSCREENINFO);
        *(struct fb_var_screeninfo *)arg = (struct fb_var_screeninfo){
            .xres = BL_W, .yres = BL_H, .bits_per_pixel = 32, .red = {16,8},
            .green = {8,8}, .blue = {0,8}, .transp = {24,8},
        };
    }
    return 0;
}
static ssize_t mock_write(int fd, const uint32_t *p, size_t count)
{
    assert(!fb_open && fd == 11 && preview_open && painter_lock && !display_lock);
    assert(count == BL_STRIDE * BL_H);
    assert(p[0] == 0xffffffff && p[24 * BL_STRIDE / 4 + 24] == 0xff000000);
    assert(p[(BL_H - 1) * BL_STRIDE / 4 + BL_W - 1] == 0xffffffff);
    ++calls;
    return (ssize_t)count - short_write;
}
static int mock_flock(int fd, int flags)
{
    assert(fd == 12 && flags == (LOCK_EX | LOCK_NB));
    return 0;
}
static void mock_sleep(int seconds)
{
    assert(seconds == 5 && preview_open && !display_lock);
    sleeps++;
}
void display_info(void) { assert(!preview_open); reports++; }
static enum kms_action last_action;
static int kms_error;
int kms_cmd(enum kms_action action)
{
    assert(painter_lock && !display_lock && !preview_open && !fb_open);
    last_action = action;
    return kms_error;
}
static int screen(const char *action) { (void)action; abort(); }
static int get_level(void) { abort(); }
static int set_level(int n) { (void)n; abort(); }
#define open(path, flags, ...) mock_open((path), (flags))
#define close mock_close
#define write mock_write
#define ioctl mock_ioctl
#define sleep mock_sleep
#define flock mock_flock
#define geteuid() 0
''' + devices + functions + r'''
int main(void)
{
    char *args[] = { "phone", "pattern", "bars", NULL };
    assert(!display_cmd(3, args));
    assert(calls == 1 && sleeps == 1 && reports == 1);
    denied = 1;
    assert(display_cmd(3, args) == 1 && calls == 1);
    denied = 0;
    wrong_geometry = 1;
    assert(display_cmd(3, args) == 1 && calls == 1);
    wrong_geometry = 0;
    short_write = 1;
    assert(display_cmd(3, args) == 1 && calls == 2);
    assert(!painter_lock && !fb_open && !preview_open && !display_lock);
    assert(sleeps == 1 && reports == 1);
    char *test[] = { "phone", "kms", "flip", NULL };
    assert(!display_cmd(3, test) && last_action == KMS_FLIP && !painter_lock);
    assert(display_cmd(4, test) == 2 && !painter_lock);
    test[2] = "unknown";
    assert(display_cmd(3, test) == 2 && !painter_lock);
    test[2] = "bars";
    assert(!display_cmd(3, test) && last_action == KMS_BARS && !painter_lock);
    assert(!display_cmd(2, test) && last_action == KMS_INFO && !painter_lock);
    const char *names[] = {"path", "irq", "probe", "mali"};
    enum kms_action actions[] = {KMS_PATH, KMS_IRQ, KMS_PROBE, KMS_MALI};
    for (unsigned i=0; i<4; ++i) {
        test[2] = (char *)names[i];
        assert(!display_cmd(3, test) && last_action == actions[i] && !painter_lock);
        assert(display_cmd(4, test) == 2 && !painter_lock);
    }
    test[2] = "flip";
    kms_error = -ETIMEDOUT;
    assert(display_cmd(3, test) == 1 && last_action == KMS_FLIP && !painter_lock);
    assert(!display_lock && !preview_open && !fb_open);
    puts("Timed pattern CLI and KMS info/bars/flip/path/irq/probe/mali lock and dispatch checks passed.");
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'preview'
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-I", str(here.parent), "-x", "c", "-", "-o", str(exe)],
                   text=True, input=code, check=True)
    proc = subprocess.run([exe], capture_output=True, text=True)
    if proc.returncode:
        raise RuntimeError(proc.stderr)
    assert proc.stderr.count('See phone display.') == 4
    print(proc.stdout.splitlines()[-1])
