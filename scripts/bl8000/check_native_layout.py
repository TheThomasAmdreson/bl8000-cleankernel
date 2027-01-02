#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compile the exact slot policy with host-only types. Never open a device."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
FB = ROOT / "drivers/video/fbdev"
SOC = ROOT / "include/linux/soc/mediatek"


def part(path, first, last):
    data = path.read_text()
    a = data.index(first)
    return data[a:data.index(last, a)]


def run(spec, label):
    with tempfile.TemporaryDirectory(prefix="bl8000-display-") as temp:
        test = Path(temp) / label
        cmd = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cmd + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2",
                              "-UNDEBUG", "-x", "c", "-", "-o", str(test)],
                       input=spec, text=True, check=True)
        subprocess.run([test], check=True, timeout=15)


types = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
typedef uint64_t phys_addr_t;
typedef uint64_t u64;
typedef uint32_t u32;
#define BIT(n) (1U << (n))
#define SZ_64K 65536U
#define IS_ALIGNED(v,n) (!((v)&((n)-1)))
#define ALIGN(v,n) (((v)+(n)-1) & ~((n)-1))
""" + part(SOC / "bl8000-native.h", "#define BL_NATIVE_WIDTH", "/* Internal") + \
    part(FB / "bl8000-native-layout.h", "static inline int bl_native_layout", "#endif")


def main():
    check = types + part(FB / "bl8000-lk.c", "static bool native_seen", "__setup(").replace(
        "__initdata", "").replace("__ro_after_init", "").replace("__init", "") + r"""
int main(void)
{
    struct bl8000_native_pool p = {};
    const u32 bytes = 32178176;
    const u64 end = 0x80000000ULL - bytes;
    assert(!native_requested && bl8000_native_profile("native") && native_requested);
    assert(bl8000_native_profile("native") && !native_requested);
    native_seen=false;
    assert(bl8000_native_profile("native-extra") && !native_requested);
    assert(bl8000_native_profile("native") && !native_requested);
    assert(BL_NATIVE_WIDTH == 1080 && BL_NATIVE_HEIGHT == 2460);
    assert(BL_NATIVE_PITCH == 4352 && BL_NATIVE_ROWS == 2464);
    assert(BL_NATIVE_FRAME == 10723328 && BL_NATIVE_FRAME % 4096 == 0);
    assert(bytes - 3*BL_NATIVE_FRAME == 8192);
    for (unsigned int bits = 0; bits < 16; ++bits) {
        int rc = bl_native_layout(0x40000000ULL, bytes, bits, &p);
        if (bits==1 || bits==4) {
            assert(!rc && p.base == 0x40000000ULL && (1U<<p.home)==bits);
            assert(bl_native_layout(end, bytes, bits, &p)==0);
            for (unsigned int i=0;i<3;i++) {
                u64 start=p.base+i*BL_NATIVE_FRAME;
                assert(!(start%4096) && start+BL_NATIVE_FRAME<=0x80000000ULL);
            }
        } else assert(rc==-ENOLINK);
    }
    assert(bl_native_layout(0x3fff0000ULL,bytes,1,&p)==-ERANGE);
    assert(bl_native_layout(end+65536,bytes,1,&p)==-ERANGE);
    assert(bl_native_layout(UINT64_MAX-65535,bytes,1,&p)==-ERANGE);
    assert(bl_native_layout(end,bytes-1,1,&p)==-ERANGE);
    assert(bl_native_layout(end-4096,bytes,1,&p)==-ERANGE);
    for(unsigned int i=0;i<300;i++)
        assert(bl_native_rate(i)==(i==60 || i==90 || i==120));
    puts("BL8000 native layout: console ownership, padded slots and profile gates passed");
    return 0;
}
"""
    run(check, "layout")


if __name__ == "__main__":
    main()
