// SPDX-License-Identifier: GPL-2.0
/* MT6877 UFS boot controller, as described by the BL8000 firmware. */

#include <linux/arm-smccc.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/soc/mediatek/mt6877-ufs-reset.h>
#include <asm/unaligned.h>

#include "ufshcd-pltfrm.h"
#include "ufs_quirks.h"

#define UFS_MTK_BOOT_UFS		2
#define UFS_MTK_SIP			0xc2000276
#define UFS_MTK_SIP_VA09		1
#define UFS_MTK_SIP_REFCLK		8

#define UFS_MTK_REG_REFCLK		0x144
#define UFS_MTK_REFCLK_REQ		BIT(0)
#define UFS_MTK_REFCLK_ACK		BIT(1)
#define UFS_MTK_REG_STATE_SEL		0x22c0
#define UFS_MTK_REG_STATE		0x22c8
#define UFS_MTK_STATE_SEL		0x20
#define UFS_MTK_LINK_ACTIVE		2
#define UFS_MTK_LINK_HIBERN8		3
#define UFS_MTK_IDLE			1

#define UFS_MTK_UNIPRO_D0A1		0xd0a1
#define UFS_MTK_UNIPRO_CG		0xd0a6
#define UFS_MTK_UNIPRO_LPM		0xd0a8U
#define UFS_MTK_PA_15D4			0x15d4
#define UFS_MTK_MAX_HS_GEAR		4
#define UFS_MTK_AHIT_10_MS		0xc0a

struct ufs_mtk_host {
	struct ufs_hba_variant_ops vops;
	struct phy *mphy;
	struct regulator *va09;
	struct reset_control *hci_rst;
	struct reset_control *unipro_rst;
	struct reset_control *crypto_rst;
	u32 refclk_ctrl;
	u16 ungate_us;
	u16 gate_us;
	u16 manufacturer;
	u16 device_gate_us;
	u8 generation;
	bool refclk_on;
	bool mphy_on;
	bool clocks_on;
	bool unipro_lpm;
	bool ahit_on;
	bool lk_handoff;
};

static unsigned int ufs_mtk_get_boot_type(void)
{
	struct device_node *chosen;
	const u8 *tag;
	u32 type = UFS_MTK_BOOT_UFS;
	int len;

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		chosen = of_find_node_by_path("/chosen@0");
	if (!chosen)
		return type;

	/* LK stores four little-endian words, independent of FDT endianness. */
	tag = of_get_property(chosen, "atag,boot", &len);
	if (tag)
		type = len >= 16 ? get_unaligned_le32(tag + 12) : 0;
	of_node_put(chosen);
	return type <= UFS_MTK_BOOT_UFS ? type : 1;
}

/* Link the consumer before acquiring exclusive handles. No unbind can
 * free the provider's devres while the controller still holds a handle.
 */
static int ufs_mtk_link_resets(struct device *dev)
{
	struct device_node *np = dev->of_node, *bank;
	struct platform_device *supplier;
	struct of_phandle_args spec;
	unsigned int i;
	int ret = -EINVAL;

	bank = of_find_node_by_path("/syscon@10001000/reset-controller");
	if (!mt6877_ufs_reset_bank(bank) ||
	    of_count_phandle_with_args(np, "resets", "#reset-cells") != 3)
		goto out;
	for (i = 0; i < 3; i++) {
		if (of_parse_phandle_with_args(np, "resets", "#reset-cells",
					       i, &spec))
			goto out;
		if (spec.np != bank || spec.args_count != 1 ||
		    spec.args[0] != i) {
			of_node_put(spec.np);
			goto out;
		}
		of_node_put(spec.np);
	}
	supplier = of_find_device_by_node(bank);
	ret = -EPROBE_DEFER;
	if (!supplier)
		goto out;
	if (device_trylock(&supplier->dev)) {
		if (device_is_registered(&supplier->dev) &&
		    supplier->dev.driver)
			ret = device_link_add(dev, &supplier->dev,
					      DL_FLAG_AUTOREMOVE_CONSUMER) ?
				0 : -EINVAL;
		device_unlock(&supplier->dev);
	}
	put_device(&supplier->dev);
out:
	of_node_put(bank);
	return ret;
}

