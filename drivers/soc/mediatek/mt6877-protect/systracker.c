// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 BUS_DBG v2. Image +0xa22700..+0xa22adc, +0xa22aec,
 * +0xa22e9c and +0x1bf10c0. Take the pre-reset snapshot before
 * setting either of the two timers. No watchpoint or test interface.
 */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

#define BUS_ENTRY_COUNT		8
#define BUS_CTRL_OFFSET		0x2fc
#define BUS_TIMEOUT_SCALE	16625U
#define BUS_LAST_TIMEOUT	0x00300300
#define BUS_CTRL_ENABLE		0x6007

struct bus_history {
	u32 control;
	u32 infra;
	u32 rd[BUS_ENTRY_COUNT];
	u32 rd_hi[BUS_ENTRY_COUNT];
	u32 rd_id[BUS_ENTRY_COUNT];
	u32 wr[BUS_ENTRY_COUNT];
	u32 wr_hi[BUS_ENTRY_COUNT];
	u32 wr_id[BUS_ENTRY_COUNT];
	u32 last[3];
};

struct mt6877_tracker {
	void __iomem *bus;
	void __iomem *infra_ctrl;
	struct bus_history previous;
};

static void systracker_snapshot(struct mt6877_tracker *t)
{
	struct bus_history *h = &t->previous;
	unsigned int i;

	h->control = readl(t->bus);
	h->infra = readl(t->infra_ctrl);
	for (i = 0; i < BUS_ENTRY_COUNT; i++) {
		h->rd[i] = readl(t->bus + 0x100 + 8 * i);
		h->rd_hi[i] = readl(t->bus + 0x104 + 8 * i);
		h->rd_id[i] = readl(t->bus + 0x180 + 4 * i);
		h->wr[i] = readl(t->bus + 0x200 + 8 * i);
		h->wr_hi[i] = readl(t->bus + 0x204 + 8 * i);
		h->wr_id[i] = readl(t->bus + 0x280 + 4 * i);
	}
	h->last[0] = readl(t->bus + 0x2d8);
	h->last[1] = readl(t->bus + 0x2dc);
	h->last[2] = readl(t->bus + 0x020);
}

static void systracker_enable_default(struct mt6877_tracker *t)
{
	/* track_config +0x14 and +0x18 are 100 and 2000 at probe. */
	writel(100 * BUS_TIMEOUT_SCALE, t->bus + 4);
	writel(2000 * BUS_TIMEOUT_SCALE, t->bus + 8);
	writel(BUS_CTRL_ENABLE, t->infra_ctrl);
	mb();
}

static int systracker_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6877_tracker *t;
	struct resource *bus, *infra;
	void __iomem *cfg;
	u32 offset;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	bus = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	infra = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (!bus || !infra || bus->start != 0x10208000 ||
	    infra->start != 0x10001000 ||
	    of_property_read_u32(dev->of_node, "mediatek,bus_dbg_con_offset",
				 &offset) || offset != BUS_CTRL_OFFSET ||
	    resource_size(bus) < 0x2e0 || resource_size(infra) < offset + 4)
		return -EINVAL;
	t = devm_kzalloc(dev, sizeof(*t), GFP_KERNEL);
	if (!t)
		return -ENOMEM;
	/* The second range is also the parent of the INFRACFG clocks. */
	t->bus = devm_ioremap(dev, bus->start, resource_size(bus));
	cfg = devm_ioremap(dev, infra->start, resource_size(infra));
	if (!t->bus || !cfg)
		return -ENOMEM;
	t->infra_ctrl = cfg + offset;
	platform_set_drvdata(pdev, t);

	systracker_snapshot(t);
	if (t->previous.control & BUS_LAST_TIMEOUT)
		dev_warn(dev, "latched bus timeout before tracker initialization\n");
	/* +0xa229a0..+0xa22a18: three ordered read/modify/write cycles. */
	writel(readl(t->bus) | BIT(16), t->bus);
	writel(readl(t->bus) | BIT(7), t->bus);
	writel(readl(t->bus) | BIT(23), t->bus);
	mb();
	systracker_enable_default(t);
	return 0;
}

static int __maybe_unused systracker_resume(struct device *dev)
{
	systracker_enable_default(dev_get_drvdata(dev));
	return 0;
}

static SIMPLE_DEV_PM_OPS(systracker_pm, NULL, systracker_resume);

static const struct of_device_id systracker_match[] = {
	{ .compatible = "mediatek,bus_dbg-v2" },
	{ }
};

static struct platform_driver systracker_driver = {
	.probe = systracker_probe,
	.driver = {
		.name = "mt6877-systracker",
		.of_match_table = systracker_match,
		.pm = &systracker_pm,
		.suppress_bind_attrs = true,
	},
};

static int __init systracker_init(void)
{
	return platform_driver_register(&systracker_driver);
}
arch_initcall_sync(systracker_init);
