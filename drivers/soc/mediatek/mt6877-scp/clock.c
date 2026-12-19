// SPDX-License-Identifier: GPL-2.0-only
/* SCP boot clock, SSHUB supply and ULPOSC2 calibration on the BL8000. */
#include <linux/arm-smccc.h>
#include <linux/delay.h>
#include <linux/mfd/syscon.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>

#include "scp.h"

#define TOP_CLK_MISC		0x140
#define TOP_CLK_DBG		0x17c
#define TOP_CLK26CALI_0		0x220
#define TOP_CLK26CALI_1		0x224
#define ULPOSC2_CON0		0x2c0
#define ULPOSC2_CON1		0x2c4
#define ULPOSC2_CON2		0x2c8

static DEFINE_SPINLOCK(scp_meter_lock);

int scp_resource_req(struct mt6877_scp *scp, unsigned int req)
{
	struct arm_smccc_res res;

	if (req > 7)
		return -EINVAL;
	arm_smccc_smc(0xc2000232, req, 0, 0, 0, 0, 0, 0, &res);
	if (res.a0) {
		dev_err(scp->dev, "SCP resource %u failed (%ld)\n",
			req, (long)res.a0);
		return -EIO;
	}
	scp->resource = !!req;
	return 0;
}

int scp_boot_clock(struct mt6877_scp *scp, bool enable)
{
	int ret;

	if (!enable) {
		if (scp->clk_on)
			clk_disable_unprepare(scp->mux);
		scp->clk_on = false;
		return 0;
	}
	if (!scp->clk_on) {
		ret = clk_prepare_enable(scp->mux);
		if (ret)
			return ret;
		scp->clk_on = true;
	}
	ret = clk_set_parent(scp->mux, scp->clk26m);
	if (ret)
		scp_boot_clock(scp, false);
	return ret;
}

static void scp_put_clk(void *data)
{
	clk_put(data);
}

static int scp_get_clk(struct mt6877_scp *scp, struct device_node *np,
		       const char *name, struct clk **out)
{
	*out = of_clk_get_by_name(np, name);
	if (IS_ERR(*out))
		return PTR_ERR(*out);
	return devm_add_action_or_reset(scp->dev, scp_put_clk, *out);
}

/*
 * +64b580, restricted to ABIST 25 and 36. Neither uses a post-divider
 * or a PLL-specific scale factor in the fclks table.
 */
static unsigned int scp_abist_khz(struct mt6877_scp *scp, unsigned int id)
{
	void __iomem *base = scp->top;
	void __iomem *ctl = base + TOP_CLK26CALI_0;
	unsigned long flags;
	u32 dbg, misc, count;
	int loops = 0, attempt;

	spin_lock_irqsave(&scp_meter_lock, flags);
	while ((readl(ctl) & BIT(12)) && loops < 31) {
		udelay(10);
		loops++;
	}
	writel(readl(ctl) & ~BIT(15), ctl);
	wmb();
	writel(readl(ctl) | BIT(15), ctl);
	wmb();
	dbg = readl(base + TOP_CLK_DBG);
	writel((dbg & 0xffc0fffc) | (id << 16), base + TOP_CLK_DBG);
	wmb();
	misc = readl(base + TOP_CLK_MISC);
	writel((misc & 0x00ffffff) | 0x03000000, base + TOP_CLK_MISC);
	wmb();
	readl(base + TOP_CLK26CALI_1);
	for (attempt = 0; attempt < 2; attempt++) {
		if (attempt) {
			writel(0x8000, ctl);
			wmb();
		}
		writel(0x9000, ctl);
		wmb();
		writel(0x9010, ctl);
		wmb();
		while ((readl(ctl) & BIT(4)) && loops < 31) {
			udelay(10);
			loops++;
		}
		if (loops)
			break;
	}
	count = readl(base + TOP_CLK26CALI_1) & 0xffff;
	writel(dbg, base + TOP_CLK_DBG);
	wmb();
	writel(misc, base + TOP_CLK_MISC);
	wmb();
	writel(0x8000, ctl);
	wmb();
	spin_unlock_irqrestore(&scp_meter_lock, flags);

	return loops > 30 ? 0 : ((count * 26000U) >> 10) * 4;
}

static void scp_clk_bit(struct mt6877_scp *scp, unsigned int reg, u32 bit,
			bool set)
{
	u32 val = readl(scp->clkreg + reg);

	writel(set ? val | bit : val & ~bit, scp->clkreg + reg);
}

static void scp_osc_enable(struct mt6877_scp *scp, bool on)
{
	/* scp_clk_hw_regs v1 +1dd2998. */
	if (on) {
		scp_clk_bit(scp, 0x04, BIT(1), true);
		scp_clk_bit(scp, 0x6c, BIT(5), false);
		udelay(150);
		scp_clk_bit(scp, 0x5c, BIT(1), true);
	} else {
		scp_clk_bit(scp, 0x5c, BIT(1), false);
		udelay(50);
		scp_clk_bit(scp, 0x6c, BIT(5), true);
	}
	udelay(50);
}

