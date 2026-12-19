// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 AP device access violation notification and acknowledgement.
 * Only the factory notification sources are enabled. None of the access
 * permission tables or protected client registers is modified here.
 */
#include <linux/arm-smccc.h>
#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define DEVAPC_VIO_MASK		0x000
#define DEVAPC_VIO_STA		0x400
#define DEVAPC_APC_CON		0xf00
#define DEVAPC_SHIFT_CON	0xf10
#define DEVAPC_SHIFT_STA	0xf20
#define DEVAPC_SHIFT_SEL	0xf30
#define DEVAPC_DOMAIN_COUNT	4
#define DEVAPC_MAX_WORDS	15
#define DEVAPC_SECONDARY	0xff
#define DEVAPC_SRAMROM		464
#define DEVAPC_MDP		465
#define DEVAPC_MMSYS		467
#define DEVAPC_SRAMROM_SMC	0xc200026c

struct devapc_range {
	u16 first;
	u16 last;
	u8 group;
};

/*
 * Each run retains the order of the Image table and the output of
 * mt6877_shift_group_get (+0x665954). Index gaps must stay untouched.
 */
/* +0x1d8fe50, 465 of 473 entries with notifications enabled. */
static const struct devapc_range infra[] = {
	{   0,   3, 0 },
	{   4,   5, 1 },
	{   6,  10, 2 },
	{  12,  17, 2 },
	{  19,  31, 2 },
	{  32,  45, 3 },
	{  46,  74, 4 },
	{  75,  82, 5 },
	{  83,  87, 6 },
	{  88,  90, 7 },
	{  91, 415, 8 },
	{ 416, 442, 2 },
	{ 443, 457, 3 },
	{ 458, 458, 4 },
	{ 459, 459, 5 },
	{ 460, 460, 6 },
	{ 461, 461, 7 },
	{ 462, 462, 2 },
	{ 463, 463, 3 },
	{ 464, 465, DEVAPC_SECONDARY },
	{ 467, 467, DEVAPC_SECONDARY },
};

/* +0x1d93970, 170 of 172 entries with notifications enabled. */
static const struct devapc_range peri[] = {
	{   0,   2, 0 },
	{  26,  36, 2 },
	{  37,  38, 3 },
	{  82,  84, 5 },
	{  85,  85, 6 },
	{  86,  87, 7 },
	{  97,  97, 8 },
	{  98, 111, 9 },
	{ 113, 124, 10 },
	{   3,  25, 1 },
	{  39,  81, 4 },
	{ 125, 128, 0 },
	{ 129, 129, 1 },
	{ 130, 130, 2 },
	{ 131, 131, 3 },
	{ 132, 132, 4 },
	{ 133, 133, 5 },
	{ 134, 135, 6 },
	{ 136, 145, 8 },
	{ 146, 161, 9 },
	{ 162, 174, 10 },
	{ 175, 175, 0 },
	{ 176, 176, 6 },
	{ 177, 177, 8 },
	{ 178, 178, 9 },
	{ 179, 179, 10 },
};

/* +0x1d94ef0, 222 of 229 entries with notifications enabled. */
static const struct devapc_range peri2[] = {
	{   0,   2, 0 },
	{   3,   6, 1 },
	{   7,  10, 2 },
	{  11,  26, 3 },
	{  27,  34, 4 },
	{  35,  50, 5 },
	{  51,  66, 6 },
	{  67,  74, 7 },
	{  75,  89, 8 },
	{  92,  94, 8 },
	{  95, 107, 9 },
	{ 108, 111, 0 },
	{ 112, 128, 3 },
	{ 129, 137, 4 },
	{ 138, 154, 5 },
	{ 155, 171, 6 },
	{ 172, 180, 7 },
	{ 181, 201, 8 },
	{ 202, 215, 9 },
	{ 216, 216, 0 },
	{ 217, 217, 3 },
	{ 218, 218, 4 },
	{ 219, 219, 5 },
	{ 220, 220, 6 },
	{ 221, 221, 7 },
	{ 222, 222, 8 },
	{ 223, 223, 9 },
};

