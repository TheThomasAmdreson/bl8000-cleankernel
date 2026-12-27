#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the actual idle status reader on host-only, read-only MMIO fixtures."""
from pathlib import Path
import os
import re
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[5]
source = (root / "drivers/video/fbdev/bl8000-ovl.c").read_text()


def section(start, end):
    return source[source.index(start):source.index(end, source.index(start))]


probe = section("#define IDLE_INFRA_BASE", "static struct regmap *__init mmsys_regmap(")
probe += source[source.index("int bl8000_rate_planes_check("):]
# The pre-existing frame handoff has stores. The observer must have none.
assert not re.search(r"\b(?:write[bwlq]|iowrite\w+|writel_relaxed|regmap_write|"
                     r"regmap_update_bits|memcpy_toio|memset_io|frame_end|retire_aux)\s*\(", probe)
assert source.count("c->first_frame = true;") == 1
assert "idle_register(c, dir, video, v);" in source

dcm = (root / "drivers/soc/mediatek/mt6877-dcm/dcm.c").read_text()
dcm_probe = (root / "include/linux/soc/mediatek/mt6877-dcm.h").read_text()
dcm_probe += dcm[dcm.index("enum dcm_bank {"):dcm.index("#define ARMCORE_DCM")]
dcm_probe += dcm[dcm.index("enum emi_boot_state {"):dcm.index("static void __init dcm_sync_hw_state(")]
assert dcm_probe.count("readl_relaxed(") == 1
assert not re.search(r"\b(?:write[bwlq]|iowrite\w+|writel_relaxed|regmap_write|"
                     r"regmap_update_bits|memcpy_toio|memset_io)\s*\(", dcm_probe)

code = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#define U32_MAX UINT32_MAX
#ifndef ENOLINK
#define ENOLINK 67
#endif
#define BIT(n) (1U << (n))
#define GENMASK(h,l) ((UINT32_MAX >> (31 - (h))) & (UINT32_MAX << (l)))
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define IS_ERR_OR_NULL(x) (!(x))
#define SZ_4K 4096
#define PAGE_SIZE 4096
#define BL_HEIGHT 2460U
#define BL_WIDTH 1080U
#define BL_PITCH 4352U
#define BL_FRAME 0xa3a000U
#define __iomem
#define __init
#define __ro_after_init
#define __initconst
#define READ_ONCE(v) (v)
#define WRITE_ONCE(v,x) ((v) = (x))
#define pr_debug(...) ((void)0)
#define CONFIG_MTK_MT6877_DCM 1
typedef uint64_t phys_addr_t;
static u32 readl_relaxed(void *addr);
''' + dcm_probe + r'''
#define DEFINE_MUTEX(n) int n
#define mutex_lock(p) do { assert(!*(p)); *(p) = 1; } while (0)
#define mutex_unlock(p) do { assert(*(p)); *(p) = 0; } while (0)
#define lockdep_assert_held(p) assert(*(p))
#define scnprintf snprintf
#define pr_warn(...) ((void)0)
#define pr_info(...) ((void)0)
#define __ATTR_RO(name) { .attr = 0 }
#define readl_poll_timeout(p, v, ok, delay, timeout) \
    ({ int rc = -ETIMEDOUT; \
       for (unsigned j = 0; j < (timeout)/(delay); ++j) { \
        (v) = readl(p); if (ok) { rc = 0; break; } \
       } rc; })

enum { CLK_MM_DISP_OVL0, CLK_MM_DISP_OVL0_2L, CLK_MM_APB_BUS,
       CLK_MM_DISP_MUTEX0, CLK_MM_SMI_IOMMU,
       CLK_MM_SMI_INFRA, CLK_MM_SMI_COMMON, CLK_MM_SMI_GALS, N_GATES };
