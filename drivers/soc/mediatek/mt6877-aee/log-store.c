// SPDX-License-Identifier: GPL-2.0
/*
 * LK +0x336ae..+0x336e6. Image +0x1bf5290 and +0xb284b8.
 * Only the validated SRAM record and optional boot-phase nibble are used.
 */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/of_platform.h>
#include <linux/printk.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <asm/unaligned.h>

#define LOG_STORE_ADDR	0x0011df00
#define LOG_STORE_SIZE	0x100

static void __iomem *sram_header;

static int __init log_store_early_init(void)
{
	struct device_node *np;
	void __iomem *base;
	const u8 *prop;
	char *buffer;
	phys_addr_t phys;
	u32 size;
	int len;
	bool match;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	np = of_find_node_by_path("/chosen");
	if (!np)
		np = of_find_node_by_path("/chosen@0");
	if (!np)
		return 0;
	prop = of_get_property(np, "log_store", &len);
	match = prop && len == 8 &&
		get_unaligned_le32(prop) == LOG_STORE_ADDR &&
		get_unaligned_le32(prop + 4) == LOG_STORE_SIZE;
	of_node_put(np);
	if (!match)
		return 0;
	base = ioremap_wc(LOG_STORE_ADDR, LOG_STORE_SIZE);
	if (!base)
		return -ENOMEM;
	if (readl(base) != 0xabcd1234 || readl(base + 0xc) != 0x5678ef90) {
		iounmap(base);
		return -EINVAL;
	}
	buffer = log_buf_addr_get();
	if (!buffer) {
		iounmap(base);
		return -ENODATA;
	}
	/* Accommodate both the linked printk buffer and a memblock allocation.
	 * LK has only 32 bits for the physical base. Never silently truncate.
	 */
	phys = __pa(buffer);
	writel(upper_32_bits(phys) ? 0 : lower_32_bits(phys), base + 0x24);
	writel(log_buf_len_get(), base + 0x28);
	writel(readl(base + 0x10) | BIT(10), base + 0x10);
	size = readl(base + 0x60);
	if (!size || size > SZ_2M)
		writel(512, base + 0x60);
	wmb();
	sram_header = base;
	return 0;
}
early_initcall(log_store_early_init);

static int __init log_store_late_init(void)
{
	struct device_node *np;
	struct platform_device *pdev;
	struct regmap *map;
	int ret = 0;

	if (!sram_header || readl(sram_header + 0x64) != 0x454e454e)
		return 0;
	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6359-pmic");
	if (!np)
		return -ENODEV;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -ENODEV;
	map = dev_get_regmap(&pdev->dev, NULL);
	if (map)
		ret = regmap_update_bits(map, 0x0a0e, GENMASK(11, 8), 3 << 8);
	else
		ret = -ENODEV;
	put_device(&pdev->dev);
	return ret;
}
late_initcall(log_store_late_init);
