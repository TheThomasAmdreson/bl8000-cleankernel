// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * BL8000 adaptation of MD1-only ECCCI registration, SPI 110 and the
 * first-start sequence. CCIF SPI 238/239 are exclusively HIF-owned.
 */
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/soc/mediatek/mt6877-md.h>
#include "modem_sys.h"
#include "md_sys1_platform.h"
#include "bl8000-lk.h"

static int probe_status = -ENODEV;
static bool registered;

static irqreturn_t md_cd_wdt_isr(int irq, void *data)
{
	struct ccci_modem *md = data;

	if (atomic_xchg(&md->wdt_enabled, 0)) {
		disable_irq_nosync(irq);
		bl8000_md_request_stop(-ETIMEDOUT);
	}
	return IRQ_HANDLED;
}

/* BL8000 Image +8cdce4, +8cd8ac. The platform device itself does
 * not own a wakeup source. Keep the peer hold separate from IRQ wake.
 */
static void md1_unregister_peer(void *data)
{
	wakeup_source_unregister(data);
}

int md_fsm_exp_info(int id, unsigned int bits)
{
	struct ccci_modem *md = ccci_md_get_modem_by_id(id);

	if (!md || id != MD_SYS1)
		return -ENODEV;
	if (bits & BIT(AP_MD_PEER_WAKEUP)) {
		struct md_sys1_info *priv = (void *)md->private_data;

		__pm_wakeup_event(priv->peer_wake_lock, 1000);
	}
	if (bits & BIT(D2H_EXCEPTION_INIT))
		bl8000_md_request_stop(-EREMOTEIO);
	else if (bits & BIT(AP_MD_SEQ_ERROR))
		bl8000_md_request_stop(-EILSEQ);
	return 0;
}

static int probe_md1(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ccci_dev_cfg cfg;
	struct ccci_modem *md;
	struct md_sys1_info *priv;
	struct md_hw_info *hw;
	int ret;

	if (modem_sys[MD_SYS1] || dev->platform_data)
		return -EBUSY;
	md = devm_kzalloc(dev, sizeof(*md), GFP_KERNEL);
	hw = devm_kzalloc(dev, sizeof(*hw), GFP_KERNEL);
	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!md || !hw || !priv)
		return -ENOMEM;
	ret = md_cd_get_modem_hw_info(pdev, &cfg, hw);
	if (ret)
		return ret;
	if (cfg.index || hw->md_gen != MD_GENERATION || !hw->plat_ptr ||
	    !hw->plat_ptr->remap_md_reg || !hw->plat_ptr->start_platform ||
	    !hw->plat_ptr->power_on || !hw->plat_ptr->let_md_go ||
	    !hw->plat_ptr->power_off)
		return -ENODEV;
	md->index = cfg.index;
	md->per_md_data.md_capability = cfg.capability;
	md->private_data = (unsigned char *)priv;
	md->plat_dev = pdev;
	md->hw_info = hw;
	md->hif_flag = BIT(CCIF_HIF_ID) | BIT(DPMAIF_HIF_ID);
	priv->ap_ccif_base = (void __iomem *)hw->ap_ccif_base;
	priv->md_ccif_base = (void __iomem *)hw->md_ccif_base;
	md->md_wdt_irq_id = hw->md_wdt_irq_id;
	md->md_wdt_irq_flags = hw->md_wdt_irq_flags;
	/* Register before publishing md or accepting any CCIF interrupt. */
	ret = snprintf(priv->peer_wakelock_name,
		       sizeof(priv->peer_wakelock_name),
		       "md%d_cldma_peer", md->index + 1);
	if (ret <= 0 || ret >= (int)sizeof(priv->peer_wakelock_name))
		return -EINVAL;
	priv->peer_wake_lock = wakeup_source_register(NULL,
						     priv->peer_wakelock_name);
	if (!priv->peer_wake_lock)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, md1_unregister_peer,
				       priv->peer_wake_lock);
	if (ret)
		return ret;
	ret = ccci_platform_init(md);
	if (ret)
		return ret;
	ret = bl8000_md_config(md);
	if (ret)
		return ret;
	/* The only lifetime mapping is owned by this built-in device.
	 * No kobject exposes its raw contents or an arbitrary boot image. */
	dev->platform_data = md;
	smp_store_release(&modem_sys[MD_SYS1], md);
	return 0;
}

static int ccci_modem_probe(struct platform_device *pdev)
{
	probe_status = probe_md1(pdev);
	/* Deferred probes must not map a modem after permission was revoked.
	 * A fresh explicit prepare can retry after providers are bound. */
	return probe_status == -EPROBE_DEFER ? -EAGAIN : probe_status;
}