struct clk { bool enabled; };
struct regmap { u32 routing, f4, f8; };
struct resource { u32 start, size; };
struct device_node { bool available; };
struct kobject { int unused; };
struct kobj_attribute { int attr; };
struct bl8000_panel_mode { u32 hactive, vactive, vsa, vbp, vfp, hz; };
struct bl8000_video {
    const struct bl8000_panel_mode *timing;
    bool confirmed;
    void *rdma;
};
struct bl8000_layout { u32 base, fps100; };
static struct regmap syscon;
static struct device_node node;
static struct resource resource;
static struct clk gate, *gates[N_GATES];
static struct kobject directory;
static bool no_node, no_resource, busy, fail_map, held, mapped, fail_file;
static bool stopped, lost_power, changed, no_power;
static int map_reads, data_reads, route_reads, fault_register;
static u32 main_regs[1024], aux_regs[1024], rdma_regs[1024], infra_regs[2];

#define __clk_is_enabled(c) ((c)->enabled)
static int bl8000_display_clocked(void)
{
    return no_power || (lost_power && route_reads) ? -EHOSTDOWN : 0;
}
static u32 readl(void *p);
static int regmap_read(struct regmap *map, int reg, u32 *out);
static struct device_node *of_find_compatible_node(void *prev, void *name, const char *type)
{
    assert(!prev && !name && !strcmp(type, "mediatek,infracfg_ao_mem"));
    return no_node ? NULL : &node;
}
#define of_device_is_available(n) ((n)->available)
#define of_node_put(n) ((void)(n))
#define resource_size(r) ((r)->size)
static int of_address_to_resource(struct device_node *np, int n, struct resource *r)
{
    assert(np == &node && !n);
    *r = resource;
    return no_resource ? -EINVAL : 0;
}
static bool request_mem_region(u32 base, u32 size, const char *name)
{
    assert(base == 0x10002178 && size == 8 && name && !held);
    return held = !busy;
}
static void *ioremap(u32 base, u32 size)
{
    assert(base == 0x10002178 && size == 8 && held && !mapped);
    mapped = !fail_map;
    return mapped ? infra_regs : NULL;
}
static void iounmap(void *p)
{
    assert(p == infra_regs && mapped);
    mapped = false;
}
static void release_mem_region(u32 base, u32 size)
{
    assert(base == 0x10002178 && size == 8 && held && !mapped);
    held = false;
}
static int sysfs_create_file(struct kobject *dir, int *attr)
{
    assert(dir == &directory && attr);
    return fail_file ? -EIO : 0;
}
''' + section("#define MMSYS_BASE", "static int __init parse_keep_overlay(") + \
    section("static bool overlay_clocks(", "static bool can_retire(") + \
    section("static bool same_route(", "\n}\n") + "\n}\n" + probe + r'''

static int regmap_read(struct regmap *map, int reg, u32 *out)
{
    assert(plane_lock && map == &syscon && !no_power);
    if (reg == fault_register)
        return -EIO;
    if (reg == MMSYS_OVL) {
        ++route_reads;
        *out = changed && route_reads == 2 ? 0x04 : map->routing;
    } else {
        assert(reg == 0xf4 || reg == 0xf8);
        ++data_reads;
        *out = reg == 0xf4 ? map->f4 : map->f8;
    }
    return 0;
}

static u32 readl(void *p)
{
    assert(plane_lock && !no_power);
    if (p == &infra_regs[0] || p == &infra_regs[1]) {
        assert(held && mapped && comp.infra == infra_regs);
        ++map_reads;
    }
    if (p == &rdma_regs[RDMA_OUT_Y / 4] && !stopped)
        rdma_regs[RDMA_OUT_Y / 4] = (rdma_regs[RDMA_OUT_Y / 4] + 1) % BL_HEIGHT;
    if (p == &rdma_regs[0xa8 / 4])
        ++data_reads;
    return *(u32 *)p;
}