static int ufs_mtk_get_resets(struct device *dev, struct ufs_mtk_host *host)
{
	static const char * const names[] = {
		"hci_rst", "unipro_rst", "crypto_rst",
	};
	struct reset_control *lines[ARRAY_SIZE(names)];
	unsigned int i;
	int ret;

	if (!of_find_property(dev->of_node, "resets", NULL))
		return 0;
	if (host->lk_handoff) {
		ret = ufs_mtk_link_resets(dev);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		if (host->lk_handoff && of_property_match_string(dev->of_node,
					"reset-names", names[i]) != (int)i)
			return -EINVAL;
		lines[i] = devm_reset_control_get_exclusive(dev, names[i]);
		if (IS_ERR(lines[i]))
			return PTR_ERR(lines[i]);
	}
	host->hci_rst = lines[0];
	host->unipro_rst = lines[1];
	host->crypto_rst = lines[2];
	return 0;
}

static void ufs_mtk_sip_power(unsigned int supply, bool on)
{
	struct arm_smccc_res res;

	arm_smccc_smc(UFS_MTK_SIP, supply, on, 0, 0, 0, 0, 0, &res);
}

/* Keep the PHY supply vote across idle clock gating. */
static int ufs_mtk_mphy_power_on(struct ufs_mtk_host *host, bool on)
{
	int ret;

	if (!host->mphy || host->mphy_on == on)
		return 0;

	if (on) {
		if (host->va09) {
			ret = regulator_enable(host->va09);
			if (ret)
				return ret;
			usleep_range(200, 210);
			ufs_mtk_sip_power(UFS_MTK_SIP_VA09, true);
		}
		ret = phy_power_on(host->mphy);
		if (ret) {
			if (host->va09) {
				ufs_mtk_sip_power(UFS_MTK_SIP_VA09, false);
				regulator_disable(host->va09);
			}
			return ret;
		}
	} else {
		ret = phy_power_off(host->mphy);
		if (ret)
			return ret;
		if (host->va09) {
			ufs_mtk_sip_power(UFS_MTK_SIP_VA09, false);
			ret = regulator_disable(host->va09);
			if (ret) {
				ufs_mtk_sip_power(UFS_MTK_SIP_VA09, true);
				phy_power_on(host->mphy);
				return ret;
			}
		}
	}
	host->mphy_on = on;
	return 0;
}

static void ufs_mtk_delay_us(unsigned int us)
{
	if (us >= 10)
		usleep_range(us, us + 10);
	else if (us)
		udelay(us);
}

static void ufs_mtk_setup_ref_clk(struct ufs_hba *hba, bool on)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	ktime_t deadline;
	u32 val;

	if (host->refclk_on == on)
		return;

	if (on) {
		ufs_mtk_sip_power(UFS_MTK_SIP_REFCLK, true);
		ufs_mtk_delay_us(host->ungate_us);
	}

	if (host->refclk_ctrl == 1) {
		ufshcd_writel(hba, 0, UFS_MTK_REG_REFCLK);
	} else if (host->refclk_ctrl) {
		ufshcd_writel(hba, on ? UFS_MTK_REFCLK_REQ : 0,
			      UFS_MTK_REG_REFCLK);
		deadline = ktime_add_ms(ktime_get(), 3);
		for (;;) {
			val = ufshcd_readl(hba, UFS_MTK_REG_REFCLK);
			if (!!(val & UFS_MTK_REFCLK_REQ) ==
			    !!(val & UFS_MTK_REFCLK_ACK))
				break;
			if (ktime_compare(ktime_get(), deadline) >= 0) {
				dev_err(hba->dev,
					"missing ack of refclk req, reg: 0x%x\n",
					val);
				ufs_mtk_sip_power(UFS_MTK_SIP_REFCLK,
						  host->refclk_on);
				return;
			}
			usleep_range(100, 200);
		}
	}

	host->refclk_on = on;
	if (!on) {
		ufs_mtk_delay_us(host->gate_us);
		ufs_mtk_sip_power(UFS_MTK_SIP_REFCLK, false);
	}
}

