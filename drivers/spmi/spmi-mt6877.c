// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 PMIF SPMI master. The factory OF entry at Image +0x1a8e370
 * selects mt6xxx_pmif_m_arb_v2 with mt6833_regs and mt6853_spmi_regs.
 */
#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/spmi.h>

#define PMIF_INIT_DONE			0x000
#define PMIF_INF_EN			0x024
#define PMIF_ARB_EN			0x150
#define PMIF_CMD_ISSUE_EN		0x3b8
#define PMIF_TIMER_EN			0x3e4
#define PMIF_MODE_CTRL			0x408
#define PMIF_EVENT_EN(n)		(0x420 + 0x10 * (n))
#define PMIF_EVENT_FLG(n)		(0x428 + 0x10 * (n))
#define PMIF_EVENT_CLR(n)		(0x42c + 0x10 * (n))
#define PMIF_SWINF(n)			(0x800 + 0x40 * (n))
#define PMIF_ACC			0x00
#define PMIF_WDATA			0x04
#define PMIF_RDATA			0x14
#define PMIF_VLDCLR			0x24
#define PMIF_STA			0x28
#define PMIF_FSM_MASK			GENMASK(3, 1)
#define PMIF_FSM_IDLE			0
#define PMIF_FSM_WFVLDCLR		(6 << 1)
#define PMIF_WRITE			BIT(29)
#define PMIF_REG			BIT(30)
#define PMIF_EXT			GENMASK(31, 30)
#define PMIF_EVENTS			5

#define SPMI_OP_CTRL			0x00
#define SPMI_GRP_ID_EN			0x04
#define SPMI_OP_STATUS			0x08
#define SPMI_SAMPLING			0x0c
#define SPMI_MASTER_EN			0x10
#define SPMI_MASTER_CTRL		0x14

/* Bound the original unbounded SPMI polling with the sibling PMIF limit. */
#define PMIF_TIMEOUT_US			50000

struct mt6877_pmif {
	struct device *dev;
	void __iomem *base;
	void __iomem *swinf;
	void __iomem *master;
	void __iomem *infra;
	void __iomem *top;
	void __iomem *rgu;
	spinlock_t lock;
	struct wakeup_source *ws;
	bool late_read;
};

static int mt6877_pmif_wait(struct mt6877_pmif *p, u32 fsm)
{
	u32 val;
	int ret;

	ret = readl_poll_timeout_atomic(p->swinf + PMIF_STA, val,
					(val & PMIF_FSM_MASK) == fsm, 0,
					PMIF_TIMEOUT_US);
	/*
	 * A timed-out AP read may finish only after the caller has left.
	 * Clear its stale response when the next transaction cannot get
	 * idle. Never hand it to a new reader or hide the timeout.
	 */
	if (fsm == PMIF_FSM_WFVLDCLR) {
		p->late_read = !!ret;
	} else if (!ret) {
		p->late_read = false;
	} else if (p->late_read &&
		   (val & PMIF_FSM_MASK) == PMIF_FSM_WFVLDCLR) {
		writel(1, p->swinf + PMIF_VLDCLR);
		p->late_read = false;
	}
	return ret;
}

static int mt6877_pmif_cmd(struct spmi_controller *ctrl, u8 opcode, u8 sid)
{
	struct mt6877_pmif *p = spmi_controller_get_drvdata(ctrl);
	unsigned long flags;
	unsigned int status;
	int ret;

	if (sid >= SPMI_MAX_SLAVE_ID ||
	    opcode < SPMI_CMD_RESET || opcode > SPMI_CMD_WAKEUP)
		return -EINVAL;

	spin_lock_irqsave(&p->lock, flags);
	writel(((opcode - SPMI_CMD_RESET) << 4) | sid,
	       p->master + SPMI_OP_CTRL);
	ret = readl_poll_timeout_atomic(p->master + SPMI_OP_STATUS, status,
					!(status & BIT(0)) || (status & BIT(1)),
					0, PMIF_TIMEOUT_US);
	if (!ret && (status & BIT(1)))
		ret = -EIO;
	spin_unlock_irqrestore(&p->lock, flags);
	return ret;
}