static struct bl8000_panel_mode mode;
static struct bl8000_video video;
static void reset(void)
{
    assert(!plane_lock);
    no_node = no_resource = busy = fail_map = held = mapped = fail_file = false;
    stopped = lost_power = changed = no_power = false;
    route_reads = data_reads = map_reads = fault_register = 0;
    memset(main_regs, 0, sizeof(main_regs));
    memset(aux_regs, 0, sizeof(aux_regs));
    memset(rdma_regs, 0, sizeof(rdma_regs));
    mode = (struct bl8000_panel_mode){BL_WIDTH, BL_HEIGHT, 2, 38, 40, 120};
    video = (struct bl8000_video){ &mode, true, rdma_regs };
    syscon = (struct regmap){ .routing = 9, .f4 = 0xa1001100, .f8 = 0x81040002 };
    node.available = true;
    resource = (struct resource){0x10002000, 4096};
    infra_regs[0] = 0xc8000000;
    infra_regs[1] = 0x80000001;
    gate.enabled = true;
    for (unsigned i = 0; i < N_GATES; i++)
        gates[i] = &gate;
    keep_overlay = false;
    comp = (struct bl8000_compositor){
        .main = main_regs, .aux = aux_regs, .rdma = rdma_regs,
        .base = 0x7d150000U, .gates = gates, .mmsys = &syscon,
        .slots = 1, .moving = true, .sampled = true, .layers = 2,
        .retired = true, .written = true, .first_frame = true,
    };
    main_regs[OVL_EN / 4] = aux_regs[OVL_EN / 4] = 1;
    main_regs[OVL_ROI / 4] = aux_regs[OVL_ROI / 4] = LK_SIZE;
    main_regs[OVL_PATH / 4] = 0x7000001;
    aux_regs[OVL_PATH / 4] = 0x7000005;
    main_regs[OVL_SRC / 4] = 1;
    aux_regs[OVL_SRC / 4] = 2;
    u32 *aux = aux_regs + 8;
    main_regs[OVL_CONFIG / 4] = aux[OVL_CONFIG / 4] = 0x21ff;
    main_regs[OVL_PITCH_MSB / 4] = aux[OVL_PITCH_MSB / 4] = BIT(20);
    main_regs[OVL_PITCH / 4] = 4352;
    aux[OVL_PITCH / 4] = 4320;
    main_regs[OVL_ADDR / 4] = comp.base;
    aux[OVL_ADDR / 4] = comp.base + BL_FRAME;
    main_regs[OVL_SIZE / 4] = aux[OVL_SIZE / 4] = LK_SIZE;
    main_regs[OVL_DMA / 4] = aux[OVL_DMA / 4] = 1;
    rdma_regs[RDMA_CTRL / 4] = 0x101;
    rdma_regs[RDMA_IEN / 4] = 0x1e;
    rdma_regs[RDMA_W / 4] = 1080;
    rdma_regs[RDMA_H / 4] = 2460;
    rdma_regs[RDMA_IRQ / 4] = 0x67;
    rdma_regs[0x1a8 / 4] = BIT(29);
    rdma_regs[0x044 / 4] = 0x108;
    for (unsigned i = 0; i < IDLE_GOLDEN_COUNT; ++i)
        rdma_regs[idle_offsets[i] / 4] = idle_lk60[i];
    mutex_lock(&plane_lock);
    assert(!read_route(&comp, &comp.boot));
    mutex_unlock(&plane_lock);
    assert(known_layers(&comp.boot, comp.base) == 2);
    aux_regs[OVL_SRC / 4] = 0;
    route_reads = 0;
}

static const char *sample(void)
{
    static char line[PAGE_SIZE];
    int n = idle_show(NULL, NULL, line);
    assert(n > 0 && n < 900 && n == (int)strlen(line));
    assert(strchr(line, '\n') == line + n - 1);
    assert(!strstr(line, "7d150000") && !strstr(line, "7db8a000"));
    assert(!plane_lock);
    return line;
}

static void denied(bool no_io)
{
    const char *out = sample();

    assert(strstr(out, "eligible=0 sample=none"));
    assert(!strstr(out, "eligible=1") && !strstr(out, "hz=120"));
    if (no_io)
        assert(!route_reads && !map_reads && !data_reads);
}