static int scp_measure(struct mt6877_scp *scp, unsigned int trim)
{
	unsigned int khz;
	int ret;

	ret = regmap_update_bits(scp->apmixed, ULPOSC2_CON0, 0xff, trim);
	if (ret)
		return ret;
	udelay(50);
	khz = scp_abist_khz(scp, 36);
	return khz ? (int)khz : -ETIMEDOUT;
}

static int scp_calibrate_one(struct mt6877_scp *scp, struct scp_cali *item)
{
	int low = 0, high = 127, mid, measured, f_low, f_high;
	int target = item->target * 1000;

	while (high - low > 1) {
		mid = (high + low) / 2;
		measured = scp_measure(scp, mid);
		if (measured < 0)
			return measured;
		if (measured > target)
			high = mid;
		else
			low = mid;
	}

	f_low = scp_measure(scp, low);
	if (f_low < 0)
		return f_low;
	f_high = scp_measure(scp, high);
	if (f_high < 0)
		return f_high;
	item->trim = abs(f_low - target) < abs(f_high - target) ? low : high;
	measured = scp_measure(scp, item->trim);
	if (measured < 0)
		return measured;
	if (measured <= item->target * 960 || measured >= item->target * 1040)
		return -ERANGE;
	return 0;
}

static int scp_calibrate(struct mt6877_scp *scp)
{
	unsigned int i;
	int ret;

	scp_osc_enable(scp, false);
	for (i = 0; i < SCP_CALI_COUNT; i++) {
		struct scp_cali *item = &scp->cali[i];

		ret = regmap_update_bits(scp->apmixed, ULPOSC2_CON0, U32_MAX,
					 item->con[0]);
		if (ret)
			return ret;
		ret = regmap_update_bits(scp->apmixed, ULPOSC2_CON1, U32_MAX,
					 item->con[1]);
		if (ret)
			return ret;
		ret = regmap_update_bits(scp->apmixed, ULPOSC2_CON2, U32_MAX,
					 item->con[2]);
		if (ret)
			return ret;

		scp_osc_enable(scp, true);
		ret = scp_calibrate_one(scp, item);
		scp_osc_enable(scp, false);
		if (ret)
			return ret;
	}
	return 0;
}

int scp_sync_calibration(struct mt6877_scp *scp)
{
	u32 msg[2];
	unsigned int i;
	int ret;

	msg[0] = 7;
	for (i = 0; i < SCP_CALI_COUNT; i++) {
		msg[1] = scp->cali[i].target | ((u32)scp->cali[i].trim << 16);
		ret = scp_ipi_send(scp, 5, msg, ARRAY_SIZE(msg), 500);
		if (ret)
			return ret;
	}
	/* +8b1354 checks bits 2 and 3 of CLK_SW_SEL[11:8]. */
	return (readl(scp->clkreg) & GENMASK(11, 10)) ? 0 : -EIO;
}

static int scp_pmic_check(struct regmap *map, u16 addr, u32 mask, u32 val)
{
	unsigned int readback;
	int ret;

	ret = regmap_read(map, addr, &readback);
	if (ret)
		return ret;
	return (readback & mask) == val ? 0 : -EIO;
}

/*
 * mt_bucks[1] describes VGPU11, 128 choices from 400000 uV in 6250 uV
 * steps. Only the validated first OPP and its DVFSRC trim are used.
 * +853e78 and +863f94 are common to probe and scp_vcore_request.
 */
int scp_set_sshub(struct mt6877_scp *scp, u32 uv)
{
	struct regmap *map = scp->pmic;
	unsigned int sel;
	int ret;

	if (uv < 400000 || (uv - 400000) % 6250)
		return -ERANGE;
	sel = (uv - 400000) / 6250;
	if (sel >= 128)
		return -ERANGE;
	ret = regmap_update_bits(map, 0x15aa, 0x7f0, sel << 4);
	if (ret)
		return ret;
	udelay(220);
	ret = scp_pmic_check(map, 0x15aa, 0x7f0, sel << 4);
	if (ret)
		return ret;

	/* Gear 0 is below the board's vow-lp-en-gear of 2. */
	ret = regmap_update_bits(map, 0x15a0, BIT(11), 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x1594, BIT(11), BIT(11));
	if (ret)
		return ret;
	ret = scp_pmic_check(map, 0x1594, BIT(11), BIT(11));
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x159a, BIT(11), BIT(11));
	if (ret)
		return ret;
	return scp_pmic_check(map, 0x159a, BIT(11), BIT(11));
}