static int mt6877_pmif_read(struct spmi_controller *ctrl, u8 opcode, u8 sid,
			     u16 addr, u8 *buf, size_t len)
{
	struct mt6877_pmif *p = spmi_controller_get_drvdata(ctrl);
	unsigned long flags;
	u32 cmd, data;
	int ret;

	if (!len || len > sizeof(data) || sid >= SPMI_MAX_SLAVE_ID)
		return -EINVAL;

	if ((opcode & 0xe0) == SPMI_CMD_READ)
		cmd = PMIF_REG;
	else if ((opcode & 0xf0) == SPMI_CMD_EXT_READ ||
		 (opcode & 0xf8) == SPMI_CMD_EXT_READL)
		cmd = PMIF_EXT;
	else
		return -EINVAL;
	cmd |= sid << 24 | (len - 1) << 16 | addr;

	spin_lock_irqsave(&p->lock, flags);
	ret = mt6877_pmif_wait(p, PMIF_FSM_IDLE);
	if (ret)
		goto out;

	writel(cmd, p->swinf + PMIF_ACC);
	ret = mt6877_pmif_wait(p, PMIF_FSM_WFVLDCLR);
	if (ret)
		goto out;
	data = readl(p->swinf + PMIF_RDATA);
	memcpy(buf, &data, len);
	writel(1, p->swinf + PMIF_VLDCLR);
out:
	spin_unlock_irqrestore(&p->lock, flags);
	return ret;
}

static int mt6877_pmif_write(struct spmi_controller *ctrl, u8 opcode, u8 sid,
			      u16 addr, const u8 *buf, size_t len)
{
	struct mt6877_pmif *p = spmi_controller_get_drvdata(ctrl);
	unsigned long flags;
	u32 cmd, data = 0;
	int ret;

	if (!len || len > sizeof(data) || sid >= SPMI_MAX_SLAVE_ID)
		return -EINVAL;
	if ((opcode & 0xe0) == SPMI_CMD_WRITE)
		cmd = PMIF_REG;
	else if ((opcode & 0xf0) == SPMI_CMD_EXT_WRITE ||
		 (opcode & 0xf8) == SPMI_CMD_EXT_WRITEL)
		cmd = PMIF_EXT;
	else if (opcode & SPMI_CMD_ZERO_WRITE)
		cmd = 0;
	else
		return -EINVAL;
	cmd |= PMIF_WRITE | sid << 24 | (len - 1) << 16 | addr;

	memcpy(&data, buf, len);
	spin_lock_irqsave(&p->lock, flags);
	ret = mt6877_pmif_wait(p, PMIF_FSM_IDLE);
	if (!ret) {
		writel(data, p->swinf + PMIF_WDATA);
		writel(cmd, p->swinf + PMIF_ACC);
	}
	spin_unlock_irqrestore(&p->lock, flags);
	return ret;
}

static irqreturn_t mt6877_pmif_irq(int irq, void *data)
{
	struct mt6877_pmif *p = data;
	irqreturn_t handled = IRQ_NONE;
	u32 val;
	unsigned int i;

	__pm_stay_awake(p->ws);
	for (i = 0; i < PMIF_EVENTS; i++) {
		val = readl(p->base + PMIF_EVENT_FLG(i));
		if (!val)
			continue;

		if (i == 3 && (val & BIT(13)))
			dev_warn_ratelimited(p->dev, "PMIF busy, state %#x\n",
					     readl(p->swinf + PMIF_STA));
		if (i == 3 && (val & BIT(14)))
			dev_warn_ratelimited(p->dev, "PMIF access violation\n");
		dev_warn_ratelimited(p->dev, "PMIF event %u: %#x\n", i, val);
		writel(val, p->base + PMIF_EVENT_CLR(i));
		handled = IRQ_HANDLED;
	}
	__pm_relax(p->ws);
	return handled;
}

static void mt6877_pmif_clk_off(void *data)
{
	clk_disable_unprepare(data);
}

static int mt6877_pmif_clk_on(struct device *dev, struct clk *clk)
{
	int ret = clk_prepare_enable(clk);

	if (ret)
		return ret;
	return devm_add_action_or_reset(dev, mt6877_pmif_clk_off, clk);
}