static void test_vectors(void)
{
    reset();
    idle_register(&comp, &directory, &video, &mode);
    assert(held && mapped && comp.idle_120);
    const char *out = sample();

    assert(strstr(out, "eligible=1 sample=ok err=0 hz=120"));
    assert(strstr(out, "sodi=match") && strstr(out, "infra=match"));
    assert(strstr(out, "golden=lk60"));
    assert(strstr(out, "infra_dcm_boot=unknown"));
    assert(strstr(out, "gmc=83cb03a6,83a6035b,100 fifo=88c00000 low=108"));
    assert(strstr(out, "threshold=8bf0416,3a703a6"));
    assert(strstr(out, "irq=67,0,0"));
    assert(map_reads == 2 && route_reads == 3 && data_reads == 3);
    for (unsigned i = 0; i < IDLE_GOLDEN_COUNT; ++i)
        rdma_regs[idle_offsets[i] / 4] = idle_image120[i];
    assert(strstr(sample(), "golden=mixed"));
    rdma_regs[0x01c / 4] = 2214;
    assert(strstr(sample(), "golden=image120"));
    rdma_regs[0x1a8 / 4] = 0;
    assert(strstr(sample(), "golden=mixed"));
    rdma_regs[0x1a8 / 4] = BIT(29);
    for (unsigned i = 0; i < IDLE_GOLDEN_COUNT; ++i) {
        rdma_regs[idle_offsets[i] / 4] ^= 1;
        assert(strstr(sample(), "golden=mixed"));
        rdma_regs[idle_offsets[i] / 4] ^= 1;
    }
    syscon.f4 ^= BIT(9);
    assert(strstr(sample(), "sodi=different"));
    syscon.f4 ^= BIT(9);
    syscon.f8 ^= BIT(18);
    assert(strstr(sample(), "sodi=different"));
    infra_regs[1] ^= BIT(13);
    assert(strstr(sample(), "infra=different"));
    infra_regs[0] = U32_MAX;
    assert(strstr(sample(), "infra=unavailable"));
    assert(strstr(sample(), "infra_178_17c=-"));
    assert(strstr(sample(), "infra_invalid=1 infra_cause=all_ones"));
    infra_regs[1] = U32_MAX;
    assert(strstr(sample(), "infra_invalid=3 infra_cause=all_ones"));
    infra_regs[0] = 0;
    assert(strstr(sample(), "infra_invalid=2 infra_cause=all_ones"));
    assert(rdma_regs[RDMA_IRQ / 4] == 0x67 && !aux_regs[OVL_SRC / 4]);
    reset();
    comp.layers = 1;
    comp.boot.aux.src = 0;
    comp.retired = comp.written = false;
    idle_register(&comp, &directory, &video, &mode);
    assert(strstr(sample(), "eligible=1"));
}

static void test_rejections(void)
{
    for (int i = 0; i < 15; ++i) {
        reset();
        idle_register(&comp, &directory, &video, &mode);
        switch (i) {
        case 0: keep_overlay = true; break;
        case 1: comp.error = -EIO; break;
        case 2: comp.slots = BOTH_SLOTS; break;
        case 3: comp.pending = true; break;
        case 4: comp.moving = false; break;
        case 5: comp.first_frame = false; break;
        case 6: comp.retired = false; break;
        case 7: comp.written = false; break;
        case 8: comp.sampled = false; break;
        case 9: comp.rdma = NULL; break;
        case 10: comp.mmsys = NULL; break;
        case 11: comp.aux = NULL; break;
        case 12: comp.gates = NULL; break;
        case 13: no_power = true; break;
        case 14: gates[CLK_MM_DISP_OVL0] = NULL; break;
        }
        denied(true);
    }
    for (int i = 0; i < 9; ++i) {
        reset();
        switch (i) {
        case 0: keep_overlay = true; break;
        case 1: video.confirmed = false; break;
        case 2: mode.hz = 90; break;
        case 3: mode.vfp = 0; break;
        case 4: mode.vbp = 0; break;
        case 5: mode.vsa = 1; break;
        case 6: mode.hactive = 720; break;
        case 7: mode.vactive = 1920; break;
        case 8: video.timing = NULL; break;
        }
        idle_register(&comp, &directory, &video, video.timing);
        assert(!held && !mapped);
        denied(true);
    }
    for (int i = 0; i < 10; ++i) {
        reset();
        idle_register(&comp, &directory, &video, &mode);
        switch (i) {
        case 0: main_regs[OVL_PITCH_MSB / 4] = 0; break;
        case 1: aux_regs[OVL_SRC / 4] = 2; break;
        case 2: main_regs[OVL_ADDR / 4] += BL_FRAME; break;
        case 3: stopped = true; break;
        case 4: changed = true; break;
        case 5: lost_power = true; break;
        case 6: fault_register = 0xf8; break;
        case 7: rdma_regs[RDMA_W / 4] = 720; break;
        case 8: rdma_regs[0x40 / 4] = U32_MAX; break;
        case 9: rdma_regs[RDMA_IRQ / 4] = U32_MAX; break;
        }
        denied(false);
        assert(!map_reads);
    }
}

