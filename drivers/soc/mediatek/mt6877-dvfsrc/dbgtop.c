// SPDX-License-Identifier: GPL-2.0
/* Image +0x1bf6888, +0xb66270 and +0xb66348. */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/of_address.h>
#include <linux/soc/mediatek/mt6877-dbgtop.h>
#include <linux/spinlock.h>

#include "internal.h"

static DEFINE_RAW_SPINLOCK(dbgtop_lock);
static void __iomem *dbgtop;

static int __init mtk_dbgtop_get_base_addr(void)
{
	struct resource res;
	struct device_node *np;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	np = of_find_compatible_node(NULL, NULL, "mediatek,dbgtop");
	if (np && of_device_is_available(np) &&
	    !of_address_to_resource(np, 0, &res) &&
	    res.start == 0x1000d000 && resource_size(&res) >= 0x48)
		dbgtop = of_iomap(np, 0);
	of_node_put(np);
	return dbgtop ? 0 : -ENODEV;
}
core_initcall(mtk_dbgtop_get_base_addr);

int mtk_dbgtop_dram_reserved(bool enable)
{
	unsigned long flags;
	u32 value;

	if (!dbgtop)
		return -ENODEV;
	raw_spin_lock_irqsave(&dbgtop_lock, flags);
	value = readl(dbgtop);
	if (enable)
		value |= BIT(0);
	else
		value &= ~BIT(0);
	writel(value | 0x22000000, dbgtop);
	mb();
	readl(dbgtop);
	raw_spin_unlock_irqrestore(&dbgtop_lock, flags);
	return 0;
}

/* The board has a separate DBGTOP. Never alias missing DT to TOPRGU. */
int mtk_dbgtop_cfg_dvfsrc(void)
{
	unsigned long flags;
	u32 debug, latch;

	if (!dbgtop)
		return -ENODEV;
	raw_spin_lock_irqsave(&dbgtop_lock, flags);
	debug = readl(dbgtop + 0x34);
	latch = readl(dbgtop + 0x40);
	writel(debug | 0x55000200, dbgtop + 0x34);
	writel(latch | 0x95002000, dbgtop + 0x40);
	mb();
	readl(dbgtop + 0x34);
	readl(dbgtop + 0x40);
	raw_spin_unlock_irqrestore(&dbgtop_lock, flags);
	return 0;
}

#ifdef CONFIG_MTK_DFD_INTERNAL_DUMP
/* Image +0xb66630, +0xb66710, +0xb667f0 and +0xb668d0.
 * These are DBGTOP DFD capture controls. They do not address LVTS.
 */
static void __init dbgtop_dfd_change(u32 clear, u32 set)
{
	void __iomem *latch = dbgtop + 0x44;
	u32 value = readl(latch);

	writel((value & ~clear) | 0x95000000 | set, latch);
	mb();
	readl(latch);
}

int __init mt6877_dbgtop_enable_dfd(void)
{
	unsigned long flags;

	if (!dbgtop)
		return -ENODEV;
	raw_spin_lock_irqsave(&dbgtop_lock, flags);
	dbgtop_dfd_change(0, BIT(17));
	dbgtop_dfd_change(0, BIT(18));
	dbgtop_dfd_change(BIT(19), 0);
	dbgtop_dfd_change(GENMASK(16, 0), 0xc8);
	raw_spin_unlock_irqrestore(&dbgtop_lock, flags);
	return 0;
}
#endif
