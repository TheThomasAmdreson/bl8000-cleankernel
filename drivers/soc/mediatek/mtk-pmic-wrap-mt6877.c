// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 PMIF SPI master with an MT6359P slave.
 * Register offsets and handoff sequence from the BL8000 kernel Image.
 */
#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/sched/clock.h>

#define PMIF_INIT_DONE			0x000
#define PMIF_CRC_CTRL			0x04c
#define PMIF_CRC_EN			0x39c
#define PMIF_TIMER_EN			0x3e4
#define PMIF_EVENT_EN			0x450
#define PMIF_EVENT_FLG			0x458
#define PMIF_EVENT_CLR			0x45c
#define PMIF_MONITOR_CTRL		0x484
#define PMIF_MONITOR_SEL		0x4a8
#define PMIF_SWINF_ACC			0x880
#define PMIF_SWINF_WDATA		0x884
#define PMIF_SWINF_RDATA		0x894
#define PMIF_SWINF_VLDCLR		0x8a4
#define PMIF_SWINF_STA			0x8a8
#define PMIF_MPU_STA(n)			(0x950 + 0x18 * (n))

#define PMIF_STA_FSM_MASK		GENMASK(3, 1)
#define PMIF_STA_IDLE			0
#define PMIF_STA_WFVLDCLR		(6 << 1)
#define PMIF_STA_INIT_DONE		BIT(15)
#define PMIF_STA_MPU_VIO		BIT(31)
#define PMIF_ACC_WRITE			BIT(29)
#define PMIF_EVT_CRC			BIT(2)
#define PMIF_EVT_MPU			(BIT(4) | BIT(5))
#define PMIF_EVT_MONITOR		BIT(27)
#define PMIF_TIMEOUT_NS			50000000ULL

#define MT6359_DEW_LOG_EN		0x40a
#define MT6359_DEW_WRITE_TEST		0x410
#define MT6359_DEW_CRC_SWRST		0x412
#define MT6359_DEW_CRC_EN		0x414
#define MT6359_DEW_LOG_CLR		0x448

struct mt6877_wrap {
	struct device *dev;
	void __iomem *base;
	void __iomem *spi;
	struct clk *clks[4];
	struct regmap *map;
};

/* pwrap_sw_monitor_clr, Image +0x657b74 */
static void mt6877_wrap_clear_monitor(struct mt6877_wrap *wrp)
{
	u32 en = readl(wrp->base + PMIF_EVENT_EN);

	writel(0x800, wrp->base + PMIF_MONITOR_CTRL);
	if (en & PMIF_EVT_MONITOR) {
		writel(3, wrp->base + PMIF_MONITOR_SEL);
		writel(0x405, wrp->base + PMIF_MONITOR_CTRL);
	} else {
		writel(5, wrp->base + PMIF_MONITOR_CTRL);
	}
}

static int mt6877_wrap_wait(struct mt6877_wrap *wrp, u32 state)
{
	u64 start = sched_clock();
	u32 sta;

	do {
		sta = readl(wrp->base + PMIF_SWINF_STA);
		if ((sta & PMIF_STA_FSM_MASK) == state)
			return 0;
		cpu_relax();
	} while (sched_clock() - start < PMIF_TIMEOUT_NS);

	sta = readl(wrp->base + PMIF_SWINF_STA);
	if ((sta & PMIF_STA_FSM_MASK) == state)
		return 0;
	if (sta & PMIF_STA_MPU_VIO)
		return -EACCES;

	mt6877_wrap_clear_monitor(wrp);
	dev_err_ratelimited(wrp->dev, "PMIF timeout, SWINF_STA=%#x\n", sta);
	return -ETIMEDOUT;
}

static int mt6877_wrap_idle(struct mt6877_wrap *wrp)
{
	int ret = mt6877_wrap_wait(wrp, PMIF_STA_IDLE);
	u32 sta;

	if (ret) {
		sta = readl(wrp->base + PMIF_SWINF_STA);
		if ((sta & PMIF_STA_FSM_MASK) == PMIF_STA_WFVLDCLR)
			writel(1, wrp->base + PMIF_SWINF_VLDCLR);
	}
	return ret;
}