static const struct dev_pm_ops md_pm = {
	.suspend = ccci_modem_pm_suspend,
	.resume = ccci_modem_pm_resume,
	.suspend_noirq = ccci_modem_suspend_noirq,
	.resume_noirq = ccci_modem_resume_noirq,
};

static const struct of_device_id md_match[] = {
	{ .compatible = "mediatek,mddriver" },
	{}
};

static struct platform_driver md_driver = {
	.probe = ccci_modem_probe,
	.shutdown = ccci_modem_shutdown,
	.driver = {
		.name = "bl8000-md1",
		.of_match_table = md_match,
		.suppress_bind_attrs = true,
		.pm = &md_pm,
	},
};

int bl8000_md_register(void)
{
	int ret;

	if (registered)
		return 0;
	ret = ccci_subsys_bm_init();
	if (ret)
		return ret;
	probe_status = -ENODEV;
	ret = platform_driver_register(&md_driver);
	if (ret)
		return ret;
	if (probe_status || !modem_sys[MD_SYS1]) {
		platform_driver_unregister(&md_driver);
		return probe_status ?: -ENODEV;
	}
	registered = true;
	return 0;
}

static bool wdt_owned;

int bl8000_md_run(const char **path)
{
	struct ccci_modem *md = ccci_md_get_modem_by_id(0);
	const struct ccci_plat_ops *ops;
	int ret;

	*path = "entry";
	mt6877_md_power_begin(md);
	if (!md || bl8000_md_start_permit(0))
		return -ENODEV;
	if (wdt_owned)
		return -EBUSY;
	ops = md->hw_info->plat_ptr;
	*path = "remap";
	ret = ops->remap_md_reg(md);
	if (ret)
		return ret;
	/* Request only for this start, keep masked until boot handoff. */
	*path = "wdt-irq";
	irq_set_status_flags(md->md_wdt_irq_id, IRQ_NOAUTOEN);
	ret = request_irq(md->md_wdt_irq_id, md_cd_wdt_isr,
			  md->md_wdt_irq_flags, "bl8000-md-wdt", md);
	irq_clear_status_flags(md->md_wdt_irq_id, IRQ_NOAUTOEN);
	if (ret)
		return ret;
	/* Image +8ce67c..+8ce68c. Unlike the factory lifetime IRQ, this
	 * driver must balance its wake reference on each explicit stop.
	 */
	*path = "wdt-wake";
	ret = enable_irq_wake(md->md_wdt_irq_id);
	if (ret) {
		free_irq(md->md_wdt_irq_id, md);
		return ret;
	}
	wdt_owned = true;
	if (md->per_md_data.config.setting & MD_SETTING_FIRST_BOOT) {
		*path = "handoff";
		ccci_md_clear_smem(0, 1);
		ret = ops->start_platform(md);
		if (ret)
			return ret;
		md->per_md_data.config.setting &= ~MD_SETTING_FIRST_BOOT;
	}
	*path = "check-on";
	ret = bl8000_md_start_permit(0);
	if (!ret) {
		*path = "power-on";
		ret = ops->power_on(md);
	}
	if (ret)
		return ret;
	atomic_set(&md->reset_on_going, 0);
	*path = "release";
	ret = ops->let_md_go(md);
	if (ret)
		return ret;
	atomic_set(&md->wdt_enabled, 1);
	enable_irq(md->md_wdt_irq_id);
	*path = "running";
	return bl8000_md_start_permit(0);
}

/* Caller has withdrawn start permission and serialized control traffic.
 * No clocks are released while the DMA engine might own a buffer. */
int bl8000_md_stop(void)
{
	struct ccci_modem *md = ccci_md_get_modem_by_id(0);
	int ret, wake_err = 0;

	if (!md)
		return -ENODEV;
	/* A failed disarm retains the IRQ for stop-incomplete retry.
	 * Still drain and power off, even if wake bookkeeping failed.
	 */
	if (wdt_owned) {
		/* Even a failed wake disarm must leave the line masked before
		 * the HIF and MD domains go away. The ISR can mask it first.
		 */
		if (atomic_xchg(&md->wdt_enabled, 0))
			disable_irq(md->md_wdt_irq_id);
		else
			synchronize_irq(md->md_wdt_irq_id);
		wake_err = disable_irq_wake(md->md_wdt_irq_id);
		if (!wake_err) {
			free_irq(md->md_wdt_irq_id, md);
			wdt_owned = false;
		}
	}
	ret = bl8000_hif_quiesce(0);
	/* A masked line may still own a wake reference. That prevents
	 * suspend and the next session but must not strand a powered MD
	 * once all HIF workers and DMA have actually stopped. */
	if (ret && !bl8000_hif_quiesced())
		return ret;
	wake_err = wake_err ?: ret;
	ret = md->hw_info->plat_ptr->power_off(md, 0);
	if (!ret)
		atomic_set(&md->reset_on_going, 1);
	return ret ?: wake_err;
}
