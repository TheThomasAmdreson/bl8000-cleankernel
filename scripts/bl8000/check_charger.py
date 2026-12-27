#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-only MT6360 readback tests. Optional checks against the BL8000 Image."""
import argparse
import hashlib
import os
from pathlib import Path
import shlex
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
POWER = ROOT / "drivers/power/supply/mt6360_bc12.c"


def require(ok, message):
    if not ok:
        raise ValueError(message)


def verify_image(path):
    img = path.read_bytes()
    require(hashlib.sha256(img).hexdigest() ==
            "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35",
            "unexpected BL8000 Image")

    def word(o):
        return struct.unpack_from("<I", img, o)[0]

    def ptr(o):
        return struct.unpack_from("<Q", img, o)[0] - 0xffffff8008080000

    def cstr(o):
        return img[o:img.index(0, o)].decode("ascii")

    def branch(pc, target, link=True):
        insn = word(pc)
        off = ((insn & 0x3ffffff) ^ 0x2000000) - 0x2000000
        require(insn >> 26 == (0x25 if link else 5) and pc + 4*off == target,
                f"branch at {pc:#x}")

    def mov(pc, reg, value, high=None):
        require(word(pc) == 0x52800000 | ((value & 0xffff) << 5) | reg,
                f"MOVZ at {pc:#x}")
        if high is not None:
            require(word(high) == 0x72a00000 | ((value >> 16) << 5) | reg,
                    f"MOVK at {high:#x}")

    # The first eleven reads justify the allowed selectors. The last two
    # are the factory watchdog path and must stay outside the new callback.
    for pc, register, call in [
            (0x8701b0, 0x12, 0x8701bc), (0x86ea2c, 0x13, 0x86ea34),
            (0x86e9e0, 0x14, 0x86e9e8), (0x86f354, 0x16, 0x86f35c),
            (0x86e67c, 0x17, 0x86e684), (0x870170, 0x19, 0x87017c),
            (0x86f48c, 0x1c, 0x86f494), (0x87018c, 0x4a, 0x870198),
            (0x8713b8, 0xe0, 0x8713bc), (0x8715d0, 0xe1, 0x8715d4),
            (0x871690, 0xe3, 0x871694), (0x86ed10, 0x11, 0x86ed14),
            (0x871830, 0x11, 0x871834)]:
        mov(pc, 1, register)
        branch(call, 0x868c58)
    for pc, opcode in [
            (0x86e690, 0x53021c08), (0x86ea40, 0x53021c08),   # bits 7:2
            (0x86e9f4, 0x53011c08), (0x86f36c, 0x53011c08),   # bits 7:1
            (0x870284, 0x53041f10), (0x870308, 0x12000275),   # IEOC and CHG_EN
            (0x8701a0, 0x53061c09), (0x86f49c, 0x53010408),   # status and timer
            (0x8713c4, 0x362000e0), (0x86f3b4, 0x53061808),   # TREG and MIVR
            (0x8715dc, 0x53071c03), (0x8716bc, 0x361800d4)]:  # VBUSOV and TMRI
        require(word(pc) == opcode, f"instruction at {pc:#x}")
    require([cstr(ptr(0x1a346e8 + 8*i)) for i in range(4)] ==
            ["ready", "progress", "done", "fault"], "status labels")
    require("thermal regulation loop is active" in cstr(0x17db743), "TREG")
    require("ICHG" in cstr(0x16d11a5) and "CHG_EN" in cstr(0x18e8dc4), "labels")
    for pc, reg, value, high in [
            (0x86e68c, 9, 100000, 0x86e694), (0x86ea3c, 10, 100000, 0x86ea48),
            (0x86ea44, 9, 50000, None), (0x86e9f0, 10, 3900000, 0x86e9fc),
            (0x86e9f8, 9, 10000, None), (0x86f364, 9, 100000, 0x86f370),
            (0x86f368, 10, 3900000, 0x86f374), (0x87026c, 11, 50000, None),
            (0x870258, 9, 100000, 0x870260)]:
        mov(pc, reg, value, high)

    # DT controls, bit positions, CFI jump targets and maximum selectors.
    for i, (reg, shift, mask, mapper, cap_at, cap) in enumerate([
            (0x17, 2, 0xfc, 0x86dd38, 0x86dd68, 49),
            (0x13, 2, 0xfc, 0x86dd74, 0x86ddac, 63),
            (0x16, 1, 0xfe, 0x86ddb8, 0x86ddf4, 95),
            (0x14, 1, 0xfe, 0x86de00, 0x86de38, 81),
            (0x19, 4, 0xf0, 0x86de44, 0x86de7c, 15)]):
        row = 0x1964ec8 + 32*i
        require(img[row+8:row+11] == bytes([reg, shift, mask]), "configuration row")
        branch(ptr(row+16), mapper, link=False)
        mov(cap_at, 9, cap)
    branch(ptr(0x1a34450 + 0x100), 0x86f51c, link=False)
    mov(0x86f564, 1, 0x12)
    mov(0x86f568, 2, 0x10)
    branch(0x86f56c, 0x868e08)

    # Factory IRQ acknowledgment is a separate 16-byte write at 0xd0.
    for pc in (0x869ce8, 0x869e34):
        mov(pc, 1, 0xd0)
        mov(pc + 4, 2, 16)
    branch(0x869cf8, 0x868ef0)
    branch(0x869df4, 0x232400)
    branch(0x869e40, 0x868f9c)
    # ADC acquisition is an active, IRQ-driven path absent from this driver.
    for pc in (0x870554, 0x8705fc, 0x870774):
        branch(pc, 0xe307f4)
    for pc, target in [(0x5b9e0, 0x868e08), (0x5ba30, 0x868f9c),
                       (0x5baf8, 0x22e8c8), (0x5bb38, 0x11be398),
                       (0x5bb58, 0x868ef0), (0x5bc74, 0x22e650),
                       (0x5bc90, 0x868f9c), (0x5bca4, 0x868e08)]:
        branch(pc, target)
    for idx, target in [(1, 0x5bd9c), (5, 0x5bda4), (8, 0x5bde4)]:
        require(0x5bd94 + 4*img[0x16c9c67+idx] == target, f"ADC channel {idx}")
    for pc, val in [(0x5b9d4, 0x5a), (0x5ba1c, 0x56), (0x5bb50, 0x5a),
                    (0x5bc88, 0x56), (0x5bc98, 0x5a), (0x5bda8, 0x13)]:
        mov(pc, 1, val)
    for pc, val in [(0x5bd9c, 6250), (0x5bdc8, 1900), (0x5bdd0, 2500),
                    (0x5bde4, 105)]:
        mov(pc, 9, val)
    require(word(0x5bde8) == 0x1283e7ea and word(0x5bdbc) == 0x121d1309
            and word(0x5bdc0) == 0x71005d3f, "TEMP_JC offset and IBUS range")
    mov(0x5bdec, 11, 0x51eb851f, 0x5bdf0)
    require([cstr(ptr(0x1a34410 + 8*i)) for i in [0, 3, 5]] ==
            ["VBUSDIV5", "IBUS", "TEMP_JC"], "ADC consumers")
    print("PASS: Image, 11 reads, selectors, flags, separate IRQ, watchdog and ADC paths",
          flush=True)