/* The MT6877 SWINF takes the unshifted, even PMIC byte address. */
static int mt6877_wrap_read(void *context, unsigned int reg, unsigned int *val)
{
	struct mt6877_wrap *wrp = context;
	int ret;

	ret = mt6877_wrap_idle(wrp);
	if (ret)
		return ret;

	writel(reg, wrp->base + PMIF_SWINF_ACC);
	ret = mt6877_wrap_wait(wrp, PMIF_STA_WFVLDCLR);
	if (ret)
		return ret;

	*val = readl(wrp->base + PMIF_SWINF_RDATA) & 0xffff;
	writel(1, wrp->base + PMIF_SWINF_VLDCLR);
	return 0;
}

static int mt6877_wrap_write(void *context, unsigned int reg, unsigned int val)
{
	struct mt6877_wrap *wrp = context;
	int ret;

	ret = mt6877_wrap_idle(wrp);
	if (ret)
		return ret;

	writel(val, wrp->base + PMIF_SWINF_WDATA);
	writel(PMIF_ACC_WRITE | reg, wrp->base + PMIF_SWINF_ACC);
	return 0;
}

static const struct regmap_config mt6877_wrap_regmap = {
	.reg_bits = 16,
	.reg_stride = 2,
	.val_bits = 16,
	.max_register = 0xffff,
	.reg_read = mt6877_wrap_read,
	.reg_write = mt6877_wrap_write,
	.fast_io = true,
};

static int mt6877_wrap_log_reset(struct mt6877_wrap *wrp)
{
	int ret;

	ret = regmap_write(wrp->map, MT6359_DEW_LOG_EN, 1);
	if (ret)
		return ret;
	ret = regmap_write(wrp->map, MT6359_DEW_LOG_CLR, 1);
	if (ret)
		return ret;
	return regmap_write(wrp->map, MT6359_DEW_LOG_CLR, 0);
}

static void mt6877_wrap_crc_recovery(struct mt6877_wrap *wrp)
{
	int ret;
	u32 val;

	writel(0, wrp->base + PMIF_EVENT_EN);
	ret = regmap_write(wrp->map, MT6359_DEW_CRC_SWRST, 1);
	if (!ret)
		ret = regmap_write(wrp->map, MT6359_DEW_CRC_SWRST, 0);
	if (!ret)
		ret = regmap_write(wrp->map, MT6359_DEW_CRC_EN, 0);
	if (ret) {
		dev_err_ratelimited(wrp->dev, "CRC recovery failed: %d\n", ret);
		return;
	}

	writel(0, wrp->base + PMIF_CRC_EN);
	val = readl(wrp->base + PMIF_CRC_CTRL);
	writel(val & GENMASK(8, 1), wrp->base + PMIF_CRC_CTRL);
}

static irqreturn_t mt6877_wrap_irq(int irq, void *data)
{
	struct mt6877_wrap *wrp = data;
	u32 flags = readl(wrp->base + PMIF_EVENT_FLG);
	unsigned int i;
	u32 val;

	if (!flags)
		return IRQ_NONE;

	if (flags & (PMIF_EVT_CRC | PMIF_EVT_MONITOR)) {
		if (mt6877_wrap_log_reset(wrp))
			dev_warn_ratelimited(wrp->dev, "PMIC log reset failed\n");
		mt6877_wrap_clear_monitor(wrp);
	}
	if (flags & PMIF_EVT_CRC) {
		mt6877_wrap_crc_recovery(wrp);
	} else if (flags & PMIF_EVT_MPU) {
		for (i = 0; i < 3; i++) {
			val = readl(wrp->base + PMIF_MPU_STA(i));
			if (val & BIT(31))
				writel(val, wrp->base + PMIF_MPU_STA(i));
		}
	}
	writel(flags, wrp->base + PMIF_EVENT_CLR);
	dev_warn_ratelimited(wrp->dev, "PMIF SPI event %#x\n", flags);
	return IRQ_HANDLED;
}

static void mt6877_wrap_disable_clk(void *data)
{
	clk_disable_unprepare(data);
}