static u32 ufs_mtk_read_state(struct ufs_hba *hba)
{
	ufshcd_writel(hba, UFS_MTK_STATE_SEL, UFS_MTK_REG_STATE_SEL);
	return ufshcd_readl(hba, UFS_MTK_REG_STATE);
}

static int ufs_mtk_wait_link_state(struct ufs_hba *hba, u32 state,
				   u32 timeout_ms)
{
	ktime_t deadline = ktime_add_ms(ktime_get(), timeout_ms);

	do {
		if ((ufs_mtk_read_state(hba) >> 28) == state)
			return 0;
		usleep_range(100, 200);
	} while (ktime_before(ktime_get(), deadline));

	return -ETIMEDOUT;
}

static int ufs_mtk_setup_clocks(struct ufs_hba *hba, bool on,
				enum ufs_notify_change_status status)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	int ret;

	/* Common clocks are first enabled before the variant is allocated. */
	if (!host || on == host->clocks_on)
		return 0;

	if (on && status == POST_CHANGE) {
		ret = phy_power_on(host->mphy);
		if (ret)
			return ret;
		ufs_mtk_setup_ref_clk(hba, true);
		host->clocks_on = true;
	} else if (!on && status == PRE_CHANGE) {
		if (ufshcd_is_link_active(hba) &&
		    (ufshcd_can_hibern8_during_gating(hba) ||
		     !(hba->ahit & UFSHCI_AHIBERN8_TIMER_MASK)))
			return 0;

		ret = ufs_mtk_wait_link_state(hba, UFS_MTK_LINK_HIBERN8, 15);
		if (ret)
			return ret;
		ufs_mtk_setup_ref_clk(hba, false);
		ret = phy_power_off(host->mphy);
		if (ret) {
			ufs_mtk_setup_ref_clk(hba, true);
			return ret;
		}
		host->clocks_on = false;
	}
	return 0;
}

static int ufs_mtk_hce_enable_notify(struct ufs_hba *hba,
				     enum ufs_notify_change_status status)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	struct reset_control *lines[] = {
		host->hci_rst, host->crypto_rst, host->unipro_rst,
	};
	unsigned int i;
	int ret = 0, err;

	if (status != PRE_CHANGE || host->unipro_lpm || !host->hci_rst)
		return 0;

	/* Keep the tested first LK handoff. Subsequent recovery can use
	 * Image +bd2ebc..bd2ef0 now that all three lines have real owners.
	 */
	if (host->lk_handoff) {
		host->lk_handoff = false;
		return 0;
	}
	for (i = 0; i < ARRAY_SIZE(lines); i++) {
		ret = reset_control_assert(lines[i]);
		if (ret)
			break;
	}
	if (i)
		usleep_range(100, 110);
	while (i) {
		err = reset_control_deassert(lines[--i]);
		if (err && !ret)
			ret = err;
	}
	return ret;
}

/* Called after writing HCE. A retained UniPro link needs no start delay. */
static int ufs_mtk_wait_hce(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	int retries = 50;

	if (!host->unipro_lpm)
		usleep_range(600, 700);

	while (!(ufshcd_readl(hba, REG_CONTROLLER_ENABLE) & CONTROLLER_ENABLE)) {
		if (!retries--)
			return -EIO;
		usleep_range(1000, 1100);
	}
	return 0;
}

/* May run with the SCSI host lock held. */
static void ufs_mtk_wait_idle_state(struct ufs_hba *hba)
{
	ktime_t deadline = ktime_add_ms(ktime_get(), 5);
	bool transition = false;
	u32 reg, state;

	udelay(10);
	do {
		reg = ufs_mtk_read_state(hba);
		state = reg & 0x1f;
		if (state >= 8 && state <= 13) {
			transition = true;
			udelay(50);
		} else if (state == UFS_MTK_IDLE || !transition) {
			return;
		} else {
			cpu_relax();
		}
	} while (ktime_before(ktime_get(), deadline));

	dev_info_ratelimited(hba->dev, "wait idle tmo: 0x%x\n", reg);
}

