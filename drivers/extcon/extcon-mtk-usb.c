// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 USB data role routing. Image +0xb27140..+0xb27ab8 and
 * +0xb27dd8..+0xb283a8. This board uses the sink path and no ID GPIO.
 */
#include <linux/device.h>
#include <linux/extcon-provider.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_platform.h>
#include <linux/power/mt6360-bc12.h>
#include <linux/power_supply.h>
#include <linux/usb/bl8000-host.h>
#include <linux/usb/mt6877-tcpc.h>
#include <linux/usb/role.h>
#include <linux/workqueue.h>
#ifdef CONFIG_BL8000_PORT_LAB
#include <linux/power/bl8000-power.h>
#endif

struct mtk_extcon {
	struct device *dev;
	struct extcon_dev *edev;
	struct device_connection connection;
	struct usb_role_switch *sw;
	struct device *controller;
	struct power_supply *primary, *charger;
	struct notifier_block tcpc, psy;
	struct workqueue_struct *wq;
	struct work_struct work;
	struct mutex lock;
	bool attached;
	bool disconnect;
	bool registered;
	bool bypass_sink;
	bool suspended;
	enum usb_role role;
};

static const unsigned int mtk_extcon_cables[] = {
	EXTCON_USB, EXTCON_USB_HOST, EXTCON_NONE,
};

/* The board has one connector. Publish only after both subscriptions
 * have succeeded. Hold the reference across the synchronous role change,
 * never across TCPC notifier registration/unregistration.
 */
static DEFINE_MUTEX(bl8000_route_lock);
static struct mtk_extcon *bl8000_route;

static int bl8000_route_quiet(struct mtk_extcon *ext, bool entering)
{
	int ret;

	if (!ext || !ext->controller || !ext->bypass_sink)
		return -ENODEV;
	if (!mutex_trylock(&ext->lock))
		return -EBUSY;
	if (ext->suspended || ext->attached || ext->disconnect ||
	    ext->role != USB_ROLE_NONE)
		ret = -EBUSY;
	else
		ret = bl8000_ssusb_state(ext->controller, false);
	if (!ret && entering)
		ext->suspended = true;
	mutex_unlock(&ext->lock);
	return ret;
}

int bl8000_usb_suspend_ready(void)
{
	struct mtk_extcon *ext;
	int ret;

	/* The TCPC notifier calls us with its report lock held. Never nest
	 * that lock under the route lock or wait for a frozen workqueue.
	 */
	ret = mt6877_tcpc_suspend_ready();
	if (ret)
		return ret;
	if (!mutex_trylock(&bl8000_route_lock))
		return -EBUSY;
	ext = bl8000_route;
	ret = bl8000_route_quiet(ext, false);
	if (!ret)
		ret = mt6360_bc12_suspend_ready(ext->primary->dev.parent);
	mutex_unlock(&bl8000_route_lock);
	return ret;
}

#ifdef CONFIG_BL8000_PORT_LAB
static int bl8000_route_state(bool configured)
{
	struct mtk_extcon *ext;
	int ret = -ENODEV;

	if (!mutex_trylock(&bl8000_route_lock))
		return -EBUSY;
	ext = bl8000_route;
	if (!ext)
		goto out;
	ret = -EBUSY;
	if (!mutex_trylock(&ext->lock))
		goto out;
	if (!ext->disconnect && configured == ext->attached &&
	    ext->role == (configured ? USB_ROLE_DEVICE : USB_ROLE_NONE))
		ret = bl8000_ssusb_state(ext->controller, configured);
	mutex_unlock(&ext->lock);
out:
	mutex_unlock(&bl8000_route_lock);
	return ret;
}

int bl8000_usb_idle(void)
{
	return bl8000_route_state(false);
}

bool bl8000_usb_configured(void)
{
	return bl8000_route_state(true) == 0;
}

/* All users of ext->role share ext->lock. An idle power-supply
 * notification cannot take the host role away while the FET is on.
 * An obsolete host stop must never disconnect the subsequent ACM link.
 */
static int bl8000_host_route(struct mtk_extcon *ext, bool enable, bool cc2)
{
	int ret;

	if (!enable) {
		if (ext->role != USB_ROLE_HOST)
			return 0;
		ret = usb_role_switch_set_role(ext->sw, USB_ROLE_NONE);
		if (ret)
			return ret;
		ext->role = USB_ROLE_NONE;
		return extcon_set_state_sync(ext->edev, EXTCON_USB_HOST, false);
	}
	if (ext->attached || ext->disconnect || ext->role != USB_ROLE_NONE)
		return -EBUSY;
	if (!bl8000_vbus_ready())
		return -ENOLINK;
	ret = bl8000_ssusb_start(ext->controller, ext->sw, cc2);
	if (ret)
		return ret;
	ext->role = USB_ROLE_HOST;
	if (!bl8000_vbus_ready())
		return -ENOLINK;
	return extcon_set_state_sync(ext->edev, EXTCON_USB_HOST, true);
}