def section(text, start, end):
    first = text.index(start)
    return text[first:text.index(end, first)]


def check_model():
    source = POWER.read_text()
    require("__ATTR_RO_MODE(power_state, 0400)" in source, "power_state mode")
    require("power_state" not in section(source, "static struct attribute *mt6360_diag_attrs",
                                         "static const struct attribute_group mt6360_diag_group"),
            "keep original attribute group independent")
    registers = section(source, "#define MT6360_CHG_STATUS", "#define MT6360_CHRDET_STATUS")
    original = section(source, "static ssize_t chg_state_show(",
                       "static struct device_attribute dev_attr_chg_state")
    readback = section(source, "enum mt6360_power_item {",
                       "static struct device_attribute dev_attr_power_state")
    probe = section(source, "ret = devm_device_add_group(dev, &mt6360_diag_group);",
                    "static int mt6360_pmu_chg_remove(")
    require(readback.count("mt6360_pmu_reg_read(") == 1, "read transport")
    require(all(tok not in readback for tok in ("update_bits", "reg_write", "_irq",
                                                "reg_block", "CHG_CTRL1", "USB_CTRL1")),
            "unexpected control or IRQ access")
    tests = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

#ifdef NDEBUG
#error Tests require assertions
#endif
typedef uint8_t u8;
struct device { void *data; };
struct device_attribute;
struct mt6360_bc12 { void *pmu; int lock, removing, detected; };
#define dev_get_drvdata(d) ((d)->data)
#define scnprintf snprintf
#define READ_ONCE(v) (v)
#define BIT(n) (1U << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define PAGE_SIZE 4096
#define mutex_lock(p) assert(mutex_trylock(p))
#define mutex_unlock(p) do { assert(*(p)); *(p) = 0; } while (0)
#define dev_warn(d, ...) ((void)(d))