static void ufs_mtk_auto_hibern8(struct ufs_hba *hba, bool on)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	if (!host || !(hba->capabilities & MASK_AUTO_HIBERN8_SUPPORT) ||
	    !hba->ahit)
		return;
	if (on && host->ahit_on)
		return;

	ufshcd_writel(hba, on ? hba->ahit : 0, REG_AUTO_HIBERNATE_IDLE_TIMER);
	host->ahit_on = on;
	if (!on)
		ufs_mtk_wait_idle_state(hba);
}

static int ufs_mtk_unipro_lpm(struct ufs_hba *hba, bool on)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	int ret;

	ret = ufshcd_dme_set(hba, UIC_ARG_MIB(UFS_MTK_UNIPRO_LPM), on);
	if (!ret || !on)
		host->unipro_lpm = on;
	return ret;
}

static int ufs_mtk_dme_update(struct ufs_hba *hba, u32 attr, u32 clear, u32 set)
{
	u32 val;
	int ret;

	ret = ufshcd_dme_get(hba, UIC_ARG_MIB(attr), &val);
	if (ret)
		return ret;
	return ufshcd_dme_set(hba, UIC_ARG_MIB(attr), (val & ~clear) | set);
}

static int ufs_mtk_link_startup_notify(struct ufs_hba *hba,
				       enum ufs_notify_change_status status)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	unsigned long flags;
	u32 version;
	int ret;

	if (status == PRE_CHANGE) {
		if (!host->generation) {
			host->generation = 2;
			ret = ufshcd_dme_get(hba, UIC_ARG_MIB(PA_LOCALVERINFO),
					     &version);
			if (!ret && version >= 5)
				host->generation = 3;
		}

		ufs_mtk_auto_hibern8(hba, false);
		ret = ufs_mtk_unipro_lpm(hba, false);
		if (ret)
			return ret;
		ret = ufshcd_dme_set(hba, UIC_ARG_MIB(PA_LOCAL_TX_LCC_ENABLE), 0);
		if (ret)
			return ret;
		return ufs_mtk_dme_update(hba, UFS_MTK_UNIPRO_CG, BIT(6), 0);
	}
	if (status != POST_CHANGE)
		return -EINVAL;

	/* Clock gating attributes are best effort after link startup. */
	ufs_mtk_dme_update(hba, UFS_MTK_UNIPRO_CG, 0, 0xd);
	ufs_mtk_dme_update(hba, UFS_MTK_UNIPRO_D0A1, BIT(5), 0);

	spin_lock_irqsave(hba->host->host_lock, flags);
	if (hba->capabilities & MASK_AUTO_HIBERN8_SUPPORT) {
		hba->ahit = UFS_MTK_AHIT_10_MS;
		ufs_mtk_auto_hibern8(hba, true);
	}
	if (ufshcd_is_clkgating_allowed(hba))
		hba->clk_gating.delay_ms = 15;
	spin_unlock_irqrestore(hba->host->host_lock, flags);
	return 0;
}

static int ufs_mtk_pwr_change_notify(struct ufs_hba *hba,
				     enum ufs_notify_change_status status,
				     struct ufs_pa_layer_attr *max,
				     struct ufs_pa_layer_attr *req)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	u32 gear;
	int ret = 0;

	if (status == POST_CHANGE)
		return 0;
	if (status != PRE_CHANGE)
		return -EINVAL;
	if (max->pwr_rx != FAST_MODE) {
		ret = -ENOTSUPP;
		goto set_pa;
	}

	gear = min(max->gear_rx, max->gear_tx);
	req->gear_rx = min_t(u32, gear, UFS_MTK_MAX_HS_GEAR);
	req->gear_tx = req->gear_rx;
	req->lane_rx = min_t(u32, max->lane_rx, 2);
	req->lane_tx = min_t(u32, max->lane_tx, 2);
	req->pwr_rx = FAST_MODE;
	req->pwr_tx = FAST_MODE;
	req->hs_rate = PA_HS_MODE_B;

