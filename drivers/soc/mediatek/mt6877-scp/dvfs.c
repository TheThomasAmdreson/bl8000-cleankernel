// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 SCP feature 3. Image +0x8a9db4, +0x8a8dd8, +0x8b0384,
 * +0x8b0690. Only the initial non-VLP handoff is supported.
 */
#include <linux/delay.h>
#include <linux/of.h>

#include "scp.h"

#define SCP_OPP_WORDS		8
#define SCP_FEATURE_COUNT	14
#define SCP_BOOT_FEATURE	3
#define SCP_FREQ_ATTEMPTS	50
#define SCP_VCORE_DEFAULT	16
#define SCP_BOOT_UNREPORTED	0x0000ffff

static const u32 scp_rates[SCP_OPP_COUNT] = { 310, 360, 400, 624 };

/*
 * +1be5d04 expands each row to nine words by inserting a copy of VCORE
 * at index 2. The indices below are those of the original DT property.
 * The higher OPPs only identify readings of CORE0 +0x50.
 */
int scp_parse_opps(struct mt6877_scp *scp, struct device_node *np)
{
	struct device_node *core = scp->dev->of_node;
	u32 table[SCP_OPP_COUNT * SCP_OPP_WORDS];
	u32 features[SCP_FEATURE_COUNT * 3];
	unsigned int i;
	int ret;

	ret = of_property_count_u32_elems(np, "dvfs-opp");
	if (ret != ARRAY_SIZE(table))
		return -EINVAL;
	ret = of_property_count_u32_elems(core, "scp_feature_tbl");
	if (ret != ARRAY_SIZE(features))
		return -EINVAL;
	ret = of_property_read_u32_array(np, "dvfs-opp", table,
					 ARRAY_SIZE(table));
	if (ret)
		return ret;
	ret = of_property_read_u32_array(core, "scp_feature_tbl", features,
					 ARRAY_SIZE(features));
	if (ret)
		return ret;
	for (i = 0; i < SCP_FEATURE_COUNT; i++) {
		if (features[3 * i] != i || features[3 * i + 2])
			return -EINVAL;
	}
	if (features[3 * SCP_BOOT_FEATURE + 1])
		return -EOPNOTSUPP;
	for (i = 0; i < ARRAY_SIZE(scp_rates); i++)
		if (table[i * SCP_OPP_WORDS + 4] != scp_rates[i])
			return -EINVAL;

	/* 310 MHz uses clk_pll_0 and no persistent SMC resource. */
	if (table[0] != 550000 || table[1] != 750000 || table[2] != 0 ||
	    table[3] != 8 || table[5] != 0 || table[6] != 0 || table[7] != 4)
		return -EINVAL;
	scp->opp.boot_uv = table[0];
	scp->opp.gear = table[2];
	scp->opp.spm = table[3];
	scp->opp.mhz = table[4];
	scp->opp.vcore_index = table[7];
	return 0;
}

static void scp_vcore_remove(void *data)
{
	mtk_pm_qos_remove_request(data);
}

int scp_vcore_init(struct mt6877_scp *scp)
{
	int ret;

	/* +1be55b0 follows mt_pmic_sshub_init and precedes reset_scp. */
	ret = mtk_pm_qos_add_request(&scp->vcore_req,
				     MTK_PM_QOS_SCP_VCORE_REQUEST,
				     SCP_VCORE_DEFAULT);
	if (ret)
		return ret;
	return devm_add_action_or_reset(scp->dev, scp_vcore_remove,
					&scp->vcore_req);
}

static int scp_check_gear(struct mt6877_scp *scp)
{
	s32 vote = mtk_pm_qos_request(MTK_PM_QOS_SCP_VCORE_REQUEST);

	/* Gear 0 would win the MIN aggregation against a different vote. */
	if (vote != SCP_VCORE_DEFAULT && vote != (s32)scp->opp.gear)
		return -EBUSY;
	return mt6877_dvfsrc_check_scp(scp->opp.gear);
}

/*
 * +8b0758 selects zero for a reading above the last OPP. Only the exact
 * unreported value seen on this board is accepted at startup.
 * The calibrated OPP can be below the SSHUB selector left by probe or a
 * previous SCP boot. Keep that setting until the firmware reports 310.
 */