/* +0x1d96b90, 65 of 68 entries with notifications enabled. */
static const struct devapc_range peri_par[] = {
	{   0,   3, 0 },
	{   4,   5, 1 },
	{   7,  28, 2 },
	{  29,  31, 3 },
	{  32,  34, 1 },
	{  35,  57, 2 },
	{  58,  61, 3 },
	{  62,  62, 1 },
	{  63,  63, 2 },
	{  64,  64, 3 },
	{  65,  65, 31 },
};

struct devapc_domain {
	const char *name;
	const struct devapc_range *ranges;
	unsigned int count;
	unsigned int words;
};

#define DEVAPC_DOMAIN(_table, _n) \
	{ #_table, _table, ARRAY_SIZE(_table), _n }

static const struct devapc_domain devapc_domains[DEVAPC_DOMAIN_COUNT] = {
	DEVAPC_DOMAIN(infra, 15),
	DEVAPC_DOMAIN(peri, 6),
	DEVAPC_DOMAIN(peri2, 8),
	DEVAPC_DOMAIN(peri_par, 3),
};

struct mt6877_devapc {
	struct device *dev;
	void __iomem *pd[DEVAPC_DOMAIN_COUNT];
	void __iomem *infra_cfg;
	struct clk *clk;
	spinlock_t lock;
};

static void __iomem *devapc_word(void __iomem *base, u32 offset, u16 index)
{
	return base + offset + sizeof(u32) * (index / 32);
}

static int devapc_clear(void __iomem *base, u16 index)
{
	void __iomem *reg = devapc_word(base, DEVAPC_VIO_STA, index);
	u32 bit = BIT(index % 32);

	writel(bit, reg);
	return (readl(reg) & bit) ? -EIO : 0;
}

/* Synchronize the latch and release it without collecting address/data
 * records from VIO_DBG. The factory path polls SHIFT_CON up to 100 times.
 */
static int devapc_shift(void __iomem *base, u8 group)
{
	u32 status, val;
	unsigned int i;

	status = readl(base + DEVAPC_SHIFT_STA);
	if (group >= 32)
		return -EINVAL;
	/* The factory mapping returns its unmatched-index value 31 for
	 * PERI_PAR 65. In that case select only a latched group.
	 */
	if (group == 31 && !status)
		return 0;
	if (status && !(status & BIT(group)))
		group = __ffs(status);

	writel(BIT(group), base + DEVAPC_SHIFT_SEL);
	writel(1, base + DEVAPC_SHIFT_CON);
	for (i = 0; i < 100; i++)
		if ((readl(base + DEVAPC_SHIFT_CON) & 3) == 3)
			break;

	val = readl(base + DEVAPC_SHIFT_CON);
	writel(0, base + DEVAPC_SHIFT_CON);
	writel(0, base + DEVAPC_SHIFT_SEL);
	writel(BIT(group), base + DEVAPC_SHIFT_STA);
	return (val & 3) == 3 ? 0 : -ETIMEDOUT;
}

static void devapc_secondary(struct mt6877_devapc *apc, u16 index)
{
	struct arm_smccc_res res;
	unsigned int offset, n, i;

	switch (index) {
	case DEVAPC_SRAMROM:
		/* +0x6640f4..+0x664144. Discard all address and master fields. */
		arm_smccc_smc(DEVAPC_SRAMROM_SMC, 0, 0, 0, 0, 0, 0, 0, &res);
		if (res.a0 > 1)
			dev_warn_ratelimited(apc->dev,
					     "SRAM/ROM violation state unavailable\n");
		return;
	case DEVAPC_MDP:
		offset = 0xb40;
		n = 9;
		break;
	case DEVAPC_MMSYS:
		offset = 0xb30;
		n = 2;
		break;
	default:
		return;
	}

	/* mm2nd_vio_handler reads the status words. Leave the trailing
	 * address and master ID registers alone.
	 */
	for (i = 0; i < n; i++)
		readl(apc->infra_cfg + offset + i * sizeof(u32));
}

static int devapc_handle_one(struct mt6877_devapc *apc, unsigned int id,
			     u16 index, u8 group)
{
	void __iomem *base = apc->pd[id];
	void __iomem *mask = devapc_word(base, DEVAPC_VIO_MASK, index);
	u32 saved;
	int ret = 0, clear;

	if (group == DEVAPC_SECONDARY)
		devapc_secondary(apc, index);
	else
		ret = devapc_shift(base, group);

	/* VIO_MASK controls IRQ delivery, not master access permissions. */
	saved = readl(mask);
	writel(saved | BIT(index % 32), mask);
	clear = devapc_clear(base, index);
	if (!(saved & BIT(index % 32)))
		writel(readl(mask) & ~BIT(index % 32), mask);

	if (ret || clear)
		dev_err_ratelimited(apc->dev,
				    "%s violation %u: latch %d, status %d\n",
				    devapc_domains[id].name, index, ret, clear);
	else
		dev_warn_ratelimited(apc->dev, "%s access violation %u\n",
				     devapc_domains[id].name, index);
	return clear ? clear : ret;
}

static bool devapc_handle_domain(struct mt6877_devapc *apc, unsigned int id)
{
	static const u16 secondary[] = {
		DEVAPC_SRAMROM, DEVAPC_MDP, DEVAPC_MMSYS
	};
	const struct devapc_domain *d = &devapc_domains[id];
	u32 status[DEVAPC_MAX_WORDS];
	unsigned int i, index;
	bool pending = false;

	for (i = 0; i < d->words; i++) {
		status[i] = readl(apc->pd[id] + DEVAPC_VIO_STA + 4 * i);
		pending |= status[i] != 0;
	}
	if (!pending)
		return false;

	/* Type 2 latches take precedence over the shift groups. */
	if (!id) {
		for (i = 0; i < ARRAY_SIZE(secondary); i++) {
			index = secondary[i];
			if (status[index / 32] & BIT(index % 32)) {
				devapc_handle_one(apc, id, index, DEVAPC_SECONDARY);
				return true;
			}
		}
	}

	for (i = 0; i < d->count; i++) {
		const struct devapc_range *range = &d->ranges[i];

		if (range->group == DEVAPC_SECONDARY)
			continue;
		for (index = range->first; index <= range->last; index++) {
			if (!(status[index / 32] & BIT(index % 32)))
				continue;
			devapc_handle_one(apc, id, index, range->group);
			return true;
		}
	}
	return false;
}

static irqreturn_t mt6877_devapc_irq(int irq, void *data)
{
	struct mt6877_devapc *apc = data;
	unsigned long flags;
	unsigned int id;
	bool handled = false;

	spin_lock_irqsave(&apc->lock, flags);
	for (id = 0; id < DEVAPC_DOMAIN_COUNT; id++)
		handled |= devapc_handle_domain(apc, id);
	spin_unlock_irqrestore(&apc->lock, flags);
	return handled ? IRQ_HANDLED : IRQ_NONE;
}

static void devapc_init_domain(struct mt6877_devapc *apc, unsigned int id)
{
	const struct devapc_domain *d = &devapc_domains[id];
	void __iomem *base = apc->pd[id];
	unsigned int i, index, attempt;
	u32 shifted;

	/* +0x662c94 and +0x662eac. Only acknowledge recorded bits. */
	writel(BIT(31), base + DEVAPC_APC_CON);
	shifted = readl(base + DEVAPC_SHIFT_STA);
	if (shifted)
		writel(shifted, base + DEVAPC_SHIFT_STA);

	for (i = 0; i < d->count; i++) {
		const struct devapc_range *range = &d->ranges[i];

		for (index = range->first; index <= range->last; index++) {
			void __iomem *reg;

			reg = devapc_word(base, DEVAPC_VIO_STA, index);
			if (!(readl(reg) & BIT(index % 32)))
				continue;
			if (range->group == DEVAPC_SECONDARY)
				devapc_secondary(apc, index);
			for (attempt = 0; attempt < 3; attempt++) {
				if (!devapc_clear(base, index))
					break;
				if (range->group != DEVAPC_SECONDARY)
					devapc_shift(base, range->group);
			}
			if (attempt == 3)
				dev_warn_ratelimited(apc->dev,
						     "%s source %u remains pending\n",
						     d->name, index);
		}
	}
}

static void devapc_enable_notifications(struct mt6877_devapc *apc)
{
	const struct devapc_domain *d;
	const struct devapc_range *r;
	unsigned long flags;
	unsigned int id, i, index;
	void __iomem *reg;

	spin_lock_irqsave(&apc->lock, flags);
	for (id = 0; id < DEVAPC_DOMAIN_COUNT; id++) {
		d = &devapc_domains[id];
		for (i = 0; i < d->count; i++) {
			r = &d->ranges[i];
			for (index = r->first; index <= r->last; index++) {
				reg = devapc_word(apc->pd[id], DEVAPC_VIO_MASK,
						   index);
				writel(readl(reg) & ~BIT(index % 32), reg);
			}
		}
	}
	spin_unlock_irqrestore(&apc->lock, flags);
}

static void mt6877_devapc_clk_off(void *data)
{
	clk_disable_unprepare(data);
}

static void __iomem *devapc_iomap(struct platform_device *pdev, unsigned int n,
				  unsigned int min_size)
{
	struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, n);
	void __iomem *base;

	if (!res || resource_size(res) < min_size)
		return ERR_PTR(-EINVAL);
	base = devm_ioremap(&pdev->dev, res->start, min_size);
	return base ? base : ERR_PTR(-ENOMEM);
}