static void test_infra(void)
{
    for (int i = 0; i < 7; ++i) {
        reset();
        switch (i) {
        case 0: no_node = true; break;
        case 1: node.available = false; break;
        case 2: no_resource = true; break;
        case 3: resource.start += 0x1000; break;
        case 4: resource.size -= 1; break;
        case 5: busy = true; break;
        case 6: fail_map = true; break;
        }
        idle_register(&comp, &directory, &video, &mode);
        assert(!held && !mapped && comp.infra_error);
        const char *s = sample();
        assert(strstr(s, "eligible=1 sample=partial") && strstr(s, "infra=unavailable"));
        assert(strstr(s, "infra_178_17c=-") && !map_reads && strstr(s, "golden=lk60"));
    }
    reset();
    fail_file = true;
    idle_register(&comp, &directory, &video, &mode);
    assert(!held && !mapped && !comp.infra);
}

static void test_refresh_guard(void)
{
    reset();
    idle_register(&comp, &directory, &video, &mode);
    /* The observed LK handoff includes a line threshold of 0xf0. */
    assert(bl8000_rate_planes_begin(120) == -ESTALE && !plane_lock);
    rdma_regs[0x1c / 4] = 0xf0;
    assert(bl8000_rate_planes_begin(60) == -ESTALE && !plane_lock);
    assert(!bl8000_rate_planes_begin(120) && plane_lock);
    assert(!bl8000_rate_planes_check());
    bl8000_rate_planes_end(90);
    assert(!plane_lock && strstr(sample(), "err=0 hz=90"));
    assert(!bl8000_rate_planes_begin(90));
    bl8000_rate_planes_end(60);
    assert(!plane_lock && strstr(sample(), "err=0 hz=60"));
    for (unsigned flags = 0; flags < 4; ++flags) {
        rdma_regs[RDMA_IRQ / 4] = (flags << 3) | 0x67;
        const char *s = sample();
        assert(strstr(s, flags & 1 ? "rdma_abnormal=1" : "rdma_abnormal=0"));
        assert(strstr(s, flags & 2 ? "rdma_uf=1" : "rdma_uf=0"));
        assert(rdma_regs[RDMA_IRQ / 4] == ((flags << 3) | 0x67));
    }
    for (unsigned i = 0; i < IDLE_GOLDEN_COUNT; ++i) {
        rdma_regs[idle_offsets[i] / 4] ^= 1;
        assert(bl8000_rate_planes_begin(60) == -ESTALE && !plane_lock);
        rdma_regs[idle_offsets[i] / 4] ^= 1;
    }
    for (unsigned i = 0; i < IDLE_GOLDEN_COUNT; ++i)
        rdma_regs[idle_offsets[i] / 4] = idle_image120[i];
    rdma_regs[0x1c / 4] = 2214;
    assert(!bl8000_rate_planes_begin(60));
    main_regs[OVL_ADDR / 4] ^= 1;
    assert(bl8000_rate_planes_check() == -ESTALE);
    main_regs[OVL_ADDR / 4] ^= 1;
    bl8000_rate_planes_end(0);
    denied(false);
    assert(bl8000_rate_planes_begin(120) == -ESTALE && !plane_lock);
}

/* Reuse the production DCM pass on host arrays. The LCD observation
 * itself may read exactly its original pair, never these extra words.
 */
static u32 boot_regs[NR_BANKS][0x5000 / sizeof(u32)];
static unsigned int boot_reads;