int bl8000_usb_host(bool enable, bool cc2)
{
	struct mtk_extcon *ext;
	int ret = -ENODEV;

	mutex_lock(&bl8000_route_lock);
	ext = bl8000_route;
	if (ext) {
		mutex_lock(&ext->lock);
		ret = bl8000_host_route(ext, enable, cc2);
		mutex_unlock(&ext->lock);
	}
	mutex_unlock(&bl8000_route_lock);
	return ret;
}
#endif

/* Physical removal is reported by TCPC, not mt_usb_disconnect_v1.
 * Keep a local role because the MTU3 getter reports the port selector
 * even after a transition to NONE.
 */
static int mtk_usb_extcon_update_role(struct mtk_extcon *ext,
				      enum usb_role role)
{
	int ret;

	if (ext->role == role)
		return 0;
	ret = extcon_set_state_sync(ext->edev, EXTCON_USB,
				    role == USB_ROLE_DEVICE);
	if (ret)
		return ret;
	ret = usb_role_switch_set_role(ext->sw, role);
	if (ret) {
		extcon_set_state_sync(ext->edev, EXTCON_USB,
				      ext->role == USB_ROLE_DEVICE);
		return ret;
	}
	ext->role = role;
	return 0;
}

static bool mt_usb_connect_v1(struct mtk_extcon *ext)
{
	union power_supply_propval val;

	if (power_supply_get_property(ext->charger, POWER_SUPPLY_PROP_CHARGE_TYPE,
				      &val))
		return false;
	/* +0xd660dc subtracts one and uses an unsigned upper bound of two. */
	return val.intval == MT6360_STANDARD_HOST ||
		val.intval == MT6360_CHARGING_HOST ||
		val.intval == MT6360_NONSTANDARD_CHARGER;
}

static bool mtk_data_port(struct mtk_extcon *ext)
{
	union power_supply_propval online, type;

	/* primary_chg can still describe the previous cable until the
	 * detector thread has stopped it. The charger proxy publishes a
	 * non-UNKNOWN type only after the new detection has been armed.
	 */
	if (power_supply_get_property(ext->charger, POWER_SUPPLY_PROP_ONLINE,
				      &online) || !online.intval)
		return false;
	if (power_supply_get_property(ext->primary, POWER_SUPPLY_PROP_ONLINE,
				      &online) || !online.intval)
		return false;
	/* The factory probe checks USB_TYPE. The runtime notifier checks TYPE.
	 * The common tree has no MediaTek-specific IGNORE_USB property.
	 */
	if (!power_supply_get_property(ext->primary, POWER_SUPPLY_PROP_USB_TYPE,
				       &type) &&
	    (type.intval == POWER_SUPPLY_USB_TYPE_SDP ||
	     type.intval == POWER_SUPPLY_USB_TYPE_CDP))
		return true;
	if (!power_supply_get_property(ext->primary, POWER_SUPPLY_PROP_TYPE,
				       &type) &&
	    (type.intval == POWER_SUPPLY_TYPE_USB ||
	     type.intval == POWER_SUPPLY_TYPE_USB_CDP))
		return true;
	return mt_usb_connect_v1(ext);
}

static void mtk_usb_extcon_detect_cable(struct work_struct *work)
{
	struct mtk_extcon *ext = container_of(work, struct mtk_extcon, work);
	int ret = 0;

	/* The blocking TCPC callback and a complete role transition share
	 * this lock. An unplug cannot race between validation and DEVICE.
	 * The atomic power_supply callback only schedules this work.
	 */
	mutex_lock(&ext->lock);
	if (ext->suspended) {
		mutex_unlock(&ext->lock);
		return;
	}
#ifdef CONFIG_BL8000_PORT_LAB
	/* Source removal is ordered by the TCPC, VBUS off before xHCI.
	 * In particular do not treat our own boost voltage as an SDP.
	 */
	if (ext->role == USB_ROLE_HOST ||
	    (ext->attached && bl8000_vbus_active())) {
		mutex_unlock(&ext->lock);
		return;
	}
#endif
	if (ext->disconnect || !ext->attached) {
		ret = mtk_usb_extcon_update_role(ext, USB_ROLE_NONE);
		if (!ret)
			ext->disconnect = false;
	}
	if (!ret && ext->attached && (!ext->bypass_sink || mtk_data_port(ext)))
		ret = mtk_usb_extcon_update_role(ext, USB_ROLE_DEVICE);
	mutex_unlock(&ext->lock);
	if (ret)
		dev_err(ext->dev, "USB role transition failed: %d\n", ret);
}

