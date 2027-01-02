// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020 MediaTek Inc.
 * BL8000 MT6877 Wi-Fi client of the CONNSYS domain.
 * Single board, one built-in owner, no Android character devices.
 */
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "mt6877.h"

enum cn_reset_phase {
	CN_IDLE,
	CN_QUEUED,
	CN_PRE,
	CN_POST,
};

/*
 * power_lock serialises all physical transitions and EMI copies.
 * state_lock publishes the active interval to IRQ-safe users. Acquire
 * it last. Callbacks and cancellation run without power_lock or state_lock.
 * reset_admin serialises cancellations. The pair is copied under
 * state_lock, registration never blocks an outstanding callback.
 */
static DEFINE_MUTEX(power_lock);
static DEFINE_SPINLOCK(state_lock);
static DEFINE_MUTEX(reset_admin);
static struct mt6877_conn *live;
static struct whole_chip_rst_cb reset_ops;
static enum cn_reset_phase phase;
static bool registered, cancelled, draining, oc_pending;
static u32 stops, expected_stop, cancellation;
static int reset_status = -ENODATA;

static void cn_recover(struct work_struct *work);
static DECLARE_WORK(reset_work, cn_recover);
static DECLARE_WORK(oc_work, cn_recover);

static bool cn_in_callback(void)
{
	return current_work() == &reset_work || current_work() == &oc_work;
}

/* Called with the VCN13 provider lock held. Do not enter the power
 * sequence here. The ordered queue prevents two concurrent WLAN
 * teardown callbacks in a reset/over-current race.
 */
void mt6877_conn_overcurrent(struct mt6877_conn *c)
{
	unsigned long flags;

	spin_lock_irqsave(&state_lock, flags);
	if (READ_ONCE(c->oc))
		goto out;
	WRITE_ONCE(c->oc, true);
	if (live != c || c->closing || draining || cancelled)
		goto out;
	if (!c->active) {
		reset_status = -EIO;
		goto out;
	}
	if (phase == CN_PRE)
		goto out; /* The running pre must already stop; forbid post. */
	reset_status = -EBUSY;
	if (registered && reset_ops.pre_whole_chip_rst &&
	    queue_work(c->queue, &oc_work)) {
		oc_pending = true;
		reset_status = -EINPROGRESS;
	}
out:
	spin_unlock_irqrestore(&state_lock, flags);
}

void conninfra_get_phy_addr(phys_addr_t *addr, unsigned int *size)
{
	unsigned long flags;
	struct mt6877_conn *c;

	spin_lock_irqsave(&state_lock, flags);
	c = live;
	if (addr)
		*addr = c && !c->closing ? c->emi : 0;
	if (size)
		*size = c && !c->closing ? c->size : 0;
	spin_unlock_irqrestore(&state_lock, flags);
}
EXPORT_SYMBOL_GPL(conninfra_get_phy_addr);

static int cn_bus(bool hang)
{
	unsigned long flags;
	unsigned int n;
	u32 generation = 0;
	int ret;

	for (n = 0; n < 4; n++) {
		spin_lock_irqsave(&state_lock, flags);
		if (!n)
			generation = stops;
		if (hang && phase != CN_IDLE)
			ret = CONNINFRA_ERR_RST_ONGOING;
		else if (!live || live->closing || !live->active ||
			 live->suspended || generation != stops)
			ret = -EHOSTDOWN;
		else
			ret = mt6877_conn_bus_status(live);
		spin_unlock_irqrestore(&state_lock, flags);

		if (ret != CONNINFRA_AP2CONN_CLK_ERR ||
		    irqs_disabled() || in_atomic() || n == 3)
			break;
		udelay(1000);
	}
	/* +0x11b84 distinguishes an idle OFF clock from an actual
	 * timeout. A stopped clock alone must not schedule a reset.
	 */
	if (hang && ret == CONNINFRA_AP2CONN_CLK_ERR)
		return 0;
	return ret;
}

int conninfra_reg_readable(void)
{
	return cn_bus(false) == 0;
}
EXPORT_SYMBOL_GPL(conninfra_reg_readable);

int conninfra_is_bus_hang(void)
{
	return cn_bus(true);
}
EXPORT_SYMBOL_GPL(conninfra_is_bus_hang);