static int scp_boot_power_order(struct mt6877_scp *scp, u32 uv, bool *defer)
{
	unsigned int val, programmed;
	int ret;

	lockdep_assert_held(&scp->tx_lock);
	ret = regmap_read(scp->pmic, 0x15aa, &val);
	if (ret)
		return ret;
	if (!(val & BIT(0)) || (val & 0xffff) == 0xffff)
		return -EIO;
	/* Same MT6359P selector as scp_set_sshub(), bits [10:4]. */
	programmed = 400000 + ((val >> 4) & 0x7f) * 6250;
	*defer = uv < programmed;
	return 0;
}

/* The wake lock cannot prevent the firmware or a WDT IRQ changing state. */
static int scp_check_current(struct mt6877_scp *scp, u32 sample)
{
	if (READ_ONCE(scp->state) != SCP_ONLINE)
		return -ESHUTDOWN;
	return readl(scp->core[0] + SCP_CORE_CURRENT) == sample ? 0 : -EAGAIN;
}

static int scp_set_checked_voltage(struct mt6877_scp *scp, u32 uv, u32 sample)
{
	int ret;

	ret = scp_check_current(scp, sample);
	if (ret)
		return ret;
	ret = scp_set_sshub(scp, uv);
	if (ret)
		return ret;
	return scp_check_current(scp, sample);
}

/* Preserve the pre-IPI QoS and SPM handshake even if the SSHUB selector
 * cannot be lowered until CURRENT is confirmed.
 */
static int scp_request_boot_vcore(struct mt6877_scp *scp, u32 uv, u32 sample,
				  bool *defer)
{
	unsigned long flags;
	int ret, previous;

	lockdep_assert_held(&scp->tx_lock);
	if (READ_ONCE(scp->state) != SCP_ONLINE)
		return -ESHUTDOWN;
	ret = scp_check_gear(scp);
	if (ret)
		return ret;
	if (defer) {
		ret = scp_boot_power_order(scp, uv, defer);
		if (ret)
			return ret;
	}
	/* DVFSRC polling and the PMIC read can sleep. */
	if (defer && *defer)
		ret = scp_check_current(scp, sample);
	else
		ret = scp_set_checked_voltage(scp, uv, sample);
	if (ret)
		return ret;
	/* This request has a single owner on the ordered SCP workqueue. */
	previous = scp->vcore_req.node.prio;
	ret = mtk_pm_qos_update_request(&scp->vcore_req, scp->opp.gear);
	if (ret)
		return ret;
	/* A successful notifier call alone cannot confirm the transition. */
	ret = mt6877_dvfsrc_check_scp(scp->opp.gear);
	if (!ret) {
		spin_lock_irqsave(&scp->state_lock, flags);
		ret = scp_check_current(scp, sample);
		if (!ret)
			writel(scp->opp.spm, scp->cfg + SCP_CFG_SPM_OPP);
		spin_unlock_irqrestore(&scp->state_lock, flags);
	}
	if (ret && previous != (s32)scp->opp.gear &&
	    mtk_pm_qos_update_request(&scp->vcore_req, previous))
		dev_err(scp->dev, "cannot restore SCP VCORE request\n");
	return ret;
}

/* +8b0858. ID 4 has no reply pin. The firmware publishes the result. */
static int scp_wait_boot_freq(struct mt6877_scp *scp)
{
	unsigned int i;
	bool sent = false;
	int ret;

	for (i = 0; i < SCP_FREQ_ATTEMPTS; i++) {
		ret = scp_ipi_freq_locked(scp);
		if (ret && ret != -EBUSY)
			return ret;
		if (!ret)
			sent = true;
		udelay(2000);
		if (READ_ONCE(scp->state) != SCP_ONLINE)
			return -ESHUTDOWN;
		/* The final delay branches to the timeout path at +8b088c. */
		if (i + 1 == SCP_FREQ_ATTEMPTS)
			break;
		if (sent &&
		    readl(scp->core[0] + SCP_CORE_CURRENT) == scp->opp.mhz)
			return 0;
	}
	return sent ? -ETIMEDOUT : -EBUSY;
}