static int mutex_trylock(int *lock)
{
    if (*lock) return 0;
    *lock = 1;
    return 1;
}

static const unsigned int allowed[] =
    {0x12, 0x13, 0x14, 0x16, 0x17, 0x19, 0x1c, 0x4a, 0xe0, 0xe1, 0xe3};
static u8 regs[256];
static unsigned int seen, fail, transition, old;
#define CONFIG_BL8000_POWER 1
static unsigned int bounce;
static int epoch = 1;
static int bl8000_input_epoch(void *unused) { return epoch; }
static int mt6360_pmu_reg_read(void *owner, u8 reg)
{
    struct mt6360_bc12 *bc = owner;
    assert(bc->lock && !bc->removing);
    assert(old ? (!seen && reg == 0x4a) :
                 (seen < ARRAY_SIZE(allowed) && reg == allowed[seen]));
    seen++;
    if (transition == seen) bc->detected = !bc->detected;
    if (bounce == seen) ++epoch;
    return fail == seen ? -EIO : regs[reg];
}
static const int mt6360_diag_group = 1, mt6360_power_group = 2;
static int groups, refuse;

static int devm_device_add_group(struct device *d, const int *group)
{
    assert(d && *group == ++groups);
    return refuse == groups ? -ENOMEM : 0;
}
static int add(struct device *dev) {
    int ret;
""" + probe + registers + original + readback + r"""
static void expected(char *buf)
{
    static const char *names[] = {"ready", "progress", "done", "fault"};
    int code = regs[0x4a] / 64;
    int a = 100000 + (regs[0x13] / 4) * 50000;
    int i = 100000 + (regs[0x17] / 4) * 100000;
    int v = 3900000 + (regs[0x14] / 2) * 10000;
    int m = 3900000 + (regs[0x16] / 2) * 100000;
    int e = 100000 + (regs[0x19] / 16) * 50000;
    char is[16], vs[16], ms[16];
    snprintf(is, sizeof(is), "%d", i);
    snprintf(vs, sizeof(vs), "%d", v);
    snprintf(ms, sizeof(ms), "%d", m);
    snprintf(buf, PAGE_SIZE,
             "state=%s code=%d charge_enable=%d termination_enable=%d "
             "safety_timer_enable=%d thermal_regulation=%d mivr_active=%d "
             "vbus_overvoltage=%d timer_flag=%d ichg_set_ua=%s aicr_set_ua=%d "
             "mivr_set_uv=%s cv_set_uv=%s ieoc_set_ua=%d\n",
             names[code], code, regs[0x12] % 2, (regs[0x12] / 16) % 2,
             (regs[0x1c] / 2) % 2, (regs[0xe0] / 16) % 2, (regs[0xe0] / 64) % 2,
             regs[0xe1] / 128, (regs[0xe3] / 8) % 2,
             i <= 5000000 ? is : "na", a, m <= 13400000 ? ms : "na",
             v <= 4710000 ? vs : "na", e);
}

int main(void)
{
    char got[PAGE_SIZE], want[PAGE_SIZE], prior[PAGE_SIZE];
    unsigned int j, k;
    struct mt6360_bc12 bc = {0};
    struct device d = {NULL};
    bc.pmu = &bc;
    assert(power_state_show(&d, NULL, got) == -ENODEV);
    d.data = &bc;
    bc.removing = 1;
    assert(power_state_show(&d, NULL, got) == -ENODEV && !bc.lock && !seen);
    bc.removing = 0;
    bc.lock = 1;
    assert(power_state_show(&d, NULL, got) == -EBUSY && bc.lock && !seen);
    bc.lock = 0;
    for (refuse = 0; refuse <= 2; refuse++) {
        groups = 0;
        assert(!add(&d) && groups == 2);
    }
    for (k = 1; k <= ARRAY_SIZE(allowed); k++) {
        seen = 0;
        fail = k;
        got[0] = '?';
        assert(power_state_show(&d, NULL, got) == -EIO && !bc.lock);
        assert(seen == k && got[0] == '?');
        seen = fail = 0;
        transition = k;
        assert(power_state_show(&d, NULL, got) == -EAGAIN && !bc.lock);
        assert(seen == k && got[0] == '?');
        transition = 0;
        seen = 0;
        bounce = k;
        assert(power_state_show(&d, NULL, got) == -EAGAIN && !bc.lock);
        assert(seen == k && got[0] == '?');
        bounce = 0;
    }
    /* Synthesize the DT selector values without assuming live hardware state. */
    regs[0x12] = 0x11;
    regs[0x13] = 0x20;
    regs[0x14] = 0x6e;
    regs[0x16] = 0x0a;
    regs[0x17] = 0x4c;
    regs[0x19] = 0x70;
    regs[0x1c] = 0x82;
    regs[0x4a] = 0x40;
    seen = 0;
    assert(power_state_show(&d, NULL, got) > 0);
    assert(!strcmp(got, "state=progress code=1 charge_enable=1 termination_enable=1 "
                  "safety_timer_enable=1 thermal_regulation=0 mivr_active=0 "
                  "vbus_overvoltage=0 timer_flag=0 ichg_set_ua=2000000 aicr_set_ua=500000 "
                  "mivr_set_uv=4400000 cv_set_uv=4450000 ieoc_set_ua=450000\n"));
    for (j = 0; j < ARRAY_SIZE(allowed); j++)
        for (k = 0; k < 256; k++) {
            regs[allowed[j]] = k;
            seen = 0;
            expected(want);
            assert(power_state_show(&d, NULL, got) == (ssize_t)strlen(want));
            assert(!strcmp(got, want) && seen == ARRAY_SIZE(allowed));
            assert(!bc.lock);
            old = 1;
            seen = 0;
            assert(chg_state_show(&d, NULL, prior) > 0 && seen == 1);
            assert(!strncmp(got, prior, (size_t)(strstr(prior, " raw=") - prior)));
            old = 0;
        }
    puts("PASS: 2816 MT6360 vectors, 11 fault and transition sites, removal, "
         "contention, independent groups and previous status ABI");
    return 0;
}
"""
    with tempfile.TemporaryDirectory(prefix="bl8000-charger-") as folder:
        src = Path(folder) / "host.c"
        src.write_text(tests)
        exe = Path(folder) / "model"
        cc = shlex.split(os.environ.get("HOSTCC", "cc"))
        flags = shlex.split(os.environ.get("HOSTCFLAGS", "-O2"))
        subprocess.run(cc + flags + ["-std=gnu89", "-Wall", "-Werror",
                       str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", nargs="?", type=Path)
    args = parser.parse_args()
    if args.image:
        verify_image(args.image)
    check_model()