static int mt6877_pmif_clocks(struct mt6877_pmif *p)
{
	static const char * const names[] = {
		"pmif_sys_ck", "pmif_tmr_ck", "pmif_clk_mux",
		"pmif_clk_osc_d10", "pmif_clk26m", "spmimst_clk_mux",
		"spmimst_clk26m", "spmimst_clk_osc_d10"
	};
	struct clk *clks[ARRAY_SIZE(names)];
	struct device *dev = p->dev;
	unsigned int sel, i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		clks[i] = devm_clk_get(dev, names[i]);
		if (IS_ERR(clks[i]))
			return PTR_ERR(clks[i]);
	}

	if (readl(p->infra + 0x108) & BIT(0)) {
		ret = mt6877_pmif_clk_on(dev, clks[4]);
	} else {
		ret = mt6877_pmif_clk_on(dev, clks[2]);
		if (!ret)
			ret = clk_set_parent(clks[2], clks[3]);
	}
	if (ret)
		return ret;

	ret = mt6877_pmif_clk_on(dev, clks[0]);
	if (ret)
		return ret;
	ret = mt6877_pmif_clk_on(dev, clks[1]);
	if (ret)
		return ret;
	ret = mt6877_pmif_clk_on(dev, clks[5]);
	if (ret)
		return ret;

	sel = (readl(p->top + 0x100) >> 8) & 7;
	if (sel == 0)
		return clk_set_parent(clks[5], clks[6]);
	if (sel == 3)
		return clk_set_parent(clks[5], clks[7]);
	return 0;
}

static int mt6877_pmif_init_hw(struct mt6877_pmif *p, u32 start, u32 channel)
{
	u32 val;

	if (readl(p->base + PMIF_INIT_DONE) & BIT(0))
		return 0;

	/* pmif_spmi_enable_clk_set and pmif_enable_soft_reset */
	writel(0xf, p->infra + 0x80);
	writel(0x9700, p->top + 0x98);
	writel(4, p->top + 0x08);
	writel(BIT(14), p->infra + 0x140);
	writel(BIT(14), p->infra + 0x144);
	writel(0xf, p->infra + 0x84);

	val = readl(p->base + PMIF_MODE_CTRL);
	writel(val & ~GENMASK(10, 9), p->base + PMIF_MODE_CTRL);
	val = readl(p->base + PMIF_MODE_CTRL);
	writel(val | BIT(9), p->base + PMIF_MODE_CTRL);

	writel(BIT(start + channel), p->base + PMIF_INF_EN);
	writel(BIT(start + channel), p->base + PMIF_ARB_EN);
	writel(1, p->base + PMIF_CMD_ISSUE_EN);
	writel(0x2f6, p->base + PMIF_INF_EN);
	writel(0x2f6, p->base + PMIF_ARB_EN);
	writel(3, p->base + PMIF_TIMER_EN);
	writel(1, p->base + PMIF_INIT_DONE);

	return (readl(p->base + PMIF_INIT_DONE) & BIT(0)) ? 0 : -EIO;
}

static int mt6877_pmif_master_init(struct mt6877_pmif *p, u32 group)
{
	writel(BIT(group), p->master + SPMI_GRP_ID_EN);
	if (readl(p->master + SPMI_MASTER_EN) & BIT(0))
		return 0;

	/* mtk_spmi_config_master_m_v1 and read clock calibration */
	writel(0x85000018, p->rgu + 0x90);
	writel(0x9700, p->top + 0x108);
	writel(BIT(30), p->top + 0x0c);
	writel(0x85000000, p->rgu + 0x90);
	writel(0x15, p->master + SPMI_MASTER_CTRL);
	writel(1, p->master + SPMI_MASTER_EN);
	writel(0x11, p->master + SPMI_SAMPLING);
	return (readl(p->master + SPMI_MASTER_EN) & BIT(0)) ? 0 : -EIO;
}

static void __iomem *mt6877_pmif_shared(struct device *dev, const char *compat)
{
	struct device_node *np;
	struct resource res;
	void __iomem *base;
	int ret;

	np = of_find_compatible_node(NULL, NULL, compat);
	if (!np)
		return ERR_PTR(-ENODEV);
	ret = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (ret)
		return ERR_PTR(ret);

	/* These registers are shared with the clocks and reset controllers. */
	base = devm_ioremap(dev, res.start, resource_size(&res));
	return base ? base : ERR_PTR(-ENOMEM);
}

static void mt6877_pmif_put(void *data)
{
	spmi_controller_put(data);
}