static int scp_pmic_setup(struct mt6877_scp *scp)
{
	struct regmap *map = scp->pmic;
	int ret;

	ret = scp_set_sshub(scp, scp->opp.boot_uv);
	if (ret)
		return ret;

	ret = regmap_update_bits(map, 0x15aa, BIT(0), BIT(0));
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x1f28, BIT(0), 0);
	if (ret)
		return ret;
	return regmap_update_bits(map, 0x01ac, BIT(2), 0);
}

static int scp_parse_clock_data(struct mt6877_scp *scp,
				struct device_node *np)
{
	const char *str;
	u32 val;
	unsigned int i, j;
	int ret;

	if (of_property_read_string(np, "scp-dvfs-feature", &str) ||
	    strcmp(str, "enable") ||
	    of_property_read_bool(np, "vlp-support") ||
	    of_property_read_bool(np, "vlpck-support") ||
	    of_property_read_string(np, "ulposc-cali-ver", &str) ||
	    strcmp(str, "v1") ||
	    of_property_read_string(np, "scp-clk-hw-ver", &str) ||
	    strcmp(str, "v1") ||
	    !of_property_read_bool(np, "do-ulposc-cali") ||
	    !of_property_read_bool(np, "ccf-fmeter-support") ||
	    !of_property_read_bool(np, "pmic-sshub-support") ||
	    of_property_read_u32(np, "vow-lp-en-gear", &val) || val != 2 ||
	    of_property_read_u32(np, "scp-cores", &val) || val != 1 ||
	    of_property_read_u32(np, "fmeter-id-ulposc2", &val) || val != 36 ||
	    of_property_read_u32(np, "fmeter-id-26M", &val) || val != 25 ||
	    of_property_read_u32(np, "ulposc-cali-num", &val) ||
	    val != SCP_CALI_COUNT)
		return -EINVAL;

	ret = scp_parse_opps(scp, np);
	if (ret)
		return ret;
	for (i = 0; i < SCP_CALI_COUNT; i++) {
		struct scp_cali *c = &scp->cali[i];

		ret = of_property_read_u32_index(np, "ulposc-cali-target",
						 i, &c->target);
		if (ret || !c->target || c->target > U16_MAX ||
		    (!i && c->target != scp->opp.mhz))
			return -EINVAL;
		for (j = 0; j < ARRAY_SIZE(c->con); j++) {
			ret = of_property_read_u32_index(np, "ulposc-cali-config",
							 i * 3 + j, &c->con[j]);
			if (ret)
				return ret;
		}
	}
	scp->apmixed = syscon_regmap_lookup_by_phandle(np, "ulposc_clksys");
	if (IS_ERR(scp->apmixed))
		return PTR_ERR(scp->apmixed);

	ret = scp_get_clk(scp, np, "clk_mux", &scp->mux);
	if (ret)
		return ret;
	return scp_get_clk(scp, np, "clk_pll_0", &scp->clk26m);
}

int scp_clocks_init(struct mt6877_scp *scp)
{
	struct device_node *np;
	struct platform_device *pdev;
	unsigned int ref;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "mediatek,scp_dvfs");
	if (!of_device_is_available(np)) {
		of_node_put(np);
		return -ENODEV;
	}
	ret = scp_parse_clock_data(scp, np);
	of_node_put(np);
	if (ret)
		return ret;

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6359-pmic");
	if (!of_device_is_available(np)) {
		of_node_put(np);
		return -ENODEV;
	}
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -EPROBE_DEFER;
	/* The same supplier is needed again after READY and on recovery. */
	if (!device_link_add(scp->dev, &pdev->dev,
			     DL_FLAG_AUTOREMOVE_CONSUMER)) {
		ret = -ENODEV;
		goto put_pmic;
	}
	device_lock(&pdev->dev);
	if (device_is_bound(&pdev->dev))
		scp->pmic = dev_get_regmap(&pdev->dev, "pmic_ipi");
	device_unlock(&pdev->dev);
	if (!scp->pmic) {
		ret = -EPROBE_DEFER;
		goto put_pmic;
	}

	ref = scp_abist_khz(scp, 25);
	dev_dbg(scp->dev, "ABIST 25 reference %u kHz\n", ref);
	ret = scp_boot_clock(scp, true);
	if (ret)
		goto put_pmic;
	ret = scp_resource_req(scp, 1);
	if (!ret)
		ret = scp_calibrate(scp);
	if (!ret)
		ret = scp_pmic_setup(scp);
	if (!ret)
		ret = scp_vcore_init(scp);

	if (ret) {
		scp_boot_clock(scp, false);
		if (scp->resource)
			scp_resource_req(scp, 0);
	}
put_pmic:
	put_device(&pdev->dev);
	return ret;
}
