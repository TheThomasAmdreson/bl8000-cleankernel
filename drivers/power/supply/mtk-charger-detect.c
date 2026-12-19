// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 MediaTek external charger detection for Type-C sink mode.
 * Image +0xd65a44..+0xd66af0, +0x1bfd814..+0x1bfd920.
 */
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/power/mt6360-bc12.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/usb/mt6877-tcpc.h>
#include <asm/unaligned.h>

struct mt_charger {
	struct device *dev;
	struct power_supply *primary, *charger, *ac, *usb;
	struct notifier_block tcpc;
	struct task_struct *task;
	wait_queue_head_t wait;
	struct mutex lock;
	struct work_struct poweroff;
	atomic_t event;
	bool attached;
	bool reset;
	bool armed;
	bool online;
	bool kpoc;
	enum mt6360_charger_type type;
};

static enum power_supply_property charger_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
};

static enum power_supply_property usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_CURRENT_MAX,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
};

static int mt_charger_get_property(struct power_supply *psy,
				    enum power_supply_property prop,
				    union power_supply_propval *val)
{
	struct mt_charger *mt = power_supply_get_drvdata(psy);
	enum mt6360_charger_type type;

	/* Pair with CHARGE_TYPE publication after the primary was updated. */
	mutex_lock(&mt->lock);
	type = mt->type;
	mutex_unlock(&mt->lock);
	switch (prop) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = type != MT6360_CHARGER_UNKNOWN;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		val->intval = type;
		break;
	case POWER_SUPPLY_PROP_USB_TYPE:
		/* Jump table +0x1aa41a0. */
		switch (type) {
		case MT6360_STANDARD_HOST:
			val->intval = POWER_SUPPLY_USB_TYPE_SDP;
			break;
		case MT6360_CHARGING_HOST:
			val->intval = POWER_SUPPLY_USB_TYPE_CDP;
			break;
		case MT6360_NONSTANDARD_CHARGER:
		case MT6360_STANDARD_CHARGER:
			val->intval = POWER_SUPPLY_USB_TYPE_DCP;
			break;
		default:
			val->intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		}
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int mt_ac_get_property(struct power_supply *psy,
			       enum power_supply_property prop,
			       union power_supply_propval *val)
{
	struct mt_charger *mt = power_supply_get_drvdata(psy);
	enum mt6360_charger_type type = READ_ONCE(mt->type);

	if (prop != POWER_SUPPLY_PROP_ONLINE)
		return -EINVAL;
	val->intval = type != MT6360_CHARGER_UNKNOWN &&
		type != MT6360_STANDARD_HOST && type != MT6360_CHARGING_HOST;
	return 0;
}

static int mt_usb_get_property(struct power_supply *psy,
				enum power_supply_property prop,
				union power_supply_propval *val)
{
	struct mt_charger *mt = power_supply_get_drvdata(psy);
	enum mt6360_charger_type type = READ_ONCE(mt->type);

