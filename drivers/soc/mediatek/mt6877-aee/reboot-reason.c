// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 ram_console. Preloader +0x42cac and +0x42f36, LK +0x3364c,
 * Image +0x1bebcec..+0x1bec1b4 and +0x9c5bb0..+0x9c5d4c.
 */
#include <linux/console.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/spinlock.h>
#include <asm/unaligned.h>

#include "internal.h"
#include "mrdump.h"

#define RR_ADDR			0x0011d000
#define RR_SIZE			0x800
#define RR_INFO_OFF		0xec0
#define RR_INFO_LEN		0x40
#define RR_MAGIC		0x43474244
#define RR_MAGIC_EXP		0xaeedead0
#define RR_DEFAULT_OFF		0x200
#define RR_LINUX_MIN		0x30

/* Fields within the 64-byte bootloader header. */
#define RR_PL			0x04
#define RR_LAST_PL		0x08
#define RR_PL_SIZE		0x0c
#define RR_LK			0x10
#define RR_LAST_LK		0x14
#define RR_LK_SIZE		0x18
#define RR_TOTAL		0x28
#define RR_LINUX		0x2c

static void __iomem *linux_record;
static bool has_hang_slot;
#ifdef CONFIG_MTK_AEE_IPANIC
#ifdef CONFIG_MTK_DFD_INTERNAL_DUMP
static bool debug_area __initdata;

bool __init mt6877_rr_has_debug_area(void)
{
	return debug_area;
}
#endif
static bool mini_area __initdata;

bool __init mt6877_rr_has_mini_area(void)
{
	return mini_area;
}
#endif
static DEFINE_RAW_SPINLOCK(reason_lock);

static bool __init area_end(void __iomem *base, u32 field, u32 *end)
{
	u32 start = readl(base + field);
	u32 last = readl(base + field + 4);
	u32 size = readl(base + field + 8);

	if (start > RR_SIZE || size > RR_SIZE)
		return false;
	if (size && (start < 64 || !IS_ALIGNED(start, 64)))
		return false;
	size = ALIGN(size, 64);
	if (start + size != last || last + size > RR_SIZE)
		return false;
	*end = last + size;
	return true;
}

static int __init mboot_params_early_init(void)
{
	struct device_node *np;
	const u8 *prop;
	void __iomem *base, *info;
	u32 pl_end, lk_end, off;
	int len;
	bool match;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	np = of_find_node_by_path("/chosen");
	if (!np)
		np = of_find_node_by_path("/chosen@0");
	if (!np)
		return 0;
	prop = of_get_property(np, "ram_console", &len);
	/* Native little-endian LK struct, not a DT list of big-endian cells. */
	match = prop && len == 16 &&
		get_unaligned_le32(prop) == RR_ADDR &&
		get_unaligned_le32(prop + 4) == RR_SIZE &&
		get_unaligned_le32(prop + 8) == 1 &&
		get_unaligned_le32(prop + 12) == RR_INFO_OFF;
	of_node_put(np);
	if (!match) {
		pr_info("mboot: no matching BL8000 SRAM descriptor\n");
		return 0;
	}

	info = ioremap_wc(RR_ADDR + RR_INFO_OFF, RR_INFO_LEN);
	if (!info)
		return -ENOMEM;
	match = readl(info) == 0x61646472 && readl(info + 0x3c) == 0x73697a65;
#ifdef CONFIG_MTK_AEE_IPANIC
	if (match && readl(info + 0x34) == MT6877_MINI_ADDR &&
	    readl(info + 0x38) == MT6877_MINI_SIZE)
		mini_area = true;
#endif
#ifdef CONFIG_MTK_DFD_INTERNAL_DUMP
	if (match && readl(info + 4) == 0x11d800 && readl(info + 8) == 0x400)
		debug_area = true;
#endif
	iounmap(info);
	if (!match) {
		pr_warn("mboot: invalid memory descriptor, leaving SRAM intact\n");
		return 0;
	}
	base = ioremap_wc(RR_ADDR, RR_SIZE);
	if (!base)
		return -ENOMEM;
	if (readl(base) != RR_MAGIC ||
	    !area_end(base, RR_PL, &pl_end) || !area_end(base, RR_LK, &lk_end))
		goto invalid;
	if (readl(base + RR_LK_SIZE)) {
		if (readl(base + RR_LK) < pl_end)
			goto invalid;
		off = lk_end;
	} else {
		off = RR_DEFAULT_OFF;
	}
	if (off < pl_end || off > RR_SIZE - RR_LINUX_MIN)
		goto invalid;

	/* Leave any data beyond the restored fields intact. */
	writel(RR_SIZE, base + RR_TOTAL);
	writel(off, base + RR_LINUX);
	memset_io(base + off, 0, RR_LINUX_MIN);
	wmb();
	has_hang_slot = RR_SIZE - off >= 0x3b8;
	if (has_hang_slot)
		writel(0, base + off + 0x3b4);
	linux_record = base + off;
	return 0;

invalid:
	pr_warn("mboot: bad PL/LK boundaries, leaving SRAM intact\n");
	iounmap(base);
	return 0;
}
console_initcall(mboot_params_early_init);

void aee_rr_rec_fiq_step(u8 step)
{
	if (linux_record)
		writel(step, linux_record);
}

void aee_rr_rec_exp_type(u32 type)
{
	unsigned long flags;

	if (!linux_record || type > 15)
		return;
	/* Preserve the first failure, including when a second CPU panics. */
	if (!raw_spin_trylock_irqsave(&reason_lock, flags))
		return;
	if (!readl(linux_record + 4))
		writel(RR_MAGIC_EXP | type, linux_record + 4);
	raw_spin_unlock_irqrestore(&reason_lock, flags);
}

void aee_rr_rec_kick(u32 mask)
{
	if (linux_record)
		writel(mask, linux_record + 0x18);
}

void aee_rr_rec_check(u32 mask)
{
	if (linux_record)
		writel(mask, linux_record + 0x1c);
}

void aee_rr_rec_wdk_ktime(u64 ns)
{
	if (linux_record)
		writeq(ns, linux_record + 0x20);
}

void aee_rr_rec_wdk_systimer_cnt(u64 count)
{
	if (linux_record)
		writeq(count, linux_record + 0x28);
}

/* +0x9c8104..+0x9c8130. Distinct from the per-CPU mask fields. */
void aee_rr_rec_hang_detect_timeout_count(u32 count)
{
	if (linux_record && has_hang_slot)
		writel(count, linux_record + 0x3b4);
}