set_pa:
	if (host->generation >= 3)
		ufshcd_dme_set(hba, UIC_ARG_MIB(UFS_MTK_PA_15D4),
			       req->gear_tx == UFS_MTK_MAX_HS_GEAR ? 1 : 3);
	return ret;
}

static void ufs_mtk_set_dev_info(struct ufs_hba *hba, u16 manufacturer,
				 u32 gate_us)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	host->manufacturer = manufacturer;
	host->device_gate_us = gate_us;
	/* mt8183 cfg bit 2 and the ANY_VENDOR/ANY_MODEL fixup at +0x1a8d790. */
	hba->dev_quirks |= UFS_DEVICE_QUIRK_VCC_ALWAYS_ON;
}

static int ufs_mtk_apply_dev_quirks(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	switch (host->manufacturer) {
	case UFS_VENDOR_SAMSUNG:
		ufshcd_dme_set(hba, UIC_ARG_MIB(PA_TACTIVATE), 6);
		ufshcd_dme_set(hba, UIC_ARG_MIB(PA_HIBERN8TIME), 10);
		host->ungate_us = 32;
		host->gate_us = 1;
		break;
	case UFS_VENDOR_TOSHIBA:
		host->ungate_us = 32;
		host->gate_us = 100;
		break;
	case UFS_VENDOR_SKHYNIX:
		host->ungate_us = 30;
		host->gate_us = 30;
		break;
	default:
		return 0;
	}

	if (host->device_gate_us)
		host->gate_us = host->device_gate_us;
	return 0;
}

static int ufs_mtk_suspend(struct ufs_hba *hba, enum ufs_pm_op op)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	int ret;

	if (ufshcd_is_link_active(hba))
		return 0;

	if (ufshcd_is_link_hibern8(hba)) {
		ret = ufs_mtk_unipro_lpm(hba, true);
		if (ret)
			goto restore;
	}
	ret = ufs_mtk_mphy_power_on(host, false);
	if (!ret)
		return 0;

restore:
	if (ufshcd_is_link_hibern8(hba))
		ufs_mtk_unipro_lpm(hba, false);
	return -EAGAIN;
}

static int ufs_mtk_resume(struct ufs_hba *hba, enum ufs_pm_op op)
{
	return ufs_mtk_mphy_power_on(ufshcd_get_variant(hba), true);
}

static int ufs_mtk_pm_link(struct ufs_hba *hba, bool resume)
{
	/* Restore the retained link after HCE and before DME_HIBER_EXIT. */
	if (resume)
		return ufs_mtk_unipro_lpm(hba, false);

	ufs_mtk_auto_hibern8(hba, false);
	if (ufs_mtk_wait_link_state(hba, UFS_MTK_LINK_ACTIVE, 100))
		return -EAGAIN;
	return 0;
}

static int ufs_mtk_init(struct ufs_hba *hba)
{
	struct device *dev = hba->dev;
	struct ufs_mtk_host *host = container_of(hba->vops,
						struct ufs_mtk_host, vops);
	int ret;

	host->mphy = devm_of_phy_get_by_index(dev, dev->of_node, 0);
	if (IS_ERR(host->mphy)) {
		if (PTR_ERR(host->mphy) != -ENODEV)
			return PTR_ERR(host->mphy);
		host->mphy = NULL;
	}

	of_property_read_u32(dev->of_node, "mediatek,refclk_ctrl",
			     &host->refclk_ctrl);

	if (host->mphy) {
		host->va09 = devm_regulator_get_optional(dev, "va09");
		if (IS_ERR(host->va09)) {
			if (PTR_ERR(host->va09) != -ENODEV)
				return PTR_ERR(host->va09);
			host->va09 = NULL;
		}
	}

	hba->caps |= UFSHCD_CAP_CLK_GATING | UFSHCD_CAP_RPM_AUTOSUSPEND;
	host->ahit_on = true;
	ufshcd_set_variant(hba, host);
	ret = ufs_mtk_mphy_power_on(host, true);
	if (ret)
		goto clear;
	ret = ufs_mtk_setup_clocks(hba, true, POST_CHANGE);
	if (!ret)
		return 0;

	ufs_mtk_mphy_power_on(host, false);
clear:
	ufshcd_set_variant(hba, NULL);
	return ret;
}