	switch (prop) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = type == MT6360_STANDARD_HOST ||
			type == MT6360_CHARGING_HOST;
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		val->intval = 500000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		val->intval = 5000000;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

/* Only an explicit charging-only boot mode enables the unplug shutdown.
 * Run after the detector dropped its device lock and recheck attachment.
 */
static void tcpc_power_off_work_handler(struct work_struct *work)
{
	struct mt_charger *mt = container_of(work, struct mt_charger, poweroff);
	bool unplugged;

	mutex_lock(&mt->lock);
	unplugged = !mt->attached && !mt->online;
	mutex_unlock(&mt->lock);
	if (READ_ONCE(mt->kpoc) && unplugged && system_state == SYSTEM_RUNNING)
		kernel_power_off();
}

static int mt_charger_set_property(struct power_supply *psy,
				    enum power_supply_property prop,
				    const union power_supply_propval *val)
{
	struct mt_charger *mt = power_supply_get_drvdata(psy);

	switch (prop) {
	case POWER_SUPPLY_PROP_ONLINE:
		mutex_lock(&mt->lock);
		mt->online = mt->armed && !!val->intval;
		if (mt->kpoc && !val->intval && !mt->attached)
			schedule_work(&mt->poweroff);
		mutex_unlock(&mt->lock);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		if (val->intval < MT6360_CHARGER_UNKNOWN ||
		    val->intval > MT6360_STANDARD_CHARGER)
			return -EINVAL;
		if (IS_ERR_OR_NULL(mt->ac) || IS_ERR_OR_NULL(mt->usb))
			return -EAGAIN;
		/* The detector reports ONLINE before CHARGE_TYPE. A TCPC
		 * detach can occur between them or before a late PMU IRQ.
		 */
		mutex_lock(&mt->lock);
		if (mt->armed && mt->online)
			WRITE_ONCE(mt->type, val->intval);
		else
			WRITE_ONCE(mt->type, MT6360_CHARGER_UNKNOWN);
		mutex_unlock(&mt->lock);
		/* The extcon listener reads CHARGE_TYPE on the charger event.
		 * This replaces mt_usb_connect_v1's global extcon pointer.
		 */
		power_supply_changed(psy);
		power_supply_changed(mt->ac);
		power_supply_changed(mt->usb);
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct power_supply_desc charger_desc = {
	.name = "charger",
	.type = POWER_SUPPLY_TYPE_UNKNOWN,
	.properties = charger_props,
	.num_properties = ARRAY_SIZE(charger_props),
	.get_property = mt_charger_get_property,
	.set_property = mt_charger_set_property,
	.no_thermal = true,
};

static const struct power_supply_desc ac_desc = {
	.name = "ac",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = charger_props,
	.num_properties = ARRAY_SIZE(charger_props),
	.get_property = mt_ac_get_property,
	.no_thermal = true,
};

static const struct power_supply_desc usb_desc = {
	.name = "usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = usb_props,
	.num_properties = ARRAY_SIZE(usb_props),
	.get_property = mt_usb_get_property,
	.no_thermal = true,
};

static int pd_tcp_notifier_call(struct notifier_block *nb,
				unsigned long event, void *data)
{
	struct mt_charger *mt = container_of(nb, struct mt_charger, tcpc);
	const struct mt6877_tcpc_state *port = data;
	bool attached;

	if (event != MT6877_TCPC_STATE)
		return NOTIFY_DONE;
	attached = port->sink && port->vbus;
	mutex_lock(&mt->lock);
	if (mt->attached != attached) {
		mt->attached = attached;
		mt->armed = false;
		mt->online = false;
		WRITE_ONCE(mt->type, MT6360_CHARGER_UNKNOWN);
		if (!attached)
			mt->reset = true;
		atomic_inc(&mt->event);
		wake_up_interruptible(&mt->wait);
	}
	mutex_unlock(&mt->lock);
	return NOTIFY_OK;
}

static int chgdet_task_threadfn(void *arg)
{
	struct mt_charger *mt = arg;
	struct device *detector = mt->primary->dev.parent;
	bool attached, reset;
	int ret;

	while (!kthread_should_stop()) {
		ret = wait_event_interruptible(mt->wait, kthread_should_stop() ||
					       atomic_read(&mt->event));
		if (kthread_should_stop())
			break;
		if (ret)
			continue;

		pm_stay_awake(mt->dev);
		mutex_lock(&mt->lock);
		atomic_set(&mt->event, 0);
		attached = mt->attached;
		reset = mt->reset;
		mt->reset = false;
		mutex_unlock(&mt->lock);
		/* A quick detach and reattach must still reset BC1.2. This
		 * call drains the old IRQ and may report properties back to
		 * us, so never hold mt->lock across either detector call.
		 */
		ret = 0;
		if (reset || !attached)
			ret = mt6360_enable_chg_type_det(detector, false);
		if (!ret && attached) {
			mutex_lock(&mt->lock);
			/* Another unplug while draining wins, including an
			 * unplug/replug with the same final attached value.
			 */
			attached = mt->attached && !mt->reset;
			mt->armed = attached;
			mutex_unlock(&mt->lock);
			if (attached)
				ret = mt6360_enable_chg_type_det(detector, true);
		}
		if (ret) {
			mutex_lock(&mt->lock);
			mt->armed = false;
			mt->reset = true;
			WRITE_ONCE(mt->type, MT6360_CHARGER_UNKNOWN);
			mutex_unlock(&mt->lock);
			dev_err(mt->dev, "charger detection %d failed: %d\n",
				attached, ret);
		}
		pm_relax(mt->dev);
	}
	return 0;
}

static void mt_charger_put_primary(void *data)
{
	power_supply_put(data);
}

static bool mt_charger_bootmode(struct device *dev)
{
	struct device_node *np;
	const u8 *tag;
	u32 mode = 0;
	int len;

	np = of_parse_phandle(dev->of_node, "bootmode", 0);
	if (!np)
		return false;
	tag = of_get_property(np, "atag,boot", &len);
	if (tag && len >= 12)
		mode = get_unaligned_le32(tag + 8);
	of_node_put(np);
	return mode == 8 || mode == 9;
}

static int mt_charger_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {};
	struct mt_charger *mt;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	mt = devm_kzalloc(dev, sizeof(*mt), GFP_KERNEL);
	if (!mt)
		return -ENOMEM;
	mt->dev = dev;
	mutex_init(&mt->lock);
	init_waitqueue_head(&mt->wait);
	INIT_WORK(&mt->poweroff, tcpc_power_off_work_handler);
	mt->primary = power_supply_get_by_name("primary_chg");
	if (!mt->primary)
		return -EPROBE_DEFER;
	ret = devm_add_action_or_reset(dev, mt_charger_put_primary, mt->primary);
	if (ret)
		return ret;
	if (!mt->primary->dev.parent ||
	    !of_device_is_compatible(mt->primary->dev.parent->of_node,
				     "mediatek,mt6360_pmu_chg"))
		return -ENODEV;
	if (!device_link_add(dev, mt->primary->dev.parent,
			     DL_FLAG_AUTOREMOVE_CONSUMER))
		return -EINVAL;
	mt->kpoc = mt_charger_bootmode(dev);
	cfg.drv_data = mt;
	mt->charger = devm_power_supply_register(dev, &charger_desc, &cfg);
	if (IS_ERR(mt->charger))
		return PTR_ERR(mt->charger);
	mt->ac = devm_power_supply_register(dev, &ac_desc, &cfg);
	if (IS_ERR(mt->ac))
		return PTR_ERR(mt->ac);
	mt->usb = devm_power_supply_register(dev, &usb_desc, &cfg);
	if (IS_ERR(mt->usb))
		return PTR_ERR(mt->usb);

	platform_set_drvdata(pdev, mt);
	mt->tcpc.notifier_call = pd_tcp_notifier_call;
	ret = mt6877_tcpc_register_notifier(&mt->tcpc);
	if (ret)
		return ret;
	device_init_wakeup(dev, true);
	mt->task = kthread_run(chgdet_task_threadfn, mt, "chgdet_thread");
	if (IS_ERR(mt->task)) {
		mt6877_tcpc_unregister_notifier(&mt->tcpc);
		device_init_wakeup(dev, false);
		return PTR_ERR(mt->task);
	}
	return 0;
}

static int mt_charger_remove(struct platform_device *pdev)
{
	struct mt_charger *mt = platform_get_drvdata(pdev);

	mt6877_tcpc_unregister_notifier(&mt->tcpc);
	kthread_stop(mt->task);
	mutex_lock(&mt->lock);
	mt->armed = false;
	WRITE_ONCE(mt->kpoc, false);
	mutex_unlock(&mt->lock);
	mt6360_enable_chg_type_det(mt->primary->dev.parent, false);
	cancel_work_sync(&mt->poweroff);
	device_init_wakeup(&pdev->dev, false);
	return 0;
}

static int __maybe_unused mt_charger_resume(struct device *dev)
{
	struct mt_charger *mt = dev_get_drvdata(dev);

	power_supply_changed(mt->charger);
	power_supply_changed(mt->ac);
	power_supply_changed(mt->usb);
	return 0;
}

static SIMPLE_DEV_PM_OPS(mt_charger_pm, NULL, mt_charger_resume);
static const struct of_device_id mt_charger_match[] = {
	{ .compatible = "mediatek,mt-charger" },
	{ }
};

static struct platform_driver mt_charger_driver = {
	.probe = mt_charger_probe,
	.remove = mt_charger_remove,
	.driver = {
		.name = "mt-charger",
		.of_match_table = mt_charger_match,
		.pm = &mt_charger_pm,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(mt_charger_driver);