int conninfra_pwr_on(enum consys_drv_type drv_type)
{
	struct mt6877_conn *c;
	unsigned long flags;
	u32 starting;
	int ret = 0;

	if (drv_type != CONNDRV_TYPE_WIFI)
		return -EOPNOTSUPP;
	mutex_lock(&power_lock);
	spin_lock_irqsave(&state_lock, flags);
	c = live;
	starting = cancellation;
	if (!c || c->closing)
		ret = -ENODEV;
	else if (draining || (phase != CN_IDLE &&
		 (phase != CN_POST || cancelled)))
		ret = CONNINFRA_ERR_RST_ONGOING;
	else if (c->suspended)
		ret = -EBUSY;
	else if (c->fault || READ_ONCE(c->oc))
		ret = -EIO;
	spin_unlock_irqrestore(&state_lock, flags);
	if (ret || !c || c->active)
		goto out;

	ret = mt6877_conn_start(c);
	if (ret)
		goto out;
	spin_lock_irqsave(&state_lock, flags);
	if (draining || starting != cancellation ||
	    (phase == CN_POST && cancelled))
		ret = -ECANCELED;
	else if (READ_ONCE(c->oc))
		ret = -EIO;
	else {
		c->fw_step = 0;
		c->fw_eea = false;
		c->active = true;
		cancelled = false;
	}
	spin_unlock_irqrestore(&state_lock, flags);
	if (ret) {
		if (mt6877_conn_stop(c))
			c->fault = true;
	}
out:
	mutex_unlock(&power_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(conninfra_pwr_on);

int conninfra_pwr_off(enum consys_drv_type drv_type)
{
	struct mt6877_conn *c;
	unsigned long flags;
	int ret = 0;

	if (drv_type != CONNDRV_TYPE_WIFI)
		return -EOPNOTSUPP;
	mutex_lock(&power_lock);
	c = live;
	if (!c) {
		ret = -ENODEV;
		goto out;
	}
	if (!c->active && !c->fault)
		goto out;
	/* The WLAN owner has already stopped the WM MCU, DMA and IRQs.
	 * Prevent a fresh bus detector from racing clk_disable_unprepare.
	 */
	spin_lock_irqsave(&state_lock, flags);
	c->active = false;
	spin_unlock_irqrestore(&state_lock, flags);
	if (c->commands) {
		iounmap(c->commands);
		c->commands = NULL;
		release_mem_region(c->emi + c->commands_offset, CN_CMD_LEN);
		c->commands_offset = 0;
	}
	ret = mt6877_conn_stop(c);
	c->fault = !!ret;
	if (!ret) {
		spin_lock_irqsave(&state_lock, flags);
		stops++;
		spin_unlock_irqrestore(&state_lock, flags);
	}
out:
	mutex_unlock(&power_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(conninfra_pwr_off);

/* A failed first PG transition can retain a regulator or XO vote
 * even if the caller never obtained ownership of the WM MCU. */
int conninfra_wlan_power_state(void)
{
	struct mt6877_conn *c;
	unsigned int i;
	int ret = 0;

	mutex_lock(&power_lock);
	c = live;
	if (!c || c->closing)
		ret = -ENODEV;
	else if (c->active)
		ret = 1;
	else if (c->fault || c->gate || c->gate_failed || c->pins ||
		 c->commands || c->voted)
		ret = -EUCLEAN;
	else
		for (i = 0; i < CN_NR_RAILS; ++i)
			if (c->rail[i].claimed || c->rail[i].enabled) {
				ret = -EUCLEAN;
				break;
			}
	mutex_unlock(&power_lock);
	return ret;
}

int connectivity_export_pmic_ldo_vfe28_lp(unsigned int user, unsigned int mode,
					  unsigned int enable, unsigned int config)
{
	int ret;

	if (user != 8 || mode || enable > 1 || config)
		return -EINVAL;
	mutex_lock(&power_lock);
	if (!live || live->closing)
		ret = -ENODEV;
	else if (enable && (!live->active || live->suspended || live->fault ||
			   READ_ONCE(live->oc)))
		ret = -EHOSTDOWN;
	else
		ret = mt6877_conn_vfe(live, enable);
	mutex_unlock(&power_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(connectivity_export_pmic_ldo_vfe28_lp);

/* wlan_drv_gen4m.ko +0xda59c, .data+0xb488. The caller has checked
 * 0x7c0537fc. No mapping of a firmware-selected arbitrary offset.
 */
int conninfra_wlan_cmd_window(unsigned int offset, size_t len, void __iomem **out)
{
	struct mt6877_conn *c;
	unsigned long flags;
	int ret = -EHOSTDOWN;

	if (!out)
		return -EINVAL;
	*out = NULL;
	if (len != CN_CMD_LEN || !offset || !IS_ALIGNED(offset, sizeof(u32)))
		return -ERANGE;
	mutex_lock(&power_lock);
	spin_lock_irqsave(&state_lock, flags);
	c = live;
	if (c && !c->closing && c->active && !c->suspended && !draining &&
	    !c->fault && !READ_ONCE(c->oc) && !c->commands &&
	    (phase == CN_IDLE || (phase == CN_POST && !cancelled)))
		ret = 0;
	spin_unlock_irqrestore(&state_lock, flags);
	if (!ret) {
		if (offset >= c->size || len > c->size - offset)
			ret = -ERANGE;
		else if (!request_mem_region(c->emi + offset, len, "WIFI-SW-WFDMA"))
			ret = -EBUSY;
		else {
			c->commands = ioremap(c->emi + offset, len);
			if (!c->commands) {
				release_mem_region(c->emi + offset, len);
				ret = -ENOMEM;
			} else {
				c->commands_offset = offset;
				*out = c->commands;
			}
		}
	}
	mutex_unlock(&power_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(conninfra_wlan_cmd_window);

int conninfra_emi_write_fw(unsigned int offset, const void *data, size_t len)
{
	unsigned long flags;
	bool allowed;
	int ret;

	mutex_lock(&power_lock);
	spin_lock_irqsave(&state_lock, flags);
	allowed = live && !live->closing && live->active && !live->suspended &&
		  !live->fault && !READ_ONCE(live->oc) && !draining &&
		  (phase == CN_IDLE || (phase == CN_POST && !cancelled));
	spin_unlock_irqrestore(&state_lock, flags);
	if (allowed)
		ret = mt6877_conn_copy_fw(live, offset, data, len);
	else
		ret = -EHOSTDOWN;
	mutex_unlock(&power_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(conninfra_emi_write_fw);

/* Called from the WLAN fault path. Never retain caller-owned text or
 * print a reason string carrying runtime data. The worker invokes the
 * WMT pair; only the client itself may power-cycle after quiescing.
 */
int conninfra_trigger_whole_chip_rst(enum consys_drv_type drv, char *reason)
{
	unsigned long flags;
	int ret = -EBUSY;

	if (drv != CONNDRV_TYPE_WIFI)
		return -EOPNOTSUPP;
	spin_lock_irqsave(&state_lock, flags);
	if (live && !live->closing && live->active && !live->suspended &&
	    registered && reset_ops.pre_whole_chip_rst &&
	    reset_ops.post_whole_chip_rst && phase == CN_IDLE &&
	    !draining && !cancelled && !READ_ONCE(live->oc)) {
		phase = CN_QUEUED;
		expected_stop = stops + 1;
		if (queue_work(live->queue, &reset_work)) {
			reset_status = -EINPROGRESS;
			ret = 0;
		} else {
			phase = CN_IDLE;
		}
	}
	spin_unlock_irqrestore(&state_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(conninfra_trigger_whole_chip_rst);

static void cn_recover(struct work_struct *work)
{
	static char reason[] = "WLAN fault";
	static char rail[] = "VCN13 over-current";
	bool oc = work == &oc_work;
	struct whole_chip_rst_cb cb;
	unsigned long flags;
	int ret = -EBUSY;

	spin_lock_irqsave(&state_lock, flags);
	if (!registered || draining || cancelled || !live || live->closing)
		goto done;
	if (oc) {
		if (!live->active || !oc_pending || phase != CN_IDLE)
			goto done;
		expected_stop = stops + 1;
	} else if (phase != CN_QUEUED || !live->active || READ_ONCE(live->oc)) {
		goto done;
	}
	cb = reset_ops;
	phase = CN_PRE;
	spin_unlock_irqrestore(&state_lock, flags);

	ret = cb.pre_whole_chip_rst(CONNDRV_TYPE_WIFI, oc ? rail : reason);
	/* A callback return alone is insufficient. Require a complete
	 * pwr_off edge belonging to this request and a clean hardware
	 * teardown. Never force a reset under running DMA.
	 */
	mutex_lock(&power_lock);
	spin_lock_irqsave(&state_lock, flags);
	if (ret || !live || live->closing || live->active || live->gate ||
	    live->gate_failed || live->voted || live->pins || live->fault ||
	    live->suspended || cancelled || draining || phase != CN_PRE ||
	    stops != expected_stop) {
		ret = cancelled || draining ? -ECANCELED : -EBUSY;
	} else if (oc || READ_ONCE(live->oc)) {
		ret = -EIO; /* Verified stop. Never post or restart after OC. */
	} else {
		phase = CN_POST;
	}
	spin_unlock_irqrestore(&state_lock, flags);
	mutex_unlock(&power_lock);
	if (!ret && conninfra_reset_stop_only())
		ret = -EIO;
	if (!ret)
		ret = cb.post_whole_chip_rst();

	spin_lock_irqsave(&state_lock, flags);
	if (cancelled || draining)
		ret = -ECANCELED;
	else if (!ret && (!live || !live->active || stops != expected_stop))
		ret = -EIO;
done:
	if (oc)
		oc_pending = false;
	if (!oc_pending)
		reset_status = ret;
	phase = CN_IDLE;
	spin_unlock_irqrestore(&state_lock, flags);
	if (ret && ret != -ECANCELED)
		pr_warn_ratelimited("BL8000 WLAN recovery stopped (%d)\n", ret);
}

bool conninfra_reset_stop_only(void)
{
	unsigned long flags;
	bool stop;

	spin_lock_irqsave(&state_lock, flags);
	stop = !live || live->closing || READ_ONCE(live->oc) ||
	       cancelled || draining || !registered;
	spin_unlock_irqrestore(&state_lock, flags);
	return stop;
}
EXPORT_SYMBOL_GPL(conninfra_reset_stop_only);

int conninfra_reset_status(void)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&state_lock, flags);
	ret = phase != CN_IDLE || oc_pending ? -EINPROGRESS : reset_status;
	spin_unlock_irqrestore(&state_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(conninfra_reset_status);

static void cn_drain(bool unregister)
{
	unsigned long flags;

	/* No WMT/Gen4m callback lock may be held on entry. */
	mutex_lock(&reset_admin);
	spin_lock_irqsave(&state_lock, flags);
	draining = true;
	cancellation++;
	cancelled = true;
	spin_unlock_irqrestore(&state_lock, flags);
	cancel_work_sync(&reset_work);
	cancel_work_sync(&oc_work);
	spin_lock_irqsave(&state_lock, flags);
	if (phase != CN_IDLE || oc_pending)
		reset_status = -ECANCELED;
	oc_pending = false;
	phase = CN_IDLE;
	if (unregister) {
		registered = false;
		memset(&reset_ops, 0, sizeof(reset_ops));
	}
	draining = false;
	spin_unlock_irqrestore(&state_lock, flags);
	mutex_unlock(&reset_admin);
}

void conninfra_cancel_whole_chip_rst(void)
{
	unsigned long flags;

	if (cn_in_callback()) {
		spin_lock_irqsave(&state_lock, flags);
		cancellation++;
		cancelled = true;
		spin_unlock_irqrestore(&state_lock, flags);
		return;
	}
	cn_drain(false);
}
EXPORT_SYMBOL_GPL(conninfra_cancel_whole_chip_rst);

int conninfra_sub_drv_ops_register(enum consys_drv_type type,
				  struct sub_drv_ops_cb *cb)
{
	unsigned long flags;
	int ret = 0;

	if (type != CONNDRV_TYPE_WIFI || !cb)
		return -EINVAL;
	if (!!cb->rst_cb.pre_whole_chip_rst != !!cb->rst_cb.post_whole_chip_rst)
		return -EINVAL;
	if (cn_in_callback())
		return -EDEADLK;
	spin_lock_irqsave(&state_lock, flags);
	if (registered || draining || oc_pending || phase != CN_IDLE)
		ret = -EBUSY;
	else {
		/* The caller passes a stack structure. The single-user
		 * profile does PHY FORCE_CAL in the normal WLAN init path,
		 * without Android pre-cal, thermal or time-sync workers.
		 */
		reset_ops = cb->rst_cb;
		registered = true;
	}
	spin_unlock_irqrestore(&state_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(conninfra_sub_drv_ops_register);

int conninfra_sub_drv_ops_unregister(enum consys_drv_type type)
{
	if (type != CONNDRV_TYPE_WIFI)
		return -EINVAL;
	if (cn_in_callback())
		return -EDEADLK;
	cn_drain(true);
	return 0;
}
EXPORT_SYMBOL_GPL(conninfra_sub_drv_ops_unregister);

static int cn_suspend(struct device *dev)
{
	struct mt6877_conn *c = dev_get_drvdata(dev);
	unsigned long flags;
	int ret = -EBUSY;

	/* There is no proven autonomous WoWLAN path. Refuse an active
	 * domain instead of relying on unverified register retention.
	 */
	if (!mutex_trylock(&power_lock))
		return -EBUSY;
	spin_lock_irqsave(&state_lock, flags);
	if (live == c && !c->closing && !c->active && !c->fault &&
	    !c->gate && !c->gate_failed && !c->voted && !c->pins &&
	    phase == CN_IDLE && !draining && !oc_pending) {
		c->suspended = true;
		ret = 0;
	}
	spin_unlock_irqrestore(&state_lock, flags);
	mutex_unlock(&power_lock);
	return ret;
}

static int cn_resume(struct device *dev)
{
	struct mt6877_conn *c = dev_get_drvdata(dev);
	unsigned long flags;

	mutex_lock(&power_lock);
	spin_lock_irqsave(&state_lock, flags);
	c->suspended = false;
	spin_unlock_irqrestore(&state_lock, flags);
	mutex_unlock(&power_lock);
	return 0;
}

static SIMPLE_DEV_PM_OPS(cn_pm, cn_suspend, cn_resume);

static int cn_buffer_link(struct device *dev)
{
	struct platform_device *provider;
	struct device_node *node;
	int ret = -EPROBE_DEFER;

	node = of_find_node_by_path("/pmic_clock_buffer_ctrl");
	if (!node || !of_device_is_available(node) ||
	    !of_device_is_compatible(node, "mediatek,pmic_clock_buffer")) {
		of_node_put(node);
		return -ENODEV;
	}
	provider = of_find_device_by_node(node);
	of_node_put(node);
	if (!provider)
		return ret;
	device_lock(&provider->dev);
	if (device_is_bound(&provider->dev) && platform_get_drvdata(provider)) {
		ret = device_link_add(dev, &provider->dev,
				      DL_FLAG_AUTOREMOVE_CONSUMER) ? 0 : -ENODEV;
	}
	device_unlock(&provider->dev);
	put_device(&provider->dev);
	return ret;
}

static int cn_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6877_conn *c;
	unsigned long flags;
	int ret;

	c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->dev = dev;
	ret = cn_buffer_link(dev);
	if (ret)
		return ret;
	ret = mt6877_conn_pmic_probe(c);
	if (ret)
		return ret;
	c->queue = alloc_ordered_workqueue("bl8000-wlan-recover", WQ_MEM_RECLAIM);
	if (!c->queue)
		return -ENOMEM;
	mutex_lock(&power_lock);
	ret = live ? -EBUSY : mt6877_conn_map(c);
	if (!ret) {
		platform_set_drvdata(pdev, c);
		spin_lock_irqsave(&state_lock, flags);
		live = c;
		reset_status = READ_ONCE(c->oc) ? -EIO : -ENODATA;
		spin_unlock_irqrestore(&state_lock, flags);
	}
	mutex_unlock(&power_lock);
	if (ret)
		destroy_workqueue(c->queue);
	return ret;
}

/* Static BL8000 DT, built-in driver, no manual unbind. Never issue a
 * forced shutdown from a supplier remove while a client could own DMA.
 */
static int cn_remove(struct platform_device *pdev)
{
	struct mt6877_conn *c = platform_get_drvdata(pdev);
	unsigned long flags;

	mutex_lock(&power_lock);
	spin_lock_irqsave(&state_lock, flags);
	c->closing = true;
	spin_unlock_irqrestore(&state_lock, flags);
	mutex_unlock(&power_lock);
	cn_drain(true);
	mutex_lock(&power_lock);
	if (c->active || c->gate || c->gate_failed || c->fault)
		dev_err(c->dev, "supplier removed before WLAN quiesce\n");
	spin_lock_irqsave(&state_lock, flags);
	live = NULL;
	stops++;
	spin_unlock_irqrestore(&state_lock, flags);
	mutex_unlock(&power_lock);
	destroy_workqueue(c->queue);
	return 0;
}

static const struct of_device_id cn_match[] = {
	{ .compatible = "mediatek,mt6877-consys" },
	{}
};
MODULE_DEVICE_TABLE(of, cn_match);

static struct platform_driver cn_driver = {
	.probe = cn_probe,
	.remove = cn_remove,
	.driver = {
		.name = "bl8000-conninfra",
		.of_match_table = cn_match,
		.suppress_bind_attrs = true,
		.pm = &cn_pm,
	},
};

builtin_platform_driver(cn_driver);
MODULE_DESCRIPTION("BL8000 MT6877 WLAN connectivity domain");
MODULE_LICENSE("GPL v2");