static int mtk_usb_extcon_psy_notifier(struct notifier_block *nb,
					unsigned long event, void *data)
{
	struct mtk_extcon *ext = container_of(nb, struct mtk_extcon, psy);

	if (event != PSY_EVENT_PROP_CHANGED ||
	    (data != ext->primary && data != ext->charger))
		return NOTIFY_DONE;
	/* The power_supply chain is atomic. Reads and role changes may sleep. */
	queue_work(ext->wq, &ext->work);
	return NOTIFY_OK;
}

static int mtk_extcon_tcpc_notifier(struct notifier_block *nb,
				     unsigned long event, void *data)
{
	struct mtk_extcon *ext = container_of(nb, struct mtk_extcon, tcpc);
	const struct mt6877_tcpc_state *port = data;
	bool attached;

	if (event != MT6877_TCPC_STATE)
		return NOTIFY_DONE;
	attached = port->sink && port->vbus;
	mutex_lock(&ext->lock);
	if (ext->attached != attached) {
		if (!attached)
			ext->disconnect = true;
		ext->attached = attached;
		queue_work(ext->wq, &ext->work);
	}
	mutex_unlock(&ext->lock);
	return NOTIFY_OK;
}

static void mtk_extcon_put_switch(void *arg)
{
	struct mtk_extcon *ext = arg;

	usb_role_switch_put(ext->sw);
	device_connection_remove(&ext->connection);
}