static void mt6877_pmif_drop_ws(void *data)
{
	wakeup_source_unregister(data);
}

static int mt6877_pmif_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct spmi_controller *ctrl;
	struct mt6877_pmif *p;
	struct resource *res;
	u32 start, channel, group, mask[PMIF_EVENTS], val;
	unsigned int i;
	int ret, irq;

	ret = of_property_read_u32(np, "swinf_ch_start", &start);
	if (ret)
		return ret;
	ret = of_property_read_u32(np, "ap_swinf_no", &channel);
	if (ret)
		return ret;
	ret = of_property_read_u32(np, "grpid", &group);
	if (ret)
		return ret;
	if (channel > 3 || start >= 32 - channel || group >= 16)
		return -EINVAL;
	ret = of_property_read_u32_array(np, "irq_event_en", mask,
					 ARRAY_SIZE(mask));
	if (ret)
		return ret;

	irq = platform_get_irq_byname(pdev, "pmif_irq");
	if (irq < 0)
		return irq;

	ctrl = spmi_controller_alloc(dev, sizeof(*p));
	if (!ctrl)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, mt6877_pmif_put, ctrl);
	if (ret)
		return ret;

	p = spmi_controller_get_drvdata(ctrl);
	p->dev = dev;
	spin_lock_init(&p->lock);
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "pmif");
	if (!res || resource_size(res) < PMIF_SWINF(channel) + PMIF_STA + 4)
		return -EINVAL;
	p->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(p->base))
		return PTR_ERR(p->base);
	p->swinf = p->base + PMIF_SWINF(channel);
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "spmimst");
	if (!res || resource_size(res) < SPMI_MASTER_CTRL + sizeof(u32))
		return -EINVAL;
	p->master = devm_ioremap_resource(dev, res);
	if (IS_ERR(p->master))
		return PTR_ERR(p->master);

	p->infra = mt6877_pmif_shared(dev, "mediatek,infracfg_ao");
	if (IS_ERR(p->infra))
		return PTR_ERR(p->infra);
	p->top = mt6877_pmif_shared(dev, "mediatek,topckgen");
	if (IS_ERR(p->top))
		return PTR_ERR(p->top);
	p->rgu = mt6877_pmif_shared(dev, "mediatek,toprgu");
	if (IS_ERR(p->rgu))
		return PTR_ERR(p->rgu);

	ret = mt6877_pmif_clocks(p);
	if (ret)
		return ret;
	ret = mt6877_pmif_init_hw(p, start, channel);
	if (ret)
		return ret;
	ret = mt6877_pmif_master_init(p, group);
	if (ret)
		return ret;

	p->ws = wakeup_source_register(dev, "pmif wakelock");
	if (IS_ENABLED(CONFIG_PM_SLEEP) && !p->ws)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, mt6877_pmif_drop_ws, p->ws);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, irq, NULL, mt6877_pmif_irq,
					IRQF_ONESHOT | IRQF_TRIGGER_HIGH,
					dev_name(dev), p);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(mask); i++) {
		val = readl(p->base + PMIF_EVENT_EN(i));
		writel(val | mask[i], p->base + PMIF_EVENT_EN(i));
	}

	ctrl->cmd = mt6877_pmif_cmd;
	ctrl->read_cmd = mt6877_pmif_read;
	ctrl->write_cmd = mt6877_pmif_write;
	platform_set_drvdata(pdev, ctrl);
	return spmi_controller_add(ctrl);
}

static int mt6877_pmif_remove(struct platform_device *pdev)
{
	spmi_controller_remove(platform_get_drvdata(pdev));
	return 0;
}

static const struct of_device_id mt6877_pmif_match[] = {
	{ .compatible = "mediatek,mt6877-pmif-m" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6877_pmif_match);

static struct platform_driver mt6877_pmif_driver = {
	.driver = {
		.name = "mt6877-pmif",
		.of_match_table = mt6877_pmif_match,
		.suppress_bind_attrs = true,
	},
	.probe = mt6877_pmif_probe,
	.remove = mt6877_pmif_remove,
};

static int __init mt6877_pmif_init(void)
{
	return platform_driver_register(&mt6877_pmif_driver);
}
postcore_initcall(mt6877_pmif_init);

MODULE_DESCRIPTION("MediaTek MT6877 PMIF SPMI master");
MODULE_LICENSE("GPL v2");