static u32 readl_relaxed(void *addr)
{
    const struct dcm_reg *r;
    assert(boot_reads < ARRAY_SIZE(dump_regs));
    r = &dump_regs[boot_reads++];
    assert(r->bank < NR_BANKS && r->offset < dcm_banks[r->bank].size);
    assert(addr == &boot_regs[r->bank][r->offset / sizeof(u32)]);
    return *(u32 *)addr;
}

static void test_dcm_boot(void)
{
    static const struct {
        u32 cfg0, cfg1, cfg3;
        const char *result;
    } cases[] = {
        { 0x7f, 0x40388000, 0xff, "reference" },
        { 0xff, 0x40388000, 0xff, "reference" },
        { 0x7e, 0x40388000, 0xff, "other" },
        { 0x7f, 0x40388001, 0xff, "other" },
        { 0x7f, 0x40388000, 0x1ff, "other" },
        { U32_MAX, 0x40388000, 0xff, "partial" },
        { 0x7f, U32_MAX, U32_MAX, "partial" },
        { U32_MAX, U32_MAX, U32_MAX, "all_ones" },
        { 0, 0, 0, "all_zero" },
    };
    struct emi_boot_sample incomplete = { 0 };
    void *bases[NR_BANKS];

    assert(!strcmp(mt6877_dcm_emi_boot(), "unknown"));
    assert(ARRAY_SIZE(dump_regs) == 20);
    assert(dcm_banks[INFRA_MEM].start == 0x10002000 &&
           dcm_banks[INFRA_MEM].size == 0x1000);
    for (unsigned int i = 0; i < NR_BANKS; i++)
        bases[i] = boot_regs[i];
    emi_boot_record(&incomplete, 0x28, 0x7f);
    emi_boot_record(&incomplete, 0x2c, 0x40388000);
    assert(emi_boot_classify(&incomplete) == EMI_BOOT_UNKNOWN);
    emi_boot_record(&incomplete, 0x2c, 0x40388000);
    emi_boot_record(&incomplete, 0x34, 0xff);
    assert(emi_boot_classify(&incomplete) == EMI_BOOT_UNKNOWN);

    for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
        const char *out;
        char marker[64];

        reset();
        idle_register(&comp, &directory, &video, &mode);
        boot_reads = 0;
        boot_regs[INFRA_MEM][0x28 / 4] = cases[i].cfg0;
        boot_regs[INFRA_MEM][0x2c / 4] = cases[i].cfg1;
        boot_regs[INFRA_MEM][0x34 / 4] = cases[i].cfg3;
        dcm_dump_regs(bases);
        assert(boot_reads == 20 && !strcmp(mt6877_dcm_emi_boot(), cases[i].result));
        snprintf(marker, sizeof(marker), "infra_dcm_boot=%s\n", cases[i].result);
        /* Values in the discarded boot mapping cannot affect a live read. */
        memset(boot_regs, 0, sizeof(boot_regs));
        syscon.f4 = 0xf000;
        syscon.f8 = 0x3ffc0000;
        infra_regs[0] = infra_regs[1] = U32_MAX;
        out = sample();
        assert(strstr(out, "eligible=1 sample=partial err=0 hz=120 "));
        assert(strstr(out, "infra=unavailable infra_err=-5 infra_178_17c=- "));
        assert(strstr(out, "infra_invalid=3 infra_cause=all_ones "));
        assert(strstr(out, "sodi=different") && strstr(out, "golden=lk60"));
        assert(strstr(out, marker) && boot_reads == 20 && map_reads == 2);

        infra_regs[0] = infra_regs[1] = 0;
        out = sample();
        assert(strstr(out, "sample=ok") && strstr(out, "infra=match"));
        assert(strstr(out, marker) && boot_reads == 20 && map_reads == 4);
    }
}

int main(void)
{
    test_vectors();
    test_rejections();
    test_infra();
    test_refresh_guard();
    test_dcm_boot();
    puts("BL8000 idle: read-only register vectors, live gate, stale samples, map failures passed.");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'idle-registers'
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Wformat=2", "-Werror",
                    "-x", "c", "-", "-o", str(exe)], text=True, input=code, check=True)
    subprocess.run([exe], check=True)