static int mt6877_wrap_probe(struct platform_device *pdev)
{
	static const char * const names[] = {
		"spi", "wrap", "ulposc", "ulposc_osc"
	};
	struct device *dev = &pdev->dev;
	struct mt6877_wrap *wrp;
	struct device_node *np;
	struct resource *res;
	unsigned int i, val;
	int irq, ret;

	np = of_get_next_available_child(dev->of_node, NULL);
	if (!np)
		return -ENODEV;
	ret = of_device_is_compatible(np, "mediatek,mt6359-pmic");
	of_node_put(np);
	if (!ret)
		return -ENODEV;

	wrp = devm_kzalloc(dev, sizeof(*wrp), GFP_KERNEL);
	if (!wrp)
		return -ENOMEM;
	wrp->dev = dev;
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "pwrap");
	if (!res || resource_size(res) < PMIF_MPU_STA(2) + sizeof(u32))
		return -EINVAL;
	wrp->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(wrp->base))
		return PTR_ERR(wrp->base);
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "spi_mst");
	wrp->spi = devm_ioremap_resource(dev, res);
	if (IS_ERR(wrp->spi))
		return PTR_ERR(wrp->spi);
	irq = platform_get_irq(pdev, 0);
	if (irq <= 0)
		return irq ?: -ENXIO;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		wrp->clks[i] = devm_clk_get(dev, names[i]);
		if (IS_ERR(wrp->clks[i]))
			return PTR_ERR(wrp->clks[i]);
	}
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		ret = clk_prepare_enable(wrp->clks[i]);
		if (ret)
			return ret;
		ret = devm_add_action_or_reset(dev, mt6877_wrap_disable_clk,
					       wrp->clks[i]);
		if (ret)
			return ret;
	}

	/* Both the wrapper and AP channel must be live at handoff. */
	if (!readl(wrp->base + PMIF_INIT_DONE) ||
	    !(readl(wrp->base + PMIF_SWINF_STA) & PMIF_STA_INIT_DONE)) {
		dev_err(dev, "PMIF SPI handoff incomplete\n");
		return -ENODEV;
	}

	/* mt6877_regs[0xd8 / 4] aliases the zero-offset init register. */
	writel(0xffffffff, wrp->base + PMIF_INIT_DONE);
	writel(3, wrp->base + PMIF_TIMER_EN);
	val = readl(wrp->base + PMIF_EVENT_EN);
	writel(val, wrp->base + PMIF_EVENT_EN);

	wrp->map = devm_regmap_init(dev, NULL, wrp, &mt6877_wrap_regmap);
	if (IS_ERR(wrp->map))
		return PTR_ERR(wrp->map);

	/* Complete the factory DEW round trip before exposing children. */
	ret = regmap_write(wrp->map, MT6359_DEW_WRITE_TEST, 0xa55a);
	if (ret)
		return ret;
	ret = regmap_read(wrp->map, MT6359_DEW_WRITE_TEST, &val);
	if (ret)
		return ret;
	if (val != 0xa55a)
		return -EIO;

	ret = devm_request_threaded_irq(dev, irq, NULL, mt6877_wrap_irq,
					IRQF_ONESHOT | IRQF_TRIGGER_HIGH,
					"mt-pmic-pwrap", wrp);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, wrp);
	return devm_of_platform_populate(dev);
}

static const struct of_device_id mt6877_wrap_of_match[] = {
	{ .compatible = "mediatek,mt6877-pwrap" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6877_wrap_of_match);

static struct platform_driver mt6877_wrap_driver = {
	.probe = mt6877_wrap_probe,
	.driver = {
		.name = "mt6877-pmic-wrap",
		.of_match_table = mt6877_wrap_of_match,
		.suppress_bind_attrs = true,
	},
};

static int __init mt6877_wrap_init(void)
{
	return platform_driver_register(&mt6877_wrap_driver);
}
postcore_initcall(mt6877_wrap_init);

MODULE_DESCRIPTION("MediaTek MT6877 PMIF SPI wrapper");
MODULE_LICENSE("GPL v2");