static void ufs_mtk_exit(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	if (!host)
		return;
	if (host->clocks_on) {
		ufs_mtk_setup_ref_clk(hba, false);
		phy_power_off(host->mphy);
	}
	ufs_mtk_mphy_power_on(host, false);
	ufshcd_set_variant(hba, NULL);
}

static struct ufs_hba_variant_ops ufs_hba_mtk_vops = {
	.name			= "mediatek.ufshci",
	.init			= ufs_mtk_init,
	.exit			= ufs_mtk_exit,
	.setup_clocks		= ufs_mtk_setup_clocks,
	.hce_enable_notify	= ufs_mtk_hce_enable_notify,
	.wait_hce		= ufs_mtk_wait_hce,
	.link_startup_notify	= ufs_mtk_link_startup_notify,
	.pwr_change_notify	= ufs_mtk_pwr_change_notify,
	.auto_hibern8		= ufs_mtk_auto_hibern8,
	.set_dev_info		= ufs_mtk_set_dev_info,
	.apply_dev_quirks	= ufs_mtk_apply_dev_quirks,
	.suspend		= ufs_mtk_suspend,
	.resume			= ufs_mtk_resume,
	.pm_link		= ufs_mtk_pm_link,
};

static int ufs_mtk_probe(struct platform_device *pdev)
{
	struct ufs_mtk_host *host;
	struct resource *res;
	int ret;

	if (ufs_mtk_get_boot_type() != UFS_MTK_BOOT_UFS)
		return -ENODEV;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < UFS_MTK_REG_STATE + sizeof(u32))
		return -EINVAL;

	/* Resolve deferral before the generic probe can enable or unwind
	 * VCC. Pass the host through the per-instance variant ops.
	 */
	host = devm_kzalloc(&pdev->dev, sizeof(*host), GFP_KERNEL);
	if (!host)
		return -ENOMEM;
	host->lk_handoff = of_machine_is_compatible("mediatek,MT6877");
	ret = ufs_mtk_get_resets(&pdev->dev, host);
	if (ret)
		return ret;
	host->vops = ufs_hba_mtk_vops;
	return ufshcd_pltfrm_init(pdev, &host->vops);
}

static int ufs_mtk_remove(struct platform_device *pdev)
{
	struct ufs_hba *hba = platform_get_drvdata(pdev);

	pm_runtime_get_sync(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
	ufshcd_remove(hba);
	pm_runtime_put_noidle(&pdev->dev);
	ufshcd_dealloc_host(hba);
	return 0;
}

static const struct of_device_id ufs_mtk_of_match[] = {
	{ .compatible = "mediatek,mt8183-ufshci" },
	{ }
};
MODULE_DEVICE_TABLE(of, ufs_mtk_of_match);

static const struct dev_pm_ops ufs_mtk_pm_ops = {
	.suspend = ufshcd_pltfrm_suspend,
	.resume = ufshcd_pltfrm_resume,
	.runtime_suspend = ufshcd_pltfrm_runtime_suspend,
	.runtime_resume = ufshcd_pltfrm_runtime_resume,
	.runtime_idle = ufshcd_pltfrm_runtime_idle,
};

static struct platform_driver ufs_mtk_pltform = {
	.probe = ufs_mtk_probe,
	.remove = ufs_mtk_remove,
	.shutdown = ufshcd_pltfrm_shutdown,
	.driver = {
		.name = "ufshcd-mtk",
		.of_match_table = ufs_mtk_of_match,
		.pm = &ufs_mtk_pm_ops,
	},
};
module_platform_driver(ufs_mtk_pltform);

MODULE_DESCRIPTION("MediaTek MT6877 UFS boot controller");
MODULE_LICENSE("GPL v2");