static int mt6877_devapc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6877_devapc *apc;
	const struct devapc_domain *d;
	unsigned int id, i;
	int ret, irq;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;

	apc = devm_kzalloc(dev, sizeof(*apc), GFP_KERNEL);
	if (!apc)
		return -ENOMEM;
	apc->dev = dev;
	spin_lock_init(&apc->lock);
	for (id = 0; id < DEVAPC_DOMAIN_COUNT; id++) {
		d = &devapc_domains[id];
		if (!d->words || d->words > DEVAPC_MAX_WORDS)
			return -EINVAL;
		for (i = 0; i < d->count; i++) {
			const struct devapc_range *r = &d->ranges[i];

			if (r->first > r->last || r->last >= d->words * 32)
				return -EINVAL;
			if (r->group >= 32 && r->group != DEVAPC_SECONDARY)
				return -EINVAL;
		}

		apc->pd[id] = devapc_iomap(pdev, id, DEVAPC_SHIFT_SEL + 4);
		if (IS_ERR(apc->pd[id]))
			return PTR_ERR(apc->pd[id]);
	}

	/* Index 5 is the common INFRACFG window at +0x662ac4. */
	apc->infra_cfg = devapc_iomap(pdev, 5, 0xb64);
	if (IS_ERR(apc->infra_cfg))
		return PTR_ERR(apc->infra_cfg);
	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	apc->clk = devm_clk_get(dev, "devapc-infra-clock");
	if (IS_ERR(apc->clk))
		return PTR_ERR(apc->clk);
	ret = clk_prepare_enable(apc->clk);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, mt6877_devapc_clk_off, apc->clk);
	if (ret)
		return ret;

	for (id = 0; id < DEVAPC_DOMAIN_COUNT; id++)
		devapc_init_domain(apc, id);
	ret = devm_request_irq(dev, irq, mt6877_devapc_irq, 0, "devapc", apc);
	if (ret)
		return ret;
	devapc_enable_notifications(apc);
	platform_set_drvdata(pdev, apc);
	return 0;
}

static const struct of_device_id mt6877_devapc_match[] = {
	{ .compatible = "mediatek,mt6877-devapc" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6877_devapc_match);

static struct platform_driver mt6877_devapc_driver = {
	.probe = mt6877_devapc_probe,
	.driver = {
		.name = "mt6877-devapc",
		.of_match_table = mt6877_devapc_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(mt6877_devapc_driver);

MODULE_DESCRIPTION("MediaTek MT6877 DEVAPC violation notifications");
MODULE_LICENSE("GPL v2");