static bool scp_valid_boot_sample(u32 sample)
{
	unsigned int i;

	if (sample == 26 || sample == SCP_BOOT_UNREPORTED)
		return true;
	for (i = 0; i < ARRAY_SIZE(scp_rates); i++)
		if (sample == scp_rates[i])
			return true;
	return false;
}

int scp_sync_boot_opp(struct mt6877_scp *scp)
{
	void __iomem *core = scp->core[0];
	unsigned long flags;
	bool down, defer = false, acquired = false;
	u32 initial, sample, observed;
	int uv, ret, release;

	lockdep_assert_held(&scp->tx_lock);
	spin_lock_irqsave(&scp->state_lock, flags);
	if (scp->state != SCP_ONLINE) {
		spin_unlock_irqrestore(&scp->state_lock, flags);
		return -ESHUTDOWN;
	}
	initial = readl(core + SCP_CORE_CURRENT);
	if (!scp_valid_boot_sample(initial)) {
		spin_unlock_irqrestore(&scp->state_lock, flags);
		return -ERANGE;
	}
	writel(scp->opp.mhz, core + SCP_CORE_EXPECTED);
	/* +8a8e60 samples before EXPECTED, +8b071c samples again after. */
	sample = initial;
	if (initial == SCP_BOOT_UNREPORTED)
		sample = readl(core + SCP_CORE_CURRENT);
	spin_unlock_irqrestore(&scp->state_lock, flags);
	if (initial == SCP_BOOT_UNREPORTED) {
		dev_info(scp->dev, "SCP initial CURRENT %#x, reread %#x\n",
			 initial, sample);
		if (!scp_valid_boot_sample(sample))
			return -ERANGE;
	}
	if (sample == scp->opp.mhz)
		return 0;
	if (scp->clk_on || scp->resource)
		return -EBUSY;

	/* Never substitute the startup voltage for a missing trim table. */
	uv = mt6877_dvfsrc_vcore_uv(scp->opp.vcore_index);
	if (uv <= 0)
		return uv ?: -ENODATA;
	ret = scp_check_gear(scp);
	if (ret)
		return ret;
	ret = scp_awake_locked(scp, true);
	if (ret)
		return ret;
	observed = readl(core + SCP_CORE_CURRENT);
	/* Firmware can publish its first valid rate on wake. No request or
	 * voltage change has happened yet, so choose the order once here.
	 */
	if (sample == SCP_BOOT_UNREPORTED && observed != sample &&
	    scp_valid_boot_sample(observed) && observed != scp->opp.mhz)
		sample = observed;
	if (observed != sample) {
		ret = observed == scp->opp.mhz ? 0 : -EAGAIN;
		goto unlock;
	}

	/* Preserve the raw sample for every stability check, including 0xffff. */
	down = sample != SCP_BOOT_UNREPORTED && sample > scp->opp.mhz;
	if (!down) {
		ret = scp_request_boot_vcore(scp, uv, sample, &defer);
		if (ret)
			goto unlock;
	}
	ret = scp_check_current(scp, sample);
	if (ret)
		goto unlock;
	ret = scp_resource_req(scp, 7);
	if (ret)
		goto unlock;
	acquired = true;
	ret = scp_boot_clock(scp, true);
	if (ret)
		goto unlock;
	ret = scp_check_current(scp, sample);
	if (!ret)
		ret = scp_wait_boot_freq(scp);
	scp_boot_clock(scp, false);
	if (!ret)
		ret = scp_check_current(scp, scp->opp.mhz);
	if (!ret && down)
		ret = scp_request_boot_vcore(scp, uv, scp->opp.mhz, NULL);
	else if (!ret && defer) {
		ret = scp_check_gear(scp);
		if (!ret)
			ret = scp_set_checked_voltage(scp, uv, scp->opp.mhz);
	}
unlock:
	release = scp_awake_locked(scp, false);
	if (!ret)
		ret = release;
	if (acquired) {
		release = scp_resource_req(scp, 0);
		if (!ret)
			ret = release;
	}
	return ret;
}