static int mtk_extcon_get_switch(struct mtk_extcon *ext)
{
	struct device *dev = ext->dev;
	struct platform_device *pdev;
	struct device_node *np;
	int ret;

	np = of_parse_phandle(dev->of_node, "dev-conn", 0);
	if (!np)
		return -EINVAL;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -EPROBE_DEFER;
	device_lock(&pdev->dev);
	if (!device_is_bound(&pdev->dev)) {
		ret = -EPROBE_DEFER;
		goto put;
	}

	ext->connection.endpoint[0] = devm_kasprintf(dev, GFP_KERNEL,
						     "%s-role-switch",
						     dev_name(&pdev->dev));
	if (!ext->connection.endpoint[0]) {
		ret = -ENOMEM;
		goto put;
	}
	ext->connection.endpoint[1] = dev_name(dev);
	ext->connection.id = "usb-role-switch";
	device_connection_add(&ext->connection);
	ext->sw = usb_role_switch_get(dev);
	if (IS_ERR_OR_NULL(ext->sw)) {
		device_connection_remove(&ext->connection);
		ret = ext->sw ? PTR_ERR(ext->sw) : -EPROBE_DEFER;
		goto put;
	}
	ret = devm_add_action_or_reset(dev, mtk_extcon_put_switch, ext);
	if (!ret && !device_link_add(dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
		ret = -EINVAL;
	if (!ret && pdev->dev.driver &&
	    of_device_is_compatible(pdev->dev.of_node, "mediatek,mtu3") &&
	    !strcmp(pdev->dev.driver->name, "mtu3"))
		ext->controller = &pdev->dev;
put:
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}

static void mtk_extcon_put_charger(void *arg)
{
	power_supply_put(arg);
}

static int mtk_usb_extcon_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mtk_extcon *ext;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	ext = devm_kzalloc(dev, sizeof(*ext), GFP_KERNEL);
	if (!ext)
		return -ENOMEM;
	ext->dev = dev;
	ext->bypass_sink = of_property_read_bool(dev->of_node,
						  "mediatek,bypss-typec-sink");
	mutex_init(&ext->lock);
	INIT_WORK(&ext->work, mtk_usb_extcon_detect_cable);
	ext->primary = devm_power_supply_get_by_phandle(dev, "charger");
	if (IS_ERR(ext->primary))
		return PTR_ERR(ext->primary);
	if (!ext->primary)
		return -EPROBE_DEFER;
	ext->charger = power_supply_get_by_name("charger");
	if (!ext->charger)
		return -EPROBE_DEFER;
	ret = devm_add_action_or_reset(dev, mtk_extcon_put_charger, ext->charger);
	if (ret)
		return ret;
	if (!ext->charger->dev.parent ||
	    !device_link_add(dev, ext->charger->dev.parent,
			     DL_FLAG_AUTOREMOVE_CONSUMER))
		return -EINVAL;
	ret = mtk_extcon_get_switch(ext);
	if (ret)
		return ret;
	ext->edev = devm_extcon_dev_allocate(dev, mtk_extcon_cables);
	if (IS_ERR(ext->edev))
		return PTR_ERR(ext->edev);
	ret = devm_extcon_dev_register(dev, ext->edev);
	if (ret)
		return ret;
	ext->wq = alloc_ordered_workqueue("extcon_usb",
					 WQ_MEM_RECLAIM | WQ_FREEZABLE);
	if (!ext->wq)
		return -ENOMEM;

	platform_set_drvdata(pdev, ext);
	ext->psy.notifier_call = mtk_usb_extcon_psy_notifier;
	ext->tcpc.notifier_call = mtk_extcon_tcpc_notifier;
	/* Close the data path before mt_charger can start resetting BC1.2. */
	ext->tcpc.priority = 1;
	ret = power_supply_reg_notifier(&ext->psy);
	if (ret)
		goto destroy;
	/* Subscription supplies the current CC/VBUS snapshot synchronously. */
	ret = mt6877_tcpc_register_notifier(&ext->tcpc);
	if (ret) {
		power_supply_unreg_notifier(&ext->psy);
		goto destroy;
	}
	ext->registered = true;
	if (ext->controller && ext->bypass_sink) {
		mutex_lock(&bl8000_route_lock);
		if (!bl8000_route)
			bl8000_route = ext;
		mutex_unlock(&bl8000_route_lock);
	}
	return 0;
destroy:
	destroy_workqueue(ext->wq);
	return ret;
}

static void mtk_usb_extcon_shutdown(struct platform_device *pdev)
{
	struct mtk_extcon *ext = platform_get_drvdata(pdev);

	if (!ext->registered)
		return;
	mutex_lock(&bl8000_route_lock);
	if (bl8000_route == ext)
		bl8000_route = NULL;
	mutex_unlock(&bl8000_route_lock);
	ext->registered = false;
	mt6877_tcpc_unregister_notifier(&ext->tcpc);
	power_supply_unreg_notifier(&ext->psy);
	destroy_workqueue(ext->wq);
#ifdef CONFIG_BL8000_PORT_LAB
	if (ext->role == USB_ROLE_HOST) {
		bl8000_vbus_disable();
		bl8000_host_route(ext, false, false);
	}
#endif
	mtk_usb_extcon_update_role(ext, USB_ROLE_NONE);
}

static int mtk_usb_extcon_remove(struct platform_device *pdev)
{
	mtk_usb_extcon_shutdown(pdev);
	return 0;
}

static int __maybe_unused mtk_extcon_suspend(struct device *dev)
{
	if (!IS_ENABLED(CONFIG_BL8000_SYSTEM_SLEEP))
		return 0;
	return bl8000_route_quiet(dev_get_drvdata(dev), true);
}

static int __maybe_unused mtk_extcon_resume(struct device *dev)
{
	struct mtk_extcon *ext = dev_get_drvdata(dev);

	if (!IS_ENABLED(CONFIG_BL8000_SYSTEM_SLEEP))
		return 0;
	mutex_lock(&ext->lock);
	ext->suspended = false;
	mutex_unlock(&ext->lock);
	/* Replay only the ordinary CC and charger predicates after thaw.
	 * The role getter alone would report DEVICE even when idle.
	 */
	queue_work(ext->wq, &ext->work);
	return 0;
}

static SIMPLE_DEV_PM_OPS(mtk_extcon_pm, mtk_extcon_suspend, mtk_extcon_resume);

static const struct of_device_id mtk_usb_extcon_match[] = {
	{ .compatible = "mediatek,extcon-usb" },
	{ }
};

static struct platform_driver mtk_usb_extcon_driver = {
	.probe = mtk_usb_extcon_probe,
	.remove = mtk_usb_extcon_remove,
	.shutdown = mtk_usb_extcon_shutdown,
	.driver = {
		.name = "mtk-extcon-usb",
		.of_match_table = mtk_usb_extcon_match,
		.pm = &mtk_extcon_pm,
		.suppress_bind_attrs = true,
	},
};

static int __init mtk_usb_extcon_init(void)
{
	return platform_driver_register(&mtk_usb_extcon_driver);
}
late_initcall(mtk_usb_extcon_init);
